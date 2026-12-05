# dxx-judge-kernel

Node.js wrapper for the [CliJudge](https://github.com/dxxjudges/clijudge) sandbox kernel.
It runs an executable with time / memory / process limits and captures stdout & stderr.

- **Windows**: Job Object + restricted token (LUA + write-restricted) + Low integrity level
- **Linux / Android**: namespaces (`user/mount/pid/net/ipc/uts`) + seccomp + `RLIMIT_*`
- Prebuilt binaries for Windows x64 / arm64, Linux x64 / arm64, Android arm64 — no compiler needed at install time.

## Install

```bash
npm install dxx-judge-kernel
```

## Usage

```js
const kernel = require('dxx-judge-kernel');

const result = kernel.run({
  exe: 'C:/path/to/program.exe',   // or /path/to/program
  args: ['--flag'],
  stdin: '1 2\n',
  timeLimitMs: 1000,
  memoryLimitMB: 256,
  maxProcesses: 1,
  outputLimitBytes: 0
});

console.log(result.exitCode);      // 0
console.log(result.timeMs);        // 15
console.log(result.memoryKB);      // 656
console.log(result.stdout);        // "3\n"
console.log(result.timedOut);      // false
```

With a temporary working directory, data written by the program is captured through
`stdout` / `stderr`; pass `cwd` to run inside an existing directory instead.

### Options

| Option | Type | Default | Description |
| --- | --- | --- | --- |
| `exe` | string | — | Executable path (required) |
| `args` | string[] | `[]` | Arguments passed without a shell |
| `cwd` | string | temp dir | Working directory (created temp dir is removed afterwards) |
| `stdin` | string | `''` | Data written to the child's stdin |
| `env` | object | `{}` | Extra environment variables appended to a minimal whitelist |
| `timeLimitMs` | number | `2000` | Wall/CPU time limit |
| `memoryLimitMB` | number | `256` | Memory limit |
| `maxProcesses` | number | `1` | Maximum processes in the job |
| `outputLimitBytes` | number | `0` | Per-file output limit (`0` = unlimited) |
| `trusted` | boolean | `false` | Relax isolation; only for trusted tools (compilers, special judges) |
| `encoding` | `'utf8'` \| `'buffer'` | `'utf8'` | Encoding of returned `stdout` / `stderr` |

### Result

| Field | Description |
| --- | --- |
| `exitCode` | Program exit code |
| `signal` | `null` / `SIGKILL` (timeout) / `MEMORY_LIMIT` / `OUTPUT_LIMIT` / `PROC_LIMIT` / `SECCOMP` (blocked syscall) / `SANDBOX_ERROR` (isolation failed, fail-closed) |
| `timedOut` | `signal === 'SIGKILL'` |
| `memoryExceeded` / `outputExceeded` / `processLimitExceeded` | Convenience flags |
| `sandboxError` / `seccompKilled` | `signal === 'SANDBOX_ERROR'` / `signal === 'SECCOMP'` |
| `timeMs`, `memoryKB` | Measured time and peak memory |
| `stdout`, `stderr` | Captured output (max 16 MB per stream) |
| `stdoutTruncated`, `stderrTruncated` | Whether the 16 MB capture cap was hit |

`run()` is synchronous; `runAsync()` returns a Promise with the same result.

## Security notes

- Untrusted runs (`trusted: false`) apply the same restrictions as CliJudge judging:
  Windows uses a write-restricted Low-IL token; Linux drops namespaces, applies seccomp,
  a read-only root, cgroup v2 limits and `RLIMIT_*`.
- On Linux, untrusted runs are fail-closed: if full isolation (namespaces + read-only
  root) cannot be established, the kernel reports `SANDBOX_ERROR` instead of running
  the program. Restricted hosts (e.g. containers with unprivileged user namespaces
  disabled) can opt into graceful degradation with `CLIJUDGE_SANDBOX_ALLOW_DEGRADED=1`.
- On Windows the effective working directory (`cwd`, or the generated temp directory)
  has its integrity label lowered; **do not point `cwd` at system or personal folders**.
- The child gets a minimal environment whitelist; secrets in `process.env` are not inherited.
- Output is captured through files inside the working directory and returned base64-encoded.

## License

MIT
