'use strict';

// dxx-judge-kernel — Node.js wrapper around the CliJudge sandbox kernel.
// The native kernel binary is spawned once per run(); the request and result
// are exchanged as a single JSON object over stdin/stdout.

const { spawnSync } = require('child_process');
const path = require('path');
const fs = require('fs');

const root = __dirname;

function binaryPath() {
  if (process.platform === 'win32') {
    if (process.arch === 'arm64') {
      return path.join(root, 'prebuilds', 'windows-arm64', 'dxx-judge-kernel-windows-arm64.exe');
    }
    if (process.arch === 'x64') {
      return path.join(root, 'prebuilds', 'windows', 'dxx-judge-kernel.exe');
    }
    throw new Error('dxx-judge-kernel: unsupported platform win32/' + process.arch);
  }
  if (process.platform === 'linux' || process.platform === 'android') {
    const isAndroid = process.platform === 'android'
      || fs.existsSync('/system/bin/linker64') || fs.existsSync('/system/bin/linker');
    if (isAndroid) {
      if (process.arch === 'arm64') {
        return path.join(root, 'prebuilds', 'android-arm64', 'dxx-judge-kernel-android-arm64.bin');
      }
      throw new Error('dxx-judge-kernel: unsupported platform android/' + process.arch + ' (supported: arm64)');
    }
    if (process.arch === 'arm64') {
      return path.join(root, 'prebuilds', 'linux-arm64', 'dxx-judge-kernel-linux-arm64.bin');
    }
    if (process.arch === 'x64') {
      return path.join(root, 'prebuilds', 'linux', 'dxx-judge-kernel-linux.bin');
    }
    throw new Error('dxx-judge-kernel: unsupported platform linux/' + process.arch + ' (supported: x64, arm64)');
  }
  if (process.platform === 'darwin') {
    let native;
    if (process.arch === 'arm64') {
      native = ['macos-arm64', 'dxx-judge-kernel-macos-arm64.bin'];
    } else if (process.arch === 'x64') {
      native = ['macos', 'dxx-judge-kernel-macos.bin'];
    } else {
      throw new Error('dxx-judge-kernel: unsupported platform darwin/' + process.arch + ' (supported: x64, arm64)');
    }
    const nativePath = path.join(root, 'prebuilds', native[0], native[1]);
    if (fs.existsSync(nativePath)) return nativePath;
    // 发布产物可能只包含一种 macOS 架构：Apple Silicon 可经 Rosetta 2 运行 x64 版本
    const alt = native[0] === 'macos'
      ? ['macos-arm64', 'dxx-judge-kernel-macos-arm64.bin']
      : ['macos', 'dxx-judge-kernel-macos.bin'];
    const altPath = path.join(root, 'prebuilds', alt[0], alt[1]);
    if (fs.existsSync(altPath)) return altPath;
    return nativePath; // 交给 locateBinary 报缺失（消息里是期望的原生路径）
  }
  throw new Error('dxx-judge-kernel: unsupported platform "' + process.platform + '"');
}

function locateBinary() {
  const bin = binaryPath();
  if (!fs.existsSync(bin)) {
    throw new Error('dxx-judge-kernel: prebuilt binary missing: ' + bin);
  }
  if (process.platform !== 'win32') {
    try { fs.chmodSync(bin, 0o755); } catch (e) { /* best effort */ }
  }
  return bin;
}

function decode(res, encoding) {
  const buf = Buffer.from(res || '', 'base64');
  return encoding === 'buffer' ? buf : buf.toString(encoding || 'utf8');
}

function normalizeSide(side, encoding) {
  const signal = (side && side.signal) || 'null';
  return {
    exitCode: side ? side.exitCode : undefined,
    signal,
    timedOut: signal === 'SIGKILL',
    memoryExceeded: signal === 'MEMORY_LIMIT',
    outputExceeded: signal === 'OUTPUT_LIMIT',
    processLimitExceeded: signal === 'PROC_LIMIT',
    sandboxError: signal === 'SANDBOX_ERROR',
    seccompKilled: signal === 'SECCOMP',
    timeMs: side ? side.timeMs : undefined,
    memoryKB: side ? side.memoryKB : undefined,
    stdout: decode(side ? side.stdout : '', encoding),
    stderr: decode(side ? side.stderr : '', encoding),
    stdoutTruncated: !!(side && side.stdoutTruncated),
    stderrTruncated: !!(side && side.stderrTruncated)
  };
}

