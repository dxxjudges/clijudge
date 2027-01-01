// kernel_main.cpp
// dxx-judge-kernel: 供 Node.js 调用的沙箱执行器
//
// 协议: stdin 读入单个 JSON 请求 -> stdout 输出单个 JSON 结果
// 请求字段（camelCase）:
//   exe                必填, 要执行的程序
//   args               string[]        程序参数
//   cwd                工作目录; 省略时自动建临时目录并在结束后删除
//   stdin              写入子进程 stdin 的字符串
//   env                {K: V}          追加/覆盖环境变量
//   timeLimitMs        时间限制(ms), 默认 2000
//   memoryLimitMB      内存限制(MB), 默认 256
//   maxProcesses       最大进程数, 默认 1
//   outputLimitBytes   单文件输出上限(字节), 0 = 不限制
//   trusted            true 时放宽隔离（仅用于编译器/SPJ 等可信程序）
//   interactor         交互题/通信题: 与 exe 的 stdio 对接的对端进程
//                      { exe, args?, env?, timeLimitMs?, memoryLimitMB?,
//                        maxProcesses?, trusted? }
//   selfInteraction    自交互题: 同一 exe 再跑一份并互连 stdio
//                      { args0?, args1?, env0?, env1?, timeLimitMs?, ...,
//                        middle? }  中间程序 middle 给出时改为链式:
//                        exe.stdout → middle.stdin, middle.stdout → peer.stdin
//                        (与 interactor 互斥)
//   checker            主程序结束后运行的检查器 (退出码 0 = 通过)
//                      { exe, args?, env?, timeLimitMs?, ... }  trusted 缺省 true
//
// 结果字段:
//   ok, exitCode, timeMs, memoryKB, signal, success, error,
//   stdout(Base64), stderr(Base64), stdoutTruncated, stderrTruncated
//   pairMode/peer     双进程模式下: 模式名与对端进程结果 (结构同上)
//   checker           检查器结果 (结构同上)
//
// 双进程模式: exe.stdout → peer.stdin, peer.stdout → exe.stdin; 顶层字段描述
// exe 一侧, 其 stdout 已接入管道故不捕获; stdin 字段被忽略。
//
// 注意: 非 trusted 运行在 Windows 上会把 cwd（缺省时为临时目录）的
// 完整性标签降为 Low，与 CliJudge 判题行为一致。

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <filesystem>
#include <fstream>
#include <chrono>

#include "sandbox_runner.hpp"
#include "json.hpp"

#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#endif

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr size_t kMaxCaptureBytes = 16 * 1024 * 1024; // 单流最多回传 16MB

std::string readAllStdin() {
    std::string data;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), stdin)) > 0) data.append(buf, n);
    return data;
}

