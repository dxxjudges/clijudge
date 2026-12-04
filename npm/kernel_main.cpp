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
//
// 结果字段:
//   ok, exitCode, timeMs, memoryKB, signal, success, error,
//   stdout(Base64), stderr(Base64), stdoutTruncated, stderrTruncated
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

    auto cleanup = [&]() {
        std::error_code ec;
        if (ownTemp) {
            fs::remove_all(wd, ec);
        } else {
            fs::remove(stdinPath, ec);
            fs::remove(stdoutPath, ec);
            fs::remove(stderrPath, ec);
            fs::remove(metaPath, ec);
        }
    };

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

    json resp;
    resp["ok"] = res.success;
    resp["success"] = res.success;
    resp["exitCode"] = res.exitCode;
    resp["timeMs"] = (unsigned long long)res.timeUsedMs;
    resp["memoryKB"] = (unsigned long long)res.memoryUsedKB;
    resp["signal"] = res.signal ? res.signal : "null";
    resp["stdout"] = base64Encode(outData);
    resp["stderr"] = base64Encode(errData);
    resp["stdoutTruncated"] = outTrunc;
    resp["stderrTruncated"] = errTrunc;
    if (!res.success) resp["error"] = "sandbox failed to start";

    cleanup();

    std::string out = resp.dump();
    fwrite(out.data(), 1, out.size(), stdout);
    fputc('\n', stdout);
    fflush(stdout);
    return 0;
}