function normalize(res, encoding) {
  const out = normalizeSide(res, encoding);
  if (res.peer) out.peer = normalizeSide(res.peer, encoding);
  if (res.middle) out.middle = normalizeSide(res.middle, encoding);
  if (res.checker) out.checker = normalizeSide(res.checker, encoding);
  if (res.pairMode) out.pairMode = res.pairMode;
  return out;
}

function buildRequest(options) {
  if (!options || typeof options !== 'object') {
    throw new TypeError('dxx-judge-kernel: options object is required');
  }
  if (typeof options.exe !== 'string' || options.exe.length === 0) {
    throw new TypeError('dxx-judge-kernel: options.exe must be a non-empty string');
  }
  const req = Object.assign({}, options);
  delete req.encoding;
  return req;
}

/**
 * Run an executable inside the CliJudge sandbox (synchronous).
 *
 * @param {object} options
 * @param {string} options.exe              executable path
 * @param {string[]} [options.args]         arguments
 * @param {string} [options.cwd]            working directory (a temp dir is used by default)
 * @param {string} [options.stdin]          data written to the child's stdin
 * @param {Object<string,string>} [options.env]
 * @param {number} [options.timeLimitMs=2000]
 * @param {number} [options.memoryLimitMB=256]
 * @param {number} [options.maxProcesses=1]
 * @param {number} [options.outputLimitBytes=0]
 * @param {boolean} [options.trusted=false] relax isolation (compilers / SPJ only)
 * @param {object} [options.interactor]   交互题/通信题: 与 exe 的 stdio 对接的对端进程
 * @param {string} options.interactor.exe
 * @param {string[]} [options.interactor.args]
 * @param {Object<string,string>} [options.interactor.env]
 * @param {object} [options.selfInteraction] 自交互题: 同一 exe 再跑一份并互连 stdio
 * @param {string[]} [options.selfInteraction.args0]
 * @param {string[]} [options.selfInteraction.args1]
 * @param {Object<string,string>} [options.selfInteraction.env0]
 * @param {Object<string,string>} [options.selfInteraction.env1]
 * @param {object} [options.selfInteraction.middle] 中间程序: 给出时改为链式
 *        exe.stdout → middle.stdin, middle.stdout → peer.stdin（不再互连）
 * @param {string} options.selfInteraction.middle.exe
 * @param {string[]} [options.selfInteraction.middle.args]
 * @param {Object<string,string>} [options.selfInteraction.middle.env]
 * @param {number} [options.selfInteraction.middle.timeLimitMs]
 * @param {number} [options.selfInteraction.middle.memoryLimitMB]
 * @param {number} [options.selfInteraction.middle.maxProcesses]
 * @param {boolean} [options.selfInteraction.middle.trusted=true]
 * @param {object} [options.checker]      主程序结束后运行的检查器（退出码 0 = 通过）
 * @param {string} options.checker.exe
 * @param {string[]} [options.checker.args]
 * @param {'utf8'|'buffer'} [options.encoding='utf8']
 * @returns {{exitCode:number,signal:string,timedOut:boolean,memoryExceeded:boolean,
 *            outputExceeded:boolean,processLimitExceeded:boolean,
 *            sandboxError:boolean,seccompKilled:boolean,timeMs:number,
 *            memoryKB:number,stdout:string|Buffer,stderr:string|Buffer,
 *            stdoutTruncated:boolean,stderrTruncated:boolean,
 *            pairMode?:string,peer?:object,middle?:object,checker?:object}}
 */
function run(options) {
  const req = buildRequest(options);
  const bin = locateBinary();
  const r = spawnSync(bin, [], {
    input: JSON.stringify(req),
    maxBuffer: 128 * 1024 * 1024,
    windowsHide: true
  });
  if (r.error) throw r.error;
  const raw = r.stdout ? r.stdout.toString('utf8') : '';
  let res;
  try {
    res = JSON.parse(raw);
  } catch (e) {
    throw new Error('dxx-judge-kernel: invalid response from kernel: ' + raw.slice(0, 200));
  }
  if (!res.ok) {
    const err = new Error(res.error || 'dxx-judge-kernel: sandbox failed (signal ' + (res.signal || 'null') + ')');
    err.signal = res.signal;
    throw err;
  }
  return normalize(res, options.encoding);
}

/**
 * Promise-based variant of run().
 * @returns {Promise<ReturnType<typeof run>>}
 */
function runAsync(options) {
  return new Promise((resolve, reject) => {
    try {
      resolve(run(options));
    } catch (e) {
      reject(e);
    }
  });
}

module.exports = { run, runAsync, binaryPath };