std::string base64Encode(const std::string& in) {
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((in.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 2 < in.size()) {
        unsigned int v = ((unsigned char)in[i] << 16) | ((unsigned char)in[i + 1] << 8) |
                         (unsigned char)in[i + 2];
        out += tbl[(v >> 18) & 63];
        out += tbl[(v >> 12) & 63];
        out += tbl[(v >> 6) & 63];
        out += tbl[v & 63];
        i += 3;
    }
    if (i < in.size()) {
        unsigned int v = (unsigned char)in[i] << 16;
        if (i + 1 < in.size()) v |= (unsigned char)in[i + 1] << 8;
        out += tbl[(v >> 18) & 63];
        out += tbl[(v >> 12) & 63];
        out += (i + 1 < in.size()) ? tbl[(v >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

std::string readFileLimited(const std::string& path, size_t limit, bool& truncated) {
    truncated = false;
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::string data;
    char buf[65536];
    while (f) {
        f.read(buf, (std::streamsize)sizeof(buf));
        std::streamsize got = f.gcount();
        if (got <= 0) break;
        if (data.size() + (size_t)got > limit) {
            data.append(buf, limit - data.size());
            truncated = true;
            break;
        }
        data.append(buf, (size_t)got);
    }
    return data;
}

std::string makeTempDir() {
    std::error_code ec;
    fs::path base = fs::temp_directory_path(ec);
    if (ec) base = ".";
    auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    for (int i = 0; i < 100; ++i) {
        fs::path p = base / ("dxx-judge-kernel-" + std::to_string(stamp) + "-" + std::to_string(i));
        if (fs::create_directory(p, ec)) return p.string();
        ec.clear();
    }
    return {};
}

int fail(const std::string& msg) {
    json j;
    j["ok"] = false;
    j["error"] = msg;
    std::string out = j.dump();
    fwrite(out.data(), 1, out.size(), stdout);
    fputc('\n', stdout);
    fflush(stdout);
    return 2;
}

} // namespace

int main() {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif

    json req;
    try {
        req = json::parse(readAllStdin());
    } catch (const std::exception&) {
        return fail("request is not valid JSON");
    }
    if (!req.is_object()) return fail("request must be a JSON object");
    if (!req.contains("exe") || !req["exe"].is_string() || req["exe"].get<std::string>().empty())
        return fail("exe must be a non-empty string");

    const std::string exe = req["exe"].get<std::string>();

    std::vector<std::string> args;
    if (req.contains("args")) {
        if (!req["args"].is_array()) return fail("args must be an array of strings");
        for (const auto& a : req["args"]) {
            if (!a.is_string()) return fail("args must be an array of strings");
            args.push_back(a.get<std::string>());
        }
    }

    std::vector<std::string> env;
    if (req.contains("env")) {
        if (!req["env"].is_object()) return fail("env must be an object of string values");
        for (auto it = req["env"].begin(); it != req["env"].end(); ++it) {
            if (!it.value().is_string()) return fail("env values must be strings");
            env.push_back(it.key() + "=" + it.value().get<std::string>());
        }
    }

    auto clampLL = [](long long v, long long lo, long long hi) {
        if (v < lo) v = lo;
        if (v > hi) v = hi;
        return v;
    };
    const char* numNames[] = {"timeLimitMs", "memoryLimitMB", "maxProcesses", "outputLimitBytes"};
    for (const char* n : numNames) {
        if (req.contains(n) && !req[n].is_number()) return fail(std::string(n) + " must be a number");
    }
    if (req.contains("trusted") && !req["trusted"].is_boolean()) return fail("trusted must be a boolean");
    if (req.contains("stdin") && !req["stdin"].is_string()) return fail("stdin must be a string");
    if (req.contains("cwd") && !req["cwd"].is_string()) return fail("cwd must be a string");
    auto numOr = [&](const char* n, long long def) -> long long {
        if (!req.contains(n)) return def;
        return (long long)req[n].get<double>();
    };
    long long timeLimit = numOr("timeLimitMs", 2000LL);
    long long memMB = numOr("memoryLimitMB", 256LL);
    long long maxProc = numOr("maxProcesses", 1LL);
    long long outLimit = numOr("outputLimitBytes", 0LL);
    bool trusted = req.value("trusted", false);
    timeLimit = clampLL(timeLimit, 0, 24LL * 60 * 60 * 1000);
    memMB = clampLL(memMB, 0, 1024LL * 1024);
    maxProc = clampLL(maxProc, 1, 4096);
    outLimit = clampLL(outLimit, 0, (long long)kMaxCaptureBytes);

    // ── 可选子配置: interactor / selfInteraction / checker ──
    // 三者各自描述"另一侧"或"后续检查"的独立进程，字段:
    //   exe / args / env / timeLimitMs / memoryLimitMB / maxProcesses / trusted
    // 缺省的时间/内存/进程数继承顶层同名字段，trusted 缺省 false
    // (checker 缺省 true —— 检查器属于出题方提供的可信程序)。
    struct SubSpec {
        bool present = false;
        std::string exe;
        std::vector<std::string> args;
        std::vector<std::string> env;
        std::vector<std::string> args0;   // selfInteraction: 第一份进程参数
        std::vector<std::string> args1;   // selfInteraction: 第二份进程参数
        std::vector<std::string> env0;
        std::vector<std::string> env1;
        long long timeLimitMs = -1;
        long long memoryLimitMB = -1;
        long long maxProcesses = -1;
        int trusted = -1;   // -1 = 未指定
    };
    auto readStrArray = [](const json& v, std::vector<std::string>& out) -> bool {
        if (!v.is_array()) return false;
        for (const auto& x : v) {
            if (!x.is_string()) return false;
            out.push_back(x.get<std::string>());
        }
        return true;
    };
    auto parseSubObj = [&](const char* key, const json& o, SubSpec& s, bool requireExe) -> std::string {
        if (!o.is_object()) return std::string(key) + " must be an object";
        s.present = true;
        if (o.contains("exe")) {
            if (!o["exe"].is_string() || o["exe"].get<std::string>().empty())
                return std::string(key) + ".exe must be a non-empty string";
            s.exe = o["exe"].get<std::string>();
        } else if (requireExe) {
            return std::string(key) + ".exe is required";
        }
        if (o.contains("args") && !readStrArray(o["args"], s.args))
            return std::string(key) + ".args must be an array of strings";
        if (o.contains("env")) {
            if (!o["env"].is_object())
                return std::string(key) + ".env must be an object of string values";
            for (auto it = o["env"].begin(); it != o["env"].end(); ++it) {
                if (!it.value().is_string())
                    return std::string(key) + ".env values must be strings";
                s.env.push_back(it.key() + "=" + it.value().get<std::string>());
            }
        }
        const char* numNames2[] = {"timeLimitMs", "memoryLimitMB", "maxProcesses"};
        for (const char* n : numNames2) {
            if (o.contains(n) && !o[n].is_number())
                return std::string(key) + "." + n + " must be a number";
        }
        if (o.contains("trusted") && !o["trusted"].is_boolean())
            return std::string(key) + ".trusted must be a boolean";
        if (o.contains("timeLimitMs"))
            s.timeLimitMs = clampLL((long long)o["timeLimitMs"].get<double>(), 0, 24LL * 60 * 60 * 1000);
        if (o.contains("memoryLimitMB"))
            s.memoryLimitMB = clampLL((long long)o["memoryLimitMB"].get<double>(), 0, 1024LL * 1024);
        if (o.contains("maxProcesses"))
            s.maxProcesses = clampLL((long long)o["maxProcesses"].get<double>(), 1, 4096);
        if (o.contains("trusted")) s.trusted = o["trusted"].get<bool>() ? 1 : 0;
        return std::string();
    };
    auto parseSub = [&](const char* key, SubSpec& s, bool requireExe) -> std::string {
        if (!req.contains(key)) return std::string();
        return parseSubObj(key, req[key], s, requireExe);
    };

    SubSpec interactor, checker, selfIx, selfMid;
    if (std::string err = parseSub("interactor", interactor, true); !err.empty()) return fail(err);
    if (std::string err = parseSub("checker", checker, true); !err.empty()) return fail(err);
    if (req.contains("selfInteraction")) {
        const json& o = req["selfInteraction"];
        if (!o.is_object()) return fail("selfInteraction must be an object");
        selfIx.present = true;
        selfIx.exe = exe;
        if (o.contains("args0") && !readStrArray(o["args0"], selfIx.args0))
            return fail("selfInteraction.args0 must be an array of strings");
        if (o.contains("args1") && !readStrArray(o["args1"], selfIx.args1))
            return fail("selfInteraction.args1 must be an array of strings");
        if (o.contains("env0") && !o["env0"].is_object())
            return fail("selfInteraction.env0 must be an object of string values");
        if (o.contains("env1") && !o["env1"].is_object())
            return fail("selfInteraction.env1 must be an object of string values");
        auto readEnvObj = [](const json& e, std::vector<std::string>& out) -> bool {
            for (auto it = e.begin(); it != e.end(); ++it) {
                if (!it.value().is_string()) return false;
                out.push_back(it.key() + "=" + it.value().get<std::string>());
            }
            return true;
        };
        if (o.contains("env0") && !readEnvObj(o["env0"], selfIx.env0))
            return fail("selfInteraction.env0 values must be strings");
        if (o.contains("env1") && !readEnvObj(o["env1"], selfIx.env1))
            return fail("selfInteraction.env1 values must be strings");
        const char* numNames3[] = {"timeLimitMs", "memoryLimitMB", "maxProcesses"};
        for (const char* n : numNames3) {
            if (o.contains(n) && !o[n].is_number())
                return fail(std::string("selfInteraction.") + n + " must be a number");
        }
        if (o.contains("trusted") && !o["trusted"].is_boolean())
            return fail("selfInteraction.trusted must be a boolean");
        if (o.contains("timeLimitMs"))
            selfIx.timeLimitMs = clampLL((long long)o["timeLimitMs"].get<double>(), 0, 24LL * 60 * 60 * 1000);
        if (o.contains("memoryLimitMB"))
            selfIx.memoryLimitMB = clampLL((long long)o["memoryLimitMB"].get<double>(), 0, 1024LL * 1024);
        if (o.contains("maxProcesses"))
            selfIx.maxProcesses = clampLL((long long)o["maxProcesses"].get<double>(), 1, 4096);
        if (o.contains("trusted")) selfIx.trusted = o["trusted"].get<bool>() ? 1 : 0;
        // 中间程序 (可选): 插在两次自交互运行之间, 串联 stdio
        if (o.contains("middle")) {
            if (std::string err = parseSubObj("selfInteraction.middle", o["middle"], selfMid, true);
                !err.empty())
                return fail(err);
        }
    }
    if (interactor.present && selfIx.present)
        return fail("interactor and selfInteraction are mutually exclusive");
    const bool pairMode = interactor.present || selfIx.present;

    bool ownTemp = false;
    std::string workDir;
    if (req.contains("cwd") && req["cwd"].is_string() && !req["cwd"].get<std::string>().empty()) {
        workDir = req["cwd"].get<std::string>();
        std::error_code ec;
        if (!fs::is_directory(workDir, ec)) return fail("cwd does not exist or is not a directory");
    } else {
        workDir = makeTempDir();
        if (workDir.empty()) return fail("failed to create temporary working directory");
        ownTemp = true;
    }

    const fs::path wd(workDir);
    const fs::path stdinPath = wd / ".dxx-kernel.stdin";
    const fs::path stdoutPath = wd / ".dxx-kernel.stdout";
    const fs::path stderrPath = wd / ".dxx-kernel.stderr";
    const fs::path metaPath = wd / ".dxx-kernel.meta.json";
    const fs::path pairDir = wd / ".dxx-kernel.pair";
    const fs::path checkerStdin = wd / ".dxx-kernel.checker.stdin";
    const fs::path checkerOut = wd / ".dxx-kernel.checker.stdout";
    const fs::path checkerErr = wd / ".dxx-kernel.checker.stderr";
    const fs::path checkerMeta = wd / ".dxx-kernel.checker.meta.json";

    auto cleanup = [&]() {
        std::error_code ec;
        if (ownTemp) {
            fs::remove_all(wd, ec);
            return;
        }
        for (const fs::path& p : { stdinPath, stdoutPath, stderrPath, metaPath,
                                   checkerStdin, checkerOut, checkerErr, checkerMeta })
            fs::remove(p, ec);
        fs::remove_all(pairDir, ec);
    };

    // 结果对象统一填充（顶层 / peer / checker 三个位置结构一致）
    auto fillSide = [&](json& j, const clijudge::SandboxResult& r,
                        const std::string& outData, const std::string& errData,
                        bool outTrunc, bool errTrunc) {
        j["ok"] = r.success;
        j["success"] = r.success;
        j["exitCode"] = r.exitCode;
        j["timeMs"] = (unsigned long long)r.timeUsedMs;
        j["memoryKB"] = (unsigned long long)r.memoryUsedKB;
        j["signal"] = r.signal ? r.signal : "null";
        j["stdout"] = base64Encode(outData);
        j["stderr"] = base64Encode(errData);
        j["stdoutTruncated"] = outTrunc;
        j["stderrTruncated"] = errTrunc;
    };

    json resp;
    bool runOk = true;

    if (pairMode) {
        // 双进程互连: 请求的 exe 与对端进程 stdio 直接对接
        //   interactor      — 对端是独立的交互器/通信器
        //   selfInteraction — 对端是同一可执行文件的第二份进程（角色由 args/env 区分）
        clijudge::SandboxPairSpec specA, specB;
        specA.exe = exe;
        specA.timeLimitMs = (int)timeLimit;
        specA.memoryLimitMB = (int)memMB;
        specA.maxProcesses = (int)maxProc;
        specA.trusted = trusted;
        specB.exe = exe;
        specB.timeLimitMs = (int)timeLimit;
        specB.memoryLimitMB = (int)memMB;
        specB.maxProcesses = (int)maxProc;
        specB.trusted = selfIx.present ? trusted : false;

        const SubSpec& sub = selfIx.present ? selfIx : interactor;
        if (selfIx.present) {
            specA.args = selfIx.args0;
            specA.extraEnv = selfIx.env0;
            specB.args = selfIx.args1;
            specB.extraEnv = selfIx.env1;
        } else {
            specA.args = args;
            specA.extraEnv = env;
            specB.exe = interactor.exe;
            specB.args = interactor.args;
            specB.extraEnv = interactor.env;
        }
        if (sub.timeLimitMs >= 0) specB.timeLimitMs = (int)sub.timeLimitMs;
        if (sub.memoryLimitMB >= 0) specB.memoryLimitMB = (int)sub.memoryLimitMB;
        if (sub.maxProcesses >= 0) specB.maxProcesses = (int)sub.maxProcesses;
        if (sub.trusted >= 0) specB.trusted = (sub.trusted != 0);

        if (selfMid.present) {
            // 链式: exe.stdout → middle.stdin, middle.stdout → peer.stdin,
            //       peer.stdout 落盘后回传 (顶层仍描述第一份进程)
            clijudge::SandboxPairSpec specM;
            specM.exe = selfMid.exe;
            specM.args = selfMid.args;
            specM.extraEnv = selfMid.env;
            specM.timeLimitMs = specA.timeLimitMs;
            specM.memoryLimitMB = specA.memoryLimitMB;
            specM.maxProcesses = 1;
            specM.trusted = true;   // 中间程序属于出题方提供的可信程序
            if (selfMid.timeLimitMs >= 0) specM.timeLimitMs = (int)selfMid.timeLimitMs;
            if (selfMid.memoryLimitMB >= 0) specM.memoryLimitMB = (int)selfMid.memoryLimitMB;
            if (selfMid.maxProcesses >= 0) specM.maxProcesses = (int)selfMid.maxProcesses;
            if (selfMid.trusted >= 0) specM.trusted = (selfMid.trusted != 0);

            clijudge::SandboxChainResult chr = clijudge::sandbox_run_chain(
                { specA, specM, specB }, workDir, pairDir.string(), (size_t)outLimit);
            if (!chr.error.empty()) {
                cleanup();
                return fail(chr.error);
            }
            bool aErrTrunc = false, mErrTrunc = false, bErrTrunc = false, bOutTrunc = false;
            std::string aErr = readFileLimited(chr.stderrPaths[0], kMaxCaptureBytes, aErrTrunc);
            std::string mErr = readFileLimited(chr.stderrPaths[1], kMaxCaptureBytes, mErrTrunc);
            std::string bErr = readFileLimited(chr.stderrPaths[2], kMaxCaptureBytes, bErrTrunc);
            std::string bOut = readFileLimited(chr.lastStdoutPath, kMaxCaptureBytes, bOutTrunc);
            fillSide(resp, chr.stages[0], std::string(), aErr, false, aErrTrunc);
            json middle;
            fillSide(middle, chr.stages[1], std::string(), mErr, false, mErrTrunc);
            json peer;
            fillSide(peer, chr.stages[2], bOut, bErr, bOutTrunc, bErrTrunc);
            resp["middle"] = middle;
            resp["peer"] = peer;
            resp["pairMode"] = "selfInteractionChain";
            runOk = chr.stages[0].success && chr.stages[1].success && chr.stages[2].success;
            if (!runOk)
                resp["error"] = std::string("sandbox failed to start: ") +
                                (!chr.stages[0].success ? "exe"
                                                        : (!chr.stages[1].success ? "middle" : "peer"));
        } else {
            clijudge::SandboxPairResult pr = clijudge::sandbox_run_pair(
                specA, specB, workDir, pairDir.string(), (size_t)outLimit);
            if (!pr.error.empty()) {
                cleanup();
                return fail(pr.error);
            }
            bool aErrTrunc = false, bErrTrunc = false;
            std::string aErr = readFileLimited(pr.aStderrPath, kMaxCaptureBytes, aErrTrunc);
            std::string bErr = readFileLimited(pr.bStderrPath, kMaxCaptureBytes, bErrTrunc);
            // 顶层字段描述第一侧 (选手进程); stdout 已接入管道, 不单独捕获
            fillSide(resp, pr.a, std::string(), aErr, false, aErrTrunc);
            json peer;
            fillSide(peer, pr.b, std::string(), bErr, false, bErrTrunc);
            resp["peer"] = peer;
            resp["pairMode"] = selfIx.present ? "selfInteraction" : "interactor";
            runOk = pr.a.success && pr.b.success;
            if (!runOk)
                resp["error"] = std::string("sandbox failed to start: ") +
                                (pr.a.success ? "peer" : "exe");
        }
    } else {
        {
            std::ofstream f(stdinPath, std::ios::binary);
            if (!f) {
                cleanup();
                return fail("failed to prepare stdin file in cwd");
            }
            std::string input = req.value("stdin", std::string());
            f.write(input.data(), (std::streamsize)input.size());
        }

        clijudge::SandboxStdio io;
        io.inherit = false;
        io.stdinPath = stdinPath.string();
        io.stdoutPath = stdoutPath.string();
        io.stderrPath = stderrPath.string();

        clijudge::SandboxResult res = clijudge::sandbox_run(
            (unsigned int)timeLimit, (size_t)memMB, (unsigned int)maxProc,
            metaPath.string().c_str(), exe.c_str(), args,
            false, &io, workDir, env, (size_t)outLimit, trusted);

        bool outTrunc = false, errTrunc = false;
        std::string outData = readFileLimited(stdoutPath.string(), kMaxCaptureBytes, outTrunc);
        std::string errData = readFileLimited(stderrPath.string(), kMaxCaptureBytes, errTrunc);

        fillSide(resp, res, outData, errData, outTrunc, errTrunc);
        runOk = res.success;
        if (!runOk) resp["error"] = "sandbox failed to start";
    }

    // 检查器: 主程序沙箱正常结束后运行 (退出码 0 = 通过, 非 0 = 不通过;
    // kernel 只回传结果, 判定由调用方按 checker.exitCode 决定)
    if (checker.present && runOk) {
        {
            std::ofstream f(checkerStdin, std::ios::binary);
            if (!f) {
                cleanup();
                return fail("failed to prepare checker stdin file in cwd");
            }
        }
        clijudge::SandboxStdio cio;
        cio.inherit = false;
        cio.stdinPath = checkerStdin.string();
        cio.stdoutPath = checkerOut.string();
        cio.stderrPath = checkerErr.string();

        const long long cTL = checker.timeLimitMs >= 0 ? checker.timeLimitMs : timeLimit;
        const long long cMem = checker.memoryLimitMB >= 0 ? checker.memoryLimitMB : memMB;
        const long long cProc = checker.maxProcesses >= 0 ? checker.maxProcesses : maxProc;
        // 检查器属于出题方提供的可信程序 (与 SPJ 同等信任), 缺省放开隔离
        const bool cTrusted = checker.trusted >= 0 ? (checker.trusted != 0) : true;

        clijudge::SandboxResult cres = clijudge::sandbox_run(
            (unsigned int)cTL, (size_t)cMem, (unsigned int)cProc,
            checkerMeta.string().c_str(), checker.exe.c_str(), checker.args,
            false, &cio, workDir, checker.env, (size_t)outLimit, cTrusted);

        bool cOutTrunc = false, cErrTrunc = false;
        std::string cOut = readFileLimited(checkerOut.string(), kMaxCaptureBytes, cOutTrunc);
        std::string cErr = readFileLimited(checkerErr.string(), kMaxCaptureBytes, cErrTrunc);
        json cj;
        fillSide(cj, cres, cOut, cErr, cOutTrunc, cErrTrunc);
        resp["checker"] = cj;
    }

    cleanup();

    std::string out = resp.dump();
    fwrite(out.data(), 1, out.size(), stdout);
    fputc('\n', stdout);
    fflush(stdout);
    return 0;
}
