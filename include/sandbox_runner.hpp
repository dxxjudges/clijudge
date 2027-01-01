#ifndef CLIJUDGE_SANDBOX_RUNNER_HPP
#define CLIJUDGE_SANDBOX_RUNNER_HPP

// sandbox_runner.hpp
// CLIJudge 安全沙箱运行器
//   Windows: Job Object + 受限令牌
//   Linux:   命名空间阶梯(user/mnt/pid/net/ipc/uts) + 只读根 + seccomp + 进程组监控
//
// Windows 安全特性:
//   1. CREATE_SUSPENDED 创建进程，绑定 Job 后再 ResumeThread，杜绝竞态逃逸
//   2. JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE — Job 关闭则整棵进程树被系统秒杀
//   3. 禁用 BREAKAWAY — 子进程无法脱离沙箱
//   4. JOB_OBJECT_LIMIT_ACTIVE_PROCESS — 限制进程树最大进程数
//   5. CreateRestrictedToken — LUA_TOKEN + WRITE_RESTRICTED（restricting SID 为
//      “用户 SID + 未禁用的组”，即只剥夺经 Administrators 等被禁用组的写权限），
//      剥离 SeDebugPrivilege / SeImpersonatePrivilege / SeCreateGlobalPrivilege 等高危特权
//   6. 内存限制 — Job Object process_memory_limit + 轮询双重保障；
//      峰值优先取 PeakJobMemoryUsed（整棵 Job 树），老系统回退
//      PeakProcessMemoryUsed / GetProcessMemoryInfo 并在 meta 标注口径
//   7. CPU 时间限制 — Job Object per-job user time limit + 轮询
//   8. 低完整性级别 — 禁止向高完整性对象写入；重标只作用于 workingDir，
//      结果目录（stdout/stderr/meta）通过已打开句柄继承，不改标签
//
// Linux 安全特性:
//   1. 命名空间阶梯: full(user/mnt/pid/net/ipc/uts) → user+mnt → 普通 fork
//   2. 只读根 + 可写绑定 (workingDir / TMPDIR)，挂载链逐项校验
//   3. untrusted fail-closed: 未拿到达标隔离（level<2 或只读根未生效）时
//      直接写 SANDBOX_ERROR 拒跑；受限环境用 CLIJUDGE_SANDBOX_ALLOW_DEGRADED=1
//      显式降级，meta.sandbox 仍标注实际 level/ro_root/mem_scope/proc_scope
//   4. cgroup v2 限额: 整棵树 memory.max/memory.peak + pids.max 兜底；
//      未委派/不可用时自动退化为主进程 VmHWM 口径（meta 标注 process）
//   5. seccomp: 恒定拦截 setpgid/setsid（防脱离进程组），mount/namespace/
//      ptrace/fsopen/keyctl/open_by_handle_at 等敌意调用 → SIGSYS（SECCOMP）
//   6. 进程数: maxProcesses==1 时 seccomp 拒绝创建进程；其余按进程组轮询
//   7. 126/127 统一视为沙箱安装失败 → SANDBOX_ERROR（与 Windows 侧一致）
//
// macOS 安全特性:
//   1. Seatbelt（sandbox_init + SBPL）: 以 (deny default) 为起点，
//      读全放行（对齐 Linux 只读根）、写仅限 workingDir/TMPDIR、
//      (deny network*) 封网、maxProcesses==1 时不放行 process-fork、
//      process-exec 仅允许程序自身 —— 对应 Linux 的只读根 + seccomp + 空网卡
//   2. 资源限制: setrlimit(CPU/STACK/FSIZE/CORE) 兜底 + 父进程 5ms 轮询
//      proc_pid_rusage(ri_phys_footprint) 判 MLE、proc_listpids(PROC_PGRP_ONLY)
//      判进程数，超限整组 SIGKILL
//   3. 内存口径为单进程 phys_footprint（meta.mem_scope=process），无 cgroup 等价物；
//      不设 RLIMIT_AS/RLIMIT_DATA —— dyld 共享缓存的虚拟地址空间与 RLIMIT_DATA
//      的基线占用都远超常见内存限制，设了会让正常程序连库都加载不了 / 首次 malloc
//      即失败（实测），因此内存判定完全交给轮询
//   4. untrusted fail-closed: Seatbelt 安装失败 → 子进程 _exit(126) → SANDBOX_ERROR；
//      预检失败（宿主已被沙箱包裹等）直接拒跑，受限环境可用
//      CLIJUDGE_SANDBOX_ALLOW_DEGRADED=1 降级为仅 rlimit + 轮询（level 0）
//   5. 126/127 统一视为沙箱安装失败 → SANDBOX_ERROR（与其它平台一致）
//
// 文件 IO（三平台）:
//   sandbox_run(..., fileMounts) 把主机文件/目录以只读方式放到 workingDir 下的
//   相对路径（如 "data/1.in"），程序直接按相对路径打开即可。Linux 用
//   bind mount + remount ro；Windows 无挂载命名空间，复制到目标并置只读属性；
//   macOS 建符号链接指向主机原件，写保护由 SBPL 的 file-write* 白名单保证
//   （原始文件不会被程序修改）。相对路径拒绝 ".."、绝对路径与符号链接逃逸。
//
// 编译: g++ -O2 -static -o clijudge src/main.cpp -lpsapi -luserenv (仅 Windows 需链接库)
//       macOS: clang++ -std=c++17 -O2 -I include -o clijudge src/main.cpp
//              （sandbox_init 属 libSystem，无需额外 -l 参数）
// 用法: 通过 main.cpp 调用 sandbox_run() 函数
//
// 结构说明: Windows / Linux / macOS 实现以 #ifdef 分支并列（spawn、隔离、
// 轮询等平台强相关逻辑各自实现）；POSIX 公共底座（结果结构、路径解析、
// 最小环境、文件映射准备、元数据写入、诊断埋点）由 Linux/macOS 共用。

#include <string>
#include <vector>
#include <cstdio>

namespace clijudge {

// ── 沙箱内额外文件映射（文件 IO 题目）────────────────────────
// hostPath:    主机上的文件或目录
// sandboxPath: 沙箱内相对于 workingDir 的路径（如 "data/1.in"），程序按相对
//              路径打开即可。只读语义：Linux 用 bind mount + remount ro；
//              Windows 无挂载命名空间，复制到目标并置只读属性（原始文件
//              不会被程序修改）。
struct SandboxFileMount {
    std::string hostPath;
    std::string sandboxPath;
};

// 归一化沙箱内相对路径：统一为 a/b/c；拒绝绝对路径、盘符、"." / ".."、
// 空组件与末尾分隔符，防止逃出 workingDir。
inline bool sbxNormalizeRelPath(const std::string& rel, std::string& out) {
    out.clear();
    size_t end = rel.size();
    while (end > 0 && (rel[end - 1] == '/' || rel[end - 1] == '\\')) end--;
    if (end == 0) return false;
    const std::string s = rel.substr(0, end);
    if (s[0] == '/' || s[0] == '\\') return false;
    if (s.size() >= 2 && s[1] == ':' &&
        ((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z')))
        return false;
    std::string cur;
    for (size_t i = 0; i <= s.size(); i++) {
        if (i == s.size() || s[i] == '/' || s[i] == '\\') {
            if (cur.empty() || cur == "." || cur == "..") return false;
            if (!out.empty()) out += '/';
            out += cur;
            cur.clear();
        } else {
            cur += s[i];
        }
    }
    return !out.empty();
}

// 平台各自实现：保证 meta 路径可用（恶意预置同名目录时删除占位）
inline void ensureMetaPath(const char* path);

// 平台各自实现：同目录临时文件原子替换（避免半截 JSON 被上层读到）
inline bool replaceFileAtomic(const char* tmp, const char* dst);

// 写入评测元数据 JSON（公共实现，三平台共用）
// signal 字段做 JSON 转义，防止引号/反斜杠破坏元数据。
// extraFields 为可选附加片段（以逗号开头，如 ",\"sandbox\":{...}"），
// 上层按需读取，旧版本忽略未知字段。
// 先写 <path>.tmp 再原子替换：进程被杀/磁盘写失败时不会留下半截 JSON。
inline void writeMeta(const char* path, int exitCode, unsigned long timeMs,
                      unsigned long long memKB, const char* signal,
                      const char* extraFields = nullptr) {
    ensureMetaPath(path);
    std::string tmp = std::string(path) + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return;
    std::string sig(signal ? signal : "");
    std::string esc;
    for (char c : sig) {
        if (c == '"' || c == '\\') esc += '\\';
        esc += c;
    }
    fprintf(f, "{\"exit_code\":%d,\"time_used\":%lu,\"memory_used\":%llu,\"signal\":\"%s\"%s}",
            exitCode, timeMs, memKB, esc.c_str(),
            (extraFields && extraFields[0]) ? extraFields : "");
    fflush(f);
    fclose(f);
    replaceFileAtomic(tmp.c_str(), path);
}

} // namespace clijudge

#ifdef _WIN32

#ifndef WINVER
#define WINVER 0x0600
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#ifndef NTDDI_VERSION
#define NTDDI_VERSION 0x06000000
#endif
#include <windows.h>
#include <psapi.h>
#include <aclapi.h>
#include <sddl.h>
#include <userenv.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#include <map>
#include <mutex>
#include <algorithm>
#include <cctype>
#include <filesystem>

#ifdef _MSC_VER
#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "userenv.lib")
#endif

namespace clijudge {

// ── 构造子进程最小白名单环境块 ─────────────────────────────
// 子进程不应继承父进程完整环境变量（可能含 API 密钥等敏感值）。
// 只保留运行解释器/编译产物所需的最小集合（PATH / SystemRoot / TEMP /
// TMP / COMPUTERNAME / USERNAME / OS），避免环境变量探测与密钥泄露。
// extraEnv 中的 "K=V" 追加/覆盖到环境块。
// 返回 CreateProcess lpEnvironment 格式的内存块（VAR=value\0 ... \0\0）。
inline std::vector<char> buildMinEnvBlock(const std::vector<std::string>& extraEnv = {}) {
    const char* names[] = {
        "PATH", "SystemRoot", "TEMP", "TMP", "COMPUTERNAME",
        "USERNAME", "USERPROFILE", "OS", "PATHEXT", "HOMEDRIVE",
        "HOMEPATH", "NUMBER_OF_PROCESSORS", "PROCESSOR_ARCHITECTURE"
    };
    std::vector<std::string> entries;
    for (const char* n : names) {
        const char* v = getenv(n);
        if (v && v[0]) entries.push_back(std::string(n) + "=" + v);
    }
    for (const auto& kv : extraEnv) {
        size_t eq = kv.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        std::string key = kv.substr(0, eq);
        bool replaced = false;
        for (auto& e : entries) {
            if (e.compare(0, key.size(), key) == 0 && e.size() > key.size() && e[key.size()] == '=') {
                e = kv;
                replaced = true;
                break;
            }
        }
        if (!replaced) entries.push_back(kv);
    }
    std::string block;
    for (const auto& e : entries) {
        block += e;
        block += '\0';
    }
    block += '\0'; // 结束空串
    return std::vector<char>(block.begin(), block.end());
}

// ── Windows CRT 命令行参数转义（MSDN "Parsing C Command-Line Arguments"）──
// 规则：反斜杠序列在引号内是转义符——偶数个 \ 表示字面反斜杠，奇数个 \ 表示
// 转义后面的引号。因此进入/退出引号前必须按"需要多少字面反斜杠就翻倍"处理：
//   1) 对参数中每段连续反斜杠，若其后面紧跟 `"`，反斜杠数量翻倍；
//   2) 参数尾部的连续反斜杠翻倍（其后是收尾引号）。
// 否则路径如 C:\foo"bar 会被解析错乱，甚至被注入改变命令结构。
inline std::string quoteCmdArg(const char* arg) {
    std::string out = "\"";
    size_t backslashes = 0;
    for (const char* p = arg; *p; p++) {
        if (*p == '\\') { backslashes++; continue; }
        if (*p == '"') {
            // 引号前的反斜杠全部翻倍（转义这些反斜杠，避免它们转义引号）
            out.append(backslashes * 2, '\\');
            out += "\\\""; // 转义引号本身
            backslashes = 0;
        } else {
            out.append(backslashes, '\\');
            out += *p;
            backslashes = 0;
        }
    }
    // 参数尾部反斜杠翻倍（其后是收尾引号）
    out.append(backslashes * 2, '\\');
    out += '"';
    return out;
}

// ── 打开当前进程令牌（完整权限）────────────────────────────
// 关键：必须带 TOKEN_ASSIGN_PRIMARY，否则派生出的受限令牌缺少该访问权，
// CreateProcessAsUser 会报 ERROR_ACCESS_DENIED。
inline HANDLE openSelfTokenFull() {
    HANDLE hTok = NULL;
    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT,
                          &hTok))
        return NULL;
    return hTok;
}

// ── 从指定基令牌创建受限令牌: 禁用特权组 + 剥离高危特权 ────
// 令牌同时打上 LUA_TOKEN 与 WRITE_RESTRICTED:
//   LUA_TOKEN        — 以受限用户（LUA）语义运行，提权启动时管理员组同样被过滤
//   WRITE_RESTRICTED — 写访问额外用 restricting SID 复核；restricting SID 取
//                      当前用户 SID，使通过 Administrators 等组获得的写权限失效，
//                      但工作目录/临时文件（DACL 直接授予用户）仍可写，
//                      不影响编译器产物与 stdout/stderr 重定向落盘
inline HANDLE createRestrictedTokenFrom(HANDLE hCurrentToken) {
    if (!hCurrentToken) return NULL;

    std::vector<LUID> denyLuids;
    const char* privNames[] = {
        SE_DEBUG_NAME, SE_IMPERSONATE_NAME, SE_ASSIGNPRIMARYTOKEN_NAME,
        SE_TCB_NAME, SE_LOAD_DRIVER_NAME, SE_BACKUP_NAME,
        SE_RESTORE_NAME, SE_SECURITY_NAME, SE_TAKE_OWNERSHIP_NAME,
        SE_MANAGE_VOLUME_NAME, SE_CREATE_PAGEFILE_NAME,
        SE_SHUTDOWN_NAME, SE_SYSTEM_ENVIRONMENT_NAME, SE_UNDOCK_NAME,
        SE_PROF_SINGLE_PROCESS_NAME, SE_INCREASE_QUOTA_NAME,
        SE_INC_BASE_PRIORITY_NAME, SE_CREATE_SYMBOLIC_LINK_NAME,
        SE_CREATE_GLOBAL_NAME,
    };
    for (const char* name : privNames) {
        LUID luid;
        if (LookupPrivilegeValueA(NULL, name, &luid))
            denyLuids.push_back(luid);
    }

    std::vector<LUID_AND_ATTRIBUTES> privsToDelete;
    for (const auto& luid : denyLuids)
        privsToDelete.push_back({ luid, 0 });

    // 禁用特权组：Administrators / Backup Operators / Replicate / Print Operators
    SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    PSID groupSids[4] = { NULL, NULL, NULL, NULL };
    DWORD groupAuth[4][2] = {
        { SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS },
        { SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_BACKUP_OPS },
        { SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_REPLICATOR },
        { SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_PRINT_OPS },
    };
    std::vector<SID_AND_ATTRIBUTES> groupsToDisable;
    for (int i = 0; i < 4; i++) {
        if (AllocateAndInitializeSid(&nt, 2, groupAuth[i][0], groupAuth[i][1],
                                     0, 0, 0, 0, 0, 0, &groupSids[i]))
            groupsToDisable.push_back({ groupSids[i], 0 });
    }

    // 取当前用户 SID 作为唯一 restricting SID（失败则退回仅 LUA_TOKEN，
    // 避免空 restricting 列表把一切写访问都拒掉）
    PSID userSid = NULL;
    std::vector<unsigned char> userBuf;
    DWORD userLen = 0;
    GetTokenInformation(hCurrentToken, TokenUser, NULL, 0, &userLen);
    if (userLen) {
        userBuf.resize(userLen);
        if (GetTokenInformation(hCurrentToken, TokenUser, userBuf.data(), userLen, &userLen))
            userSid = ((TOKEN_USER*)userBuf.data())->User.Sid;
    }
    // 写访问额外用 restricting SID 复核。取“用户 SID + 所有未禁用的组”，
    // 只把被禁用的组（如 Administrators）排除在写权限之外；若 restricting
    // 列表只放用户 SID，CPython / .NET 运行时会因初始化阶段的对象创建
    // 被拒而启动失败（0xC0000142）。
    std::vector<SID_AND_ATTRIBUTES> restrictList;
    std::vector<unsigned char> groupBuf;
    if (userSid) {
        SID_AND_ATTRIBUTES sa = { userSid, 0 };
        restrictList.push_back(sa);
    }
    DWORD glen = 0;
    GetTokenInformation(hCurrentToken, TokenGroups, NULL, 0, &glen);
    if (glen) {
        groupBuf.resize(glen);
        if (GetTokenInformation(hCurrentToken, TokenGroups, groupBuf.data(), glen, &glen)) {
            TOKEN_GROUPS* tg = (TOKEN_GROUPS*)groupBuf.data();
            for (DWORD i = 0; i < tg->GroupCount; ++i) {
                if (!(tg->Groups[i].Attributes & (SE_GROUP_ENABLED | SE_GROUP_LOGON_ID))) continue;
                bool denied = false;
                for (const auto& d : groupsToDisable) {
                    if (EqualSid(d.Sid, tg->Groups[i].Sid)) { denied = true; break; }
                }
                if (denied) continue;
                SID_AND_ATTRIBUTES sa = { tg->Groups[i].Sid, 0 };
                restrictList.push_back(sa);
            }
        }
    }
    DWORD restrictCount = (DWORD)restrictList.size();

    DWORD flags = LUA_TOKEN;
    if (restrictCount) flags |= WRITE_RESTRICTED;

    HANDLE hRestricted = NULL;
    BOOL ok = CreateRestrictedToken(
        hCurrentToken, flags,
        (DWORD)groupsToDisable.size(), groupsToDisable.empty() ? NULL : groupsToDisable.data(),
        (DWORD)privsToDelete.size(), privsToDelete.data(),
        restrictCount, restrictCount ? restrictList.data() : NULL,
        &hRestricted
    );
    for (int i = 0; i < 4; i++)
        if (groupSids[i]) LocalFree(groupSids[i]);
    return ok ? hRestricted : NULL;
}

inline HANDLE createRestrictedToken() {
    HANDLE hTok = openSelfTokenFull();
    HANDLE hRes = createRestrictedTokenFrom(hTok);
    if (hTok) CloseHandle(hTok);
    return hRes;
}

// ── 启用当前进程特权（CreateProcessAsUser 所需）────────────
// CreateProcessAsUser 要求调用进程持有 SeAssignPrimaryTokenPrivilege
// 和 SeIncreaseQuotaPrivilege 特权。普通用户令牌中这两个特权通常不存在
//（甚至无法启用），只有提权/服务环境下才可能可用。
inline void enablePrivilege(const char* name) {
    HANDLE hTok = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hTok))
        return;
    LUID luid;
    if (!LookupPrivilegeValueA(NULL, name, &luid)) { CloseHandle(hTok); return; }
    TOKEN_PRIVILEGES tp = {};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Luid = luid;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    AdjustTokenPrivileges(hTok, FALSE, &tp, 0, NULL, NULL);
    CloseHandle(hTok);
}

// ── 查询特权是否已启用 ─────────────────────────────────────
// 注意: GetTokenInformation 需要先查询长度再分配，否则特权较多时
// 会返回 ERROR_INSUFFICIENT_BUFFER。
inline bool hasPrivilege(const char* name) {
    HANDLE hTok = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hTok))
        return false;
    LUID luid;
    if (!LookupPrivilegeValueA(NULL, name, &luid)) {
        CloseHandle(hTok);
        return false;
    }
    DWORD len = 0;
    GetTokenInformation(hTok, TokenPrivileges, NULL, 0, &len);
    if (!len) { CloseHandle(hTok); return false; }
    std::vector<char> buf(len);
    BOOL ok = GetTokenInformation(hTok, TokenPrivileges, buf.data(), len, &len);
    CloseHandle(hTok);
    if (!ok) return false;
    TOKEN_PRIVILEGES* tp = (TOKEN_PRIVILEGES*)buf.data();
    for (DWORD i = 0; i < tp->PrivilegeCount; i++)
        if (tp->Privileges[i].Luid.HighPart == luid.HighPart && tp->Privileges[i].Luid.LowPart == luid.LowPart &&
            (tp->Privileges[i].Attributes & SE_PRIVILEGE_ENABLED))
            return true;
    return false;
}

// ── 路径辅助 ───────────────────────────────────────────────
inline std::wstring utf8ToWide(const char* s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    std::wstring ws(n > 0 ? (size_t)n - 1 : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s, -1, &ws[0], n);
    return ws;
}

// ── 原子替换 meta 文件（UTF-8 路径走 W 系 API）───────────────
inline bool replaceFileAtomic(const char* tmp, const char* dst) {
    std::wstring wtmp = utf8ToWide(tmp);
    std::wstring wdst = utf8ToWide(dst);
    if (MoveFileExW(wtmp.c_str(), wdst.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return true;
    DeleteFileW(wtmp.c_str());
    return false;
}

inline std::wstring dirNameW(const std::wstring& p) {
    size_t pos = p.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return L"";
    if (pos == 0) return p.substr(0, 1);
    return p.substr(0, pos);
}

inline std::wstring baseNameW(const std::wstring& p) {
    size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? p : p.substr(pos + 1);
}

// ── 目录遍历上限 ──────────────────────────────────────────
// 选手可在工作目录内构造超深/超宽目录树，让递归遍历耗尽栈或拖死判题；
// 所有递归遍历统一受深度与条目数约束。超限时：
//   - 快照/清理/打标签：直接停止（保留剩余部分，不影响判题结论）
//   - 输出超限核验：保守返回"超限"（无法完整核验 → fail-closed 判 OLE）
constexpr int kSbxScanMaxDepth = 64;
constexpr size_t kSbxScanMaxEntries = 200000;

// ── 写元数据 JSON 到文件 ──────────────────────────────────
// 递归删除目录树（用于清理被恶意创建的目录型 _meta.json）
// 遇到 junction/符号链接只删链接本身, 绝不跟随 — 选手可在可写 cwd 里预置
// _meta.json junction 指向任意目录, 跟随会把目标目录树删空。
inline void deleteTreeWRec(const wchar_t* root, int depth) {
    if (depth > kSbxScanMaxDepth) return;
    std::wstring pat = std::wstring(root) + L"\\*";
    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW(pat.c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            std::wstring sub = std::wstring(root) + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryW(sub.c_str());
                else DeleteFileW(sub.c_str());
                continue;
            }
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                deleteTreeWRec(sub.c_str(), depth + 1);
            else
                DeleteFileW(sub.c_str());
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }
    RemoveDirectoryW(root);
}

inline void deleteTreeW(const wchar_t* root) { deleteTreeWRec(root, 0); }

// 写入元数据前确保 metaFile 不是目录。
// 恶意提交可在 workDir 内预创建名为 _meta.json 的目录，导致 fopen("w") 失败、
// 元数据丢失（executor 读不到 meta → 回退到进程退出码，判题信息失真）。
// 目录型 _meta.json 还可能是 junction → 只删链接本身, 不递归跟随 (见 deleteTreeW)。
inline void ensureMetaPath(const char* path) {
    std::wstring wp = utf8ToWide(path);
    DWORD attr = GetFileAttributesW(wp.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) return;
    if (attr & FILE_ATTRIBUTE_REPARSE_POINT) {
        if (attr & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryW(wp.c_str());
        else DeleteFileW(wp.c_str());
        return;
    }
    if (attr & FILE_ATTRIBUTE_DIRECTORY)
        deleteTreeW(wp.c_str());
}

// ── 递归把 root 下所有文件/目录的强制完整性标签设为 LOW ──────
// 用于受限令牌 + Low-IL 路径：子进程以 Low IL 运行，若 workDir 仍是 Medium
// 标签，完整性强制策略（no-write-up）会拒绝其写入。
inline void setLowLabelOnPath(const wchar_t* path, DWORD inh) {
    PSID lowSid = NULL;
    SID_IDENTIFIER_AUTHORITY ia = SECURITY_MANDATORY_LABEL_AUTHORITY;
    if (!AllocateAndInitializeSid(&ia, 1, SECURITY_MANDATORY_LOW_RID, 0, 0, 0, 0, 0, 0, 0, &lowSid)) return;
    DWORD sidLen = GetLengthSid(lowSid);
    DWORD aceSize = sizeof(SYSTEM_MANDATORY_LABEL_ACE) + sidLen - sizeof(DWORD);
    DWORD aclSize = sizeof(ACL) + aceSize;

    PACL pAcl = (PACL)LocalAlloc(LPTR, aclSize);
    if (pAcl && InitializeAcl(pAcl, aclSize, ACL_REVISION)) {
        SYSTEM_MANDATORY_LABEL_ACE* mace = (SYSTEM_MANDATORY_LABEL_ACE*)LocalAlloc(LPTR, aceSize);
        if (mace) {
            mace->Header.AceType = SYSTEM_MANDATORY_LABEL_ACE_TYPE;
            mace->Header.AceFlags = (BYTE)inh;
            mace->Header.AceSize = (WORD)aceSize;
            mace->Mask = SYSTEM_MANDATORY_LABEL_NO_WRITE_UP;
            CopySid(sidLen, &mace->SidStart, lowSid);
            if (AddAce(pAcl, ACL_REVISION, MAXDWORD, mace, aceSize))
                SetNamedSecurityInfoW((LPWSTR)path, SE_FILE_OBJECT,
                                      LABEL_SECURITY_INFORMATION, NULL, NULL, NULL, pAcl);
            LocalFree(mace);
        }
    }
    if (pAcl) LocalFree(pAcl);
    LocalFree(lowSid);
}

inline void setLowLabelRecursiveRec(const wchar_t* root, int depth) {
    if (depth > kSbxScanMaxDepth) return;
    setLowLabelOnPath(root, CONTAINER_INHERIT_ACE | OBJECT_INHERIT_ACE);
    std::wstring pat = std::wstring(root) + L"\\*";
    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW(pat.c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            std::wstring sub = std::wstring(root) + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue; // 不跟随链接
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                setLowLabelRecursiveRec(sub.c_str(), depth + 1);
            else
                setLowLabelOnPath(sub.c_str(), 0);
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }
}

inline void setLowLabelRecursive(const wchar_t* root) { setLowLabelRecursiveRec(root, 0); }

// ── 创建 Job Object 并设置安全限制 ─────────────────────────
// cpuLimitMs: 累计 CPU 时间硬限 (0 = 不限)。启用 JOB_OBJECT_LIMIT_JOB_TIME 后
// Job 到时由系统终止整棵进程树 (对齐 Linux RLIMIT_CPU 语义)。按 RLIMIT_CPU 同款
// 公式放宽到 ceil(ms/1000)+1 秒 — 软墙钟限额由轮询判定, 此处只兜底 CPU 失控。
inline HANDLE createJob(DWORD timeLimitMs, SIZE_T memLimitBytes, DWORD maxProcs, DWORD cpuLimitMs) {
    HANDLE hJob = CreateJobObjectA(NULL, NULL);
    if (!hJob) return NULL;

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli = {};
    jeli.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
        JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
    // 绝对不设置 JOB_OBJECT_LIMIT_BREAKAWAY_OK / SILENT_BREAKAWAY_OK

    // maxProcs == 0 表示不限（不设置 ACTIVE_PROCESS，避免旧系统把 0 当作 1）
    if (maxProcs > 0) {
        jeli.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
        jeli.BasicLimitInformation.ActiveProcessLimit = maxProcs;
    }

    if (cpuLimitMs > 0) {
        jeli.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_JOB_TIME;
        jeli.BasicLimitInformation.PerJobUserTimeLimit.QuadPart = (LONGLONG)cpuLimitMs * 10000;
    }

    if (memLimitBytes > 0) {
        jeli.ProcessMemoryLimit = memLimitBytes;
        jeli.JobMemoryLimit = memLimitBytes;
        jeli.BasicLimitInformation.LimitFlags |=
            JOB_OBJECT_LIMIT_PROCESS_MEMORY | JOB_OBJECT_LIMIT_JOB_MEMORY;
    }

    if (!SetInformationJobObject(hJob, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli))) {
        CloseHandle(hJob);
        return NULL;
    }
    return hJob;
}

// ── 查询 Job 峰值内存 (KB) ─────────────────────────────────
// 用 PeakJobMemoryUsed 覆盖整棵进程树（PeakProcessMemoryUsed 只统计主进程）。
// 极旧系统该字段为 0 时回退到主进程峰值，并由 usedFallback 标注口径。
inline SIZE_T getJobPeakMemKB(HANDLE hJob, bool* usedFallback = nullptr) {
    if (usedFallback) *usedFallback = false;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info = {};
    DWORD retLen = 0;
    if (!QueryInformationJobObject(hJob, JobObjectExtendedLimitInformation, &info, sizeof(info), &retLen))
        return 0;
    if (info.PeakJobMemoryUsed > 0)
        return info.PeakJobMemoryUsed / 1024;
    if (usedFallback) *usedFallback = true;
    return info.PeakProcessMemoryUsed / 1024;
}

// ── 沙箱运行结果结构 ──────────────────────────────────────
struct SandboxResult {
    int exitCode;
    DWORD timeUsedMs;
    SIZE_T memoryUsedKB;
    const char* signal;
    bool success;
};

// ── 标准句柄配置（线程安全，替代 SetStdHandle 全局交换）──────
// inherit=true  : 使用本进程标准句柄（旧行为，兼容调用）
// inherit=false : 按 Path（沙箱内部打开文件）或 hStd*（管道端，调用方创建）
//                 为子进程指定 stdin/stdout/stderr。句柄默认非继承，
//                 仅在 CreateProcess 窗口内临时开启继承，互斥量保护，
//                 防止并行评测时句柄被其它子进程错误继承。
struct SandboxStdio {
    bool inherit = true;
    std::string stdinPath;
    std::string stdoutPath;
    std::string stderrPath;
    HANDLE hStdin = NULL;
    HANDLE hStdout = NULL;
    HANDLE hStderr = NULL;
};

// spawn 窗口互斥：打开可继承句柄 → CreateProcess → 关闭，全程持锁。
// 与 system()/其它 spawn 并发时保证可继承句柄集一致。
inline std::mutex& spawnMutex() {
    static std::mutex m;
    return m;
}

// ── E1: 工作目录文件基线 (Windows 无 RLIMIT_FSIZE, 快照+轮询模拟) ──
// 基线在 ResumeThread 前采集; 只把子进程新写/改写且单文件超限的记为
// OUTPUT_LIMIT — 预置测试数据与元数据不计 (对齐 Linux "只算被限制进程
// 自己写出的文件" 语义)。范围仅 workingDir (RLIMIT_FSIZE 同样不约束
// 子进程在其它路径的写入)。
struct FileSnap {
    ULONGLONG mtime;
    ULONGLONG size;
};
inline void snapshotTreeWRec(const std::wstring& root, std::map<std::wstring, FileSnap>& out,
                             int depth, size_t& entries) {
    if (root.empty() || depth > kSbxScanMaxDepth) return;
    std::wstring pat = root + L"\\*";
    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW(pat.c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        if (++entries > kSbxScanMaxEntries) break;
        std::wstring sub = root + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue; // 不跟随链接
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            snapshotTreeWRec(sub, out, depth + 1, entries);
        } else {
            ULARGE_INTEGER mt, sz;
            mt.LowPart = fd.ftLastWriteTime.dwLowDateTime;
            mt.HighPart = fd.ftLastWriteTime.dwHighDateTime;
            sz.LowPart = fd.nFileSizeLow;
            sz.HighPart = fd.nFileSizeHigh;
            out[sub] = { mt.QuadPart, sz.QuadPart };
        }
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);
}

inline void snapshotTreeW(const std::wstring& root, std::map<std::wstring, FileSnap>& out) {
    size_t entries = 0;
    snapshotTreeWRec(root, out, 0, entries);
}
// 存在于基线且 mtime+size 均未变 → 保留件不计; 新写/改写件超过 limit → 超限
inline bool treeLimitExceededWRec(const std::wstring& root, size_t limit,
                                  const std::map<std::wstring, FileSnap>& base,
                                  int depth, size_t& entries) {
    if (root.empty() || limit == 0) return false;
    if (depth > kSbxScanMaxDepth) return true; // 无法完整核验 → 保守判超限
    std::wstring pat = root + L"\\*";
    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW(pat.c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return false;
    bool exceeded = false;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        if (++entries > kSbxScanMaxEntries) { exceeded = true; break; }
        std::wstring sub = root + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (treeLimitExceededWRec(sub, limit, base, depth + 1, entries)) { exceeded = true; break; }
        } else {
            ULARGE_INTEGER mt, sz;
            mt.LowPart = fd.ftLastWriteTime.dwLowDateTime;
            mt.HighPart = fd.ftLastWriteTime.dwHighDateTime;
            sz.LowPart = fd.nFileSizeLow;
            sz.HighPart = fd.nFileSizeHigh;
            auto it = base.find(sub);
            bool preserved = (it != base.end() && it->second.mtime == mt.QuadPart &&
                              it->second.size == sz.QuadPart);
            if (!preserved && sz.QuadPart > (ULONGLONG)limit) { exceeded = true; break; }
        }
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);
    return exceeded;
}

inline bool treeLimitExceededW(const std::wstring& root, size_t limit,
                               const std::map<std::wstring, FileSnap>& base) {
    size_t entries = 0;
    return treeLimitExceededWRec(root, limit, base, 0, entries);
}

// ── 文件 IO: 把主机目录内容复制进已存在的目标目录 ───────────
// 跳过 reparse point（符号链接/联接），防止跟随到沙箱外。
inline bool sbxCopyDirIntoW(const std::wstring& src, const std::wstring& dst, int depth) {
    if (depth > kSbxScanMaxDepth) return false;
    std::wstring pattern = src + L"\\*";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    bool ok = true;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) { ok = false; continue; }
        std::wstring s = src + L"\\" + fd.cFileName;
        std::wstring d = dst + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!CreateDirectoryW(d.c_str(), NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
                ok = false;
                continue;
            }
            if (!sbxCopyDirIntoW(s, d, depth + 1)) ok = false;
        } else {
            if (!CopyFileW(s.c_str(), d.c_str(), FALSE)) { ok = false; continue; }
            DWORD attrs = GetFileAttributesW(d.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES)
                SetFileAttributesW(d.c_str(), attrs | FILE_ATTRIBUTE_READONLY);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return ok;
}

// ── 文件 IO: 按相对路径把主机文件/目录放进 workingDir ────────
// Windows 无挂载命名空间 → 复制实现（原始文件不被程序修改）。逐级创建并
// 校验目标目录，拒绝 reparse point，防止工作目录内预置的联接把复制导向外部。
inline void sbxApplyFileMountsW(const std::string& workingDir,
                                const std::vector<SandboxFileMount>& mounts) {
    if (mounts.empty() || workingDir.empty()) return;
    std::error_code ec;
    std::wstring rootW = utf8ToWide(std::filesystem::absolute(workingDir, ec).string().c_str());
    if (ec) rootW = utf8ToWide(workingDir.c_str());
    for (const auto& fm : mounts) {
        std::string rel;
        if (fm.hostPath.empty() || !sbxNormalizeRelPath(fm.sandboxPath, rel)) continue;
        std::wstring hostW = utf8ToWide(fm.hostPath.c_str());
        DWORD ha = GetFileAttributesW(hostW.c_str());
        if (ha == INVALID_FILE_ATTRIBUTES || (ha & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        const bool hostDir = (ha & FILE_ATTRIBUTE_DIRECTORY) != 0;

        std::wstring dst = rootW;
        bool bad = false;
        size_t pos = 0;
        while (true) {
            size_t sep = rel.find('/', pos);
            bool last = (sep == std::string::npos);
            std::string comp = rel.substr(pos, last ? std::string::npos : sep - pos);
            std::wstring next = dst + L"\\" + utf8ToWide(comp.c_str());
            DWORD da = GetFileAttributesW(next.c_str());
            if (last && !hostDir) {
                // 目标文件: 已存在且为目录/联接 → 拒绝覆盖
                if (da != INVALID_FILE_ATTRIBUTES &&
                    ((da & FILE_ATTRIBUTE_DIRECTORY) || (da & FILE_ATTRIBUTE_REPARSE_POINT))) {
                    bad = true;
                    break;
                }
            } else {
                if (da == INVALID_FILE_ATTRIBUTES) {
                    if (!CreateDirectoryW(next.c_str(), NULL) &&
                        GetLastError() != ERROR_ALREADY_EXISTS) { bad = true; break; }
                    da = GetFileAttributesW(next.c_str());
                }
                if (da == INVALID_FILE_ATTRIBUTES ||
                    (da & FILE_ATTRIBUTE_REPARSE_POINT) ||
                    !(da & FILE_ATTRIBUTE_DIRECTORY)) { bad = true; break; }
            }
            dst = next;
            if (last) break;
            pos = sep + 1;
        }
        if (bad) continue;

        if (hostDir) {
            sbxCopyDirIntoW(hostW, dst, 0);
        } else if (CopyFileW(hostW.c_str(), dst.c_str(), FALSE)) {
            DWORD attrs = GetFileAttributesW(dst.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES)
                SetFileAttributesW(dst.c_str(), attrs | FILE_ATTRIBUTE_READONLY);
        }
    }
}

// ── 主运行函数 ─────────────────────────────────────────────
// timeLimitMs: 时间限制（毫秒）
// memLimitMB: 内存限制（MB）
// maxProcesses: 最大进程数
// metaFile: 元数据输出文件路径
// exePath: 要执行的程序路径
// args: 程序参数列表
// fileIoMode: 兼容保留（文件 IO 由 fileMounts 实现）
// io: 标准句柄配置（nullptr = 继承本进程句柄）
// workingDir: 子进程工作目录（空 = 继承）
// extraEnv: 追加环境变量 "K=V"
// outputLimitBytes: stdout 文件大小上限（0 = 不限制）
// trusted: 可信运行（编译器 / Special Judge 等需要在临时目录写文件的工具）。
//          true 时 Windows 分支跳过受限令牌与低完整性级别（与 LemonLime
//          的非沙箱编译一致）; 选手程序必须保持 false。
// fileMounts: 额外文件/目录映射到 workingDir 下的相对路径（只读）。
inline SandboxResult sandbox_run(
    DWORD timeLimitMs,
    SIZE_T memLimitMB,
    DWORD maxProcesses,
    const char* metaFile,
    const char* exePath,
    const std::vector<std::string>& args = {},
    bool fileIoMode = false,
    const SandboxStdio* io = nullptr,
    const std::string& workingDir = "",
    const std::vector<std::string>& extraEnv = {},
    size_t outputLimitBytes = 0,
    bool trusted = false,
    const std::vector<SandboxFileMount>& fileMounts = {}
) {
    SandboxResult result = { 0, 0, 0, "null", false };
    (void)fileIoMode;

    // 构建命令行（exe 路径含空格时必须整体加引号）
    std::string cmdLine = quoteCmdArg(exePath);
    // cmd.exe /c 的尾部由 cmd 自身的引号规则解析（非 CRT, 不认 \" 转义）:
    // 尾部若以引号开头, cmd 会剥掉首尾各一个引号 —— 因此整体再包一层引号,
    // 剥离后恰好保留命令内部的真实引号。
    bool cmdShellTail = false;
    {
        std::string base = exePath;
        size_t bp = base.find_last_of("/\\");
        if (bp != std::string::npos) base = base.substr(bp + 1);
        std::transform(base.begin(), base.end(), base.begin(),
                       [](unsigned char ch) { return (char)std::tolower(ch); });
        cmdShellTail = (base == "cmd.exe") && !args.empty() && args[0] == "/c";
    }
    if (cmdShellTail) {
        // cmd /c 的尾部由 cmd 解析：每个参数也按独立 token 转义，
        // 避免含空格/引号的参数被 cmd 拆分或改变命令结构。
        // 单一参数视为完整命令串（如 "type a & type b"）：原样交给 cmd，
        // 不能再整体加引号，否则 cmd 会把整串当作带引号的程序名解析。
        if (args.size() == 2) {
            cmdLine += " /c ";
            cmdLine += args[1];
        } else {
            cmdLine += " /c \"";
            for (size_t i = 1; i < args.size(); i++) {
                if (i > 1) cmdLine += " ";
                cmdLine += quoteCmdArg(args[i].c_str());
            }
            cmdLine += "\"";
        }
    } else {
        for (const auto& arg : args) {
            cmdLine += " ";
            cmdLine += quoteCmdArg(arg.c_str());
        }
    }
    // 命令行与工作目录走 W 系 API（支持非 ANSI 字符路径）
    std::wstring cmdBuf = utf8ToWide(cmdLine.c_str());

    SIZE_T memLimitBytes = memLimitMB * 1024 * 1024;

    // 1. 创建 Job Object
    // Job 硬限制 (阻止分配) 放宽到 4 倍, 让峰值指标能越过 1 倍阈值被轮询捕获,
    // 否则分配在到达阈值前即被拒绝, 优雅处理分配失败的程序会被误判为正常退出。
    SIZE_T jobMemLimit = memLimitBytes > 0 ? memLimitBytes * 4 : 0;
    // CPU 硬限: 对齐 Linux RLIMIT_CPU 公式 (ceil(ms/1000)+1 秒); 墙钟仍按 timeLimitMs 轮询
    const DWORD cpuLimitMs =
        timeLimitMs > 0 ? ((timeLimitMs + 999) / 1000 + 1) * 1000 : 0;
    HANDLE hJob = createJob(timeLimitMs, jobMemLimit, maxProcesses, cpuLimitMs);
    if (!hJob) {
        writeMeta(metaFile, -1, 0, 0, "SYSTEM_ERROR");
        return result;
    }

    // 2. 尝试启用特权（提权/服务环境），据此选择隔离方案
    enablePrivilege(SE_ASSIGNPRIMARYTOKEN_NAME);
    enablePrivilege(SE_INCREASE_QUOTA_NAME);

    // 2b. 构建受限令牌（禁用特权组 + 剥离高危特权）; 可信运行不降权
    HANDLE hRestricted = trusted ? NULL : createRestrictedToken();

    // 3. CREATE_SUSPENDED 创建子进程 (继承 stdio 句柄)
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput  = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError  = GetStdHandle(STD_ERROR_HANDLE);

    PROCESS_INFORMATION pi = {};
    SECURITY_ATTRIBUTES sa = {};
    sa.bInheritHandle = TRUE;

    DWORD flags = CREATE_SUSPENDED;

    // 子进程环境：最小白名单 + 调用方追加变量
    std::vector<char> envBlock = buildMinEnvBlock(extraEnv);
    LPCH lpEnv = envBlock.data();

    // 显式 stdio：spawn 窗口内持锁，打开文件/临时开启继承 → CreateProcess → 立即清理
    bool explicitIo = (io != nullptr && !io->inherit);
    // E2: 指定的 stdio 路径打不开 (磁盘满/权限/路径被预置占位) 时禁止带残缺句柄
    // 起进程 — 子进程 stdout 落空会让评测结果不可信, 直接 fail-closed。
    bool stdioFailed = false;
    std::wstring workingDirW;
    const wchar_t* workingDirPtr = NULL;
    HANDLE hIn = NULL, hOut = NULL, hErr = NULL;
    HANDLE opened[3] = { NULL, NULL, NULL };
    bool providedInherit[3] = { false, false, false };
    std::unique_lock<std::mutex> spawnLock(spawnMutex(), std::defer_lock);
    if (explicitIo) {
        spawnLock.lock();
        SECURITY_ATTRIBUTES saIo = {};
        saIo.nLength = sizeof(saIo);
        saIo.bInheritHandle = TRUE;
        if (io->hStdin) { hIn = io->hStdin; providedInherit[0] = true; SetHandleInformation(hIn, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT); }
        else if (!io->stdinPath.empty()) { hIn = opened[0] = CreateFileW(utf8ToWide(io->stdinPath.c_str()).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &saIo, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL); if (hIn == INVALID_HANDLE_VALUE) hIn = NULL, opened[0] = NULL, stdioFailed = true; }
        if (io->hStdout) { hOut = io->hStdout; providedInherit[1] = true; SetHandleInformation(hOut, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT); }
        else if (!io->stdoutPath.empty()) { hOut = opened[1] = CreateFileW(utf8ToWide(io->stdoutPath.c_str()).c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &saIo, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL); if (hOut == INVALID_HANDLE_VALUE) hOut = NULL, opened[1] = NULL, stdioFailed = true; }
        if (io->hStderr) { hErr = io->hStderr; providedInherit[2] = true; SetHandleInformation(hErr, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT); }
        else if (!io->stderrPath.empty()) { hErr = opened[2] = CreateFileW(utf8ToWide(io->stderrPath.c_str()).c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &saIo, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL); if (hErr == INVALID_HANDLE_VALUE) hErr = NULL, opened[2] = NULL, stdioFailed = true; }
        si.hStdInput = hIn;
        si.hStdOutput = hOut;
        si.hStdError = hErr;
    }
    if (!workingDir.empty()) {
        workingDirW = utf8ToWide(workingDir.c_str());
        workingDirPtr = workingDirW.c_str();
    }

    // 文件 IO: 把额外文件/目录复制进工作目录（须在 Low-IL 重标与基线快照之前）
    sbxApplyFileMountsW(workingDir, fileMounts);

    // 低完整性级别设置
    bool lowIl = true;
    {
        // 项目由 WinOJ 更名 CliJudge：新旧环境变量名均支持
        const char* env = getenv("CLIJUDGE_NO_LOWIL");
        if (!env) env = getenv("WINOJ_NO_LOWIL");
        if (env && env[0] == '1') lowIl = false;
    }
    if (lowIl && hRestricted) {
        TOKEN_MANDATORY_LABEL low = {};
        SID_IDENTIFIER_AUTHORITY ia = SECURITY_MANDATORY_LABEL_AUTHORITY;
        if (AllocateAndInitializeSid(&ia, 1, SECURITY_MANDATORY_LOW_RID, 0, 0, 0, 0, 0, 0, 0, &low.Label.Sid)) {
            low.Label.Attributes = SE_GROUP_INTEGRITY | SE_GROUP_INTEGRITY_ENABLED;
            SetTokenInformation(hRestricted, TokenIntegrityLevel, &low, sizeof(low));
            LocalFree(low.Label.Sid);
        }
    }

    // 3b. Low-IL 路径把工作目录完整性标签递归降为 LOW（在创建子进程之前完成）
    // 只作用于 workingDir：结果目录（stdout/stderr/meta）由父进程预先打开句柄，
    // 子进程通过继承句柄写入，不需要也不应改动其完整性标签。
    // 时序: 重标必须早于 CreateProcess。若在子进程已创建（挂起）时再改目录安全
    // 描述符，第三方安全/沙箱代理注入到子进程里的 DLL 会被这一动作触发，偶发把
    // 子进程卡在退出路径上不再退出（被墙钟超时杀掉）。实测（注入型代理 DLL 环境）:
    // 创建后重标 ≈ 7%（21/300），创建前重标 ≈ 1.3%（2/150）。
    bool noRelabel = false;
    {
        const char* env = getenv("CLIJUDGE_NO_RELABEL");
        if (!env) env = getenv("WINOJ_NO_RELABEL");
        if (env && env[0] == '1') noRelabel = true;
    }
    if (lowIl && !noRelabel && !workingDir.empty())
        setLowLabelRecursive(utf8ToWide(workingDir.c_str()).c_str());

    BOOL ok = FALSE;

    // 受限令牌路径; 可信运行使用普通 CreateProcess (同 LemonLime 编译行为);
    // stdio 打开失败 → 跳过创建, 落到下方 fail-closed SYSTEM_ERROR
    if (stdioFailed) {
        ok = FALSE;
    } else if (hRestricted) {
        ok = CreateProcessAsUserW(hRestricted, NULL, cmdBuf.data(), &sa, &sa, TRUE, flags, lpEnv, workingDirPtr, &si, &pi);
    } else if (trusted) {
        ok = CreateProcessW(NULL, cmdBuf.data(), &sa, &sa, TRUE, flags, lpEnv, workingDirPtr, &si, &pi);
    }

    // spawn 窗口结束：关闭本进程打开的句柄、恢复调用方句柄继承属性、释放锁
    auto cleanupSpawnHandles = [&]() {
        for (int i = 0; i < 3; i++) if (opened[i]) { CloseHandle(opened[i]); opened[i] = NULL; }
        if (providedInherit[0] && io && io->hStdin) SetHandleInformation(io->hStdin, HANDLE_FLAG_INHERIT, 0);
        if (providedInherit[1] && io && io->hStdout) SetHandleInformation(io->hStdout, HANDLE_FLAG_INHERIT, 0);
        if (providedInherit[2] && io && io->hStderr) SetHandleInformation(io->hStderr, HANDLE_FLAG_INHERIT, 0);
        if (spawnLock.owns_lock()) spawnLock.unlock();
    };
    cleanupSpawnHandles();

    // 令牌路径全部失败时 fail-closed
    if (!ok) {
        writeMeta(metaFile, -1, 0, 0, "SYSTEM_ERROR");
        CloseHandle(hJob);
        if (hRestricted) CloseHandle(hRestricted);
        return result;
    }

    // 4. 绑定到 Job Object (进程仍挂起)
    if (!AssignProcessToJobObject(hJob, pi.hProcess)) {
        TerminateProcess(pi.hProcess, 1);
        writeMeta(metaFile, -1, 0, 0, "SYSTEM_ERROR");
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CloseHandle(hJob);
        if (hRestricted) CloseHandle(hRestricted);
        return result;
    }

    // 4b. E1: ResumeThread 前取工作目录文件基线 (子进程起来之前的最后时点;
    // 此时 stdin/stdout/stderr 已按显式 IO 打开、Low-IL 标签已设, 均计入保留件)
    const bool trackFiles = (outputLimitBytes > 0 && !workingDir.empty());
    std::map<std::wstring, FileSnap> fileSnap;
    std::wstring trackDirW = utf8ToWide(workingDir.c_str());
    int treeTick = 0;
    if (trackFiles) snapshotTreeW(trackDirW, fileSnap);

    // 5. 唤醒主线程 — 进程开始执行
    ResumeThread(pi.hThread);

    // 6. 轮询等待: 每 10ms 检查内存和时间（与 Linux 侧粒度一致）
    DWORD startTime = GetTickCount();
    SIZE_T peakMemKB = 0;
    SIZE_T memLimitKB = memLimitBytes / 1024;
    bool oom = false, timeout = false, outLimited = false;
    int pollTick = 0;

    while (true) {
        DWORD waitResult = WaitForSingleObject(pi.hProcess, 10);
        if (waitResult == WAIT_OBJECT_0) break; // 进程已退出

        peakMemKB = getJobPeakMemKB(hJob);
        if (memLimitKB > 0 && peakMemKB > memLimitKB) {
            oom = true;
            break;
        }
        DWORD elapsed = GetTickCount() - startTime;
        if (timeLimitMs > 0 && elapsed >= timeLimitMs) {
            timeout = true;
            break;
        }
        // stdout 文件大小超限（Windows 无 RLIMIT_FSIZE，轮询实现）
        if (outputLimitBytes > 0 && io && !io->stdoutPath.empty() && (++pollTick % 20 == 0)) {
            HANDLE hF = CreateFileA(io->stdoutPath.c_str(), GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
            if (hF != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER li;
                if (GetFileSizeEx(hF, &li) && (size_t)li.QuadPart > outputLimitBytes) {
                    CloseHandle(hF);
                    outLimited = true;
                    break;
                }
                CloseHandle(hF);
            }
        }
        // E1: 工作目录内新写/改写文件单文件超限（每 20 拍 ≈ 200ms 查一次）
        if (trackFiles && (++treeTick % 20 == 0) &&
            treeLimitExceededW(trackDirW, outputLimitBytes, fileSnap)) {
            outLimited = true;
            break;
        }
    }

    DWORD timeUsed = GetTickCount() - startTime;

    // 终止进程 (如果是超时、OOM 或输出超限)
    if (oom || timeout || outLimited) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 500);
    }

    // 获取最终峰值内存和退出码
    // PeakJobMemoryUsed 覆盖整棵进程树；极旧系统回退主进程峰值并标注口径
    bool peakFallback = false;
    peakMemKB = getJobPeakMemKB(hJob, &peakFallback);
    if (peakMemKB == 0) {
        PROCESS_MEMORY_COUNTERS pmc;
        if (GetProcessMemoryInfo(pi.hProcess, &pmc, sizeof(pmc))) {
            peakMemKB = pmc.PeakWorkingSetSize / 1024;
            peakFallback = true;
        }
    }

    // 进程自行退出但峰值内存已超限 (Job 内存限制只阻止分配, 不会杀进程) → 补判 MLE
    if (!oom && !timeout && memLimitKB > 0 && peakMemKB > memLimitKB)
        oom = true;

    // 进程自行退出但输出文件超限 → 补判
    if (!oom && !timeout && !outLimited && outputLimitBytes > 0 && io && !io->stdoutPath.empty()) {
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (GetFileAttributesExW(utf8ToWide(io->stdoutPath.c_str()).c_str(), GetFileExInfoStandard, &fad) &&
            (size_t)(((ULONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow) > outputLimitBytes)
            outLimited = true;
    }

    // E1: 进程自行退出前最后一笔写入的补判 (轮询间隙)
    if (!oom && !timeout && !outLimited && trackFiles &&
        treeLimitExceededW(trackDirW, outputLimitBytes, fileSnap))
        outLimited = true;

    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);

    // B2: 进程自行退出且非其他限额 → 查 Job 累计 CPU 时间补判 TLE。
    // JOB_OBJECT_LIMIT_JOB_TIME 到限时系统终止整棵进程树 (退出码非 0);
    // 段错误等自发崩溃的 TotalUserTime 远小于阈值, 不会误判成超时。
    if (!oom && !timeout && !outLimited && cpuLimitMs > 0 && exitCode != 0) {
        JOBOBJECT_BASIC_ACCOUNTING_INFORMATION jba = {};
        if (QueryInformationJobObject(hJob, JobObjectBasicAccountingInformation,
                                      &jba, sizeof(jba), NULL) &&
            jba.TotalUserTime.QuadPart >= (LONGLONG)cpuLimitMs * 10000)
            timeout = true;
    }

    // 126/127 为沙箱保留退出码（子进程初始化/exec 失败），统一判 SANDBOX_ERROR
    bool sandboxError = (!oom && !timeout && !outLimited &&
                         (exitCode == 126 || exitCode == 127));

    const char* signal = "null";
    if (sandboxError) signal = "SANDBOX_ERROR";
    else if (oom) signal = "MEMORY_LIMIT";
    else if (timeout) signal = "SIGKILL";
    else if (outLimited) signal = "OUTPUT_LIMIT";

    // 7. 写元数据（附沙箱口径，便于上层知情）
    std::string extra = ",\"sandbox\":{\"level\":0,\"ro_root\":false,\"mem_scope\":\"";
    extra += peakFallback ? "process" : "job";
    extra += "\",\"proc_scope\":\"job\"}";
    writeMeta(metaFile, (int)exitCode, timeUsed, peakMemKB, signal, extra.c_str());

    // 8. 清理
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(hJob);
    if (hRestricted) CloseHandle(hRestricted);

    result.exitCode = (int)exitCode;
    result.timeUsedMs = timeUsed;
    result.memoryUsedKB = peakMemKB;
    result.signal = signal;
    result.success = !sandboxError;
    return result;
}

} // namespace clijudge

#elif defined(__linux__) || defined(__APPLE__)
// ────────────────── POSIX 公共底座（Linux / macOS 共用）──────────────────
// 仅放跨这两个平台一致的实现（结果结构、路径解析、最小环境、原子写元数据、
// 文件映射准备、诊断埋点）；隔离与资源限制按平台各自实现，见后文分支。
// 若编译器/平台既非 Linux 也非 macOS（如 FreeBSD），本头文件两侧分支都不
// 命中，sandbox_runner.hpp 退化为「无 sandbox_run 定义」——请改用 Windows
// 或 Linux/macOS 构建。

#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <chrono>
#include <string>
#include <vector>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>

#if defined(__APPLE__)
#include <sandbox.h>     // sandbox_init / SBPL（属 libSystem）
#include <libproc.h>     // proc_pid_rusage / proc_listpids
#include <mach/mach.h>
#else
#include <sys/statfs.h>
#include <sched.h>
#include <sys/syscall.h>
#include <sys/prctl.h>
#include <sys/mount.h>
#include <dirent.h>
#include <linux/seccomp.h>
#include <linux/filter.h>
#include <linux/audit.h>
#include <linux/capability.h>

// glibc 暴露 wait4（可拿到单个子进程的 rusage），但 -std=c++17 严格模式下
// <sys/wait.h> 不声明它，这里手动声明（musl/glibc 均导出该符号）。
extern "C" pid_t wait4(pid_t pid, int* wstatus, int options, struct rusage* rusage);
#endif

namespace clijudge {

// ── 沙箱运行结果结构（与 Windows 分支字段一致）──────────────
struct SandboxResult {
    int exitCode;
    unsigned int timeUsedMs;
    size_t memoryUsedKB;
    const char* signal;
    bool success;
};

// ── 标准句柄配置（线程安全：文件在 fork 后的子进程内打开）────
// inherit=true  : 使用本进程标准句柄（旧行为，兼容调用）
// inherit=false : 按 Path（子进程内打开文件）或 fdStd*（管道端）
//                 为子进程指定 stdin/stdout/stderr
struct SandboxStdio {
    bool inherit = true;
    std::string stdinPath;
    std::string stdoutPath;
    std::string stderrPath;
    int fdStdin = -1;
    int fdStdout = -1;
    int fdStderr = -1;
};

// PATH 搜索可执行文件（父进程内完成，避免 fork 后分配）
inline std::string resolveInPath(const std::string& exe) {
    if (exe.find('/') != std::string::npos) return exe;
    const char* pathEnv = getenv("PATH");
    if (!pathEnv || !pathEnv[0]) return exe;
    std::string paths(pathEnv);
    size_t pos = 0;
    while (pos <= paths.size()) {
        size_t sep = paths.find(':', pos);
        std::string dir = paths.substr(pos, sep == std::string::npos ? std::string::npos : sep - pos);
        if (dir.empty()) dir = ".";
        std::string cand = dir + "/" + exe;
        if (access(cand.c_str(), X_OK) == 0) return cand;
        if (sep == std::string::npos) break;
        pos = sep + 1;
    }
    return exe;
}

extern "C" char** environ;

// ── 确保 meta 路径可用（平台分支实现，公共 writeMeta 调用）────
// 用 lstat 而非 is_directory：后者会跟随符号链接。选手可在 cwd 预置
// _meta.json -> /some/dir 的链接，跟随会误删目标目录 / 让写元数据落到别处。
inline void ensureMetaPath(const char* path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISLNK(st.st_mode)) {
        unlink(path); // 只删链接本身
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
}

// ── 原子替换 meta 文件 ────────────────────────────────────
inline bool replaceFileAtomic(const char* tmp, const char* dst) {
    if (rename(tmp, dst) == 0) return true;
    unlink(tmp);
    return false;
}

// ── 读取 /proc/<pid>/status 的 VmHWM（峰值 RSS, kB）─────────
#if defined(__linux__)
inline size_t readVmHwmKB(pid_t pid) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
    FILE* f = fopen(path, "r");
    if (!f) return 0;
    char line[256];
    size_t kb = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "VmHWM:", 6) == 0) {
            kb = (size_t)strtoull(line + 6, nullptr, 10);
            break;
        }
    }
    fclose(f);
    return kb;
}
#endif // __linux__ (readVmHwmKB)

// ── 构造子进程最小白名单环境（语义对齐 Windows buildMinEnvBlock）──
// 子进程不应继承父进程完整环境变量（可能含 API 密钥等敏感值）。
// 只保留运行解释器/编译产物所需的最小集合（PATH/HOME/USER/LOGNAME/LANG/
// LC_ALL/LC_CTYPE/TERM/TMPDIR/JAVA_HOME/TZ），extraEnv 中的 "K=V" 追加/覆盖。
inline std::vector<std::string> buildMinEnv(const std::vector<std::string>& extraEnv = {}) {
    const char* names[] = {
        "PATH", "HOME", "USER", "LOGNAME", "LANG", "LC_ALL", "LC_CTYPE",
        "TERM", "TMPDIR", "JAVA_HOME", "TZ"
    };
    std::vector<std::string> entries;
    for (const char* n : names) {
        const char* v = getenv(n);
        if (v && v[0]) entries.push_back(std::string(n) + "=" + v);
    }
    for (const auto& kv : extraEnv) {
        size_t eq = kv.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        std::string key = kv.substr(0, eq);
        bool replaced = false;
        for (auto& e : entries) {
            if (e.compare(0, key.size(), key) == 0 && e.size() > key.size() && e[key.size()] == '=') {
                e = kv;
                replaced = true;
                break;
            }
        }
        if (!replaced) entries.push_back(kv);
    }
    return entries;
}

// ── 诊断埋点: 设置 CLIJUDGE_SANDBOX_DEBUG=<file> 时记录沙箱失败点 ──────
// 裸 write + 栈上缓冲：fork 后子进程、多线程父进程下均可安全调用。
inline void sbxDebugAppend(const char* s, size_t n) {
    const char* path = getenv("CLIJUDGE_SANDBOX_DEBUG");
    if (!path || !path[0]) return;
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return;
    while (n > 0) {
        ssize_t w = write(fd, s, n);
        if (w <= 0) break;
        s += w;
        n -= (size_t)w;
    }
    close(fd);
}
inline void sbxDebugLog(const char* site, int err, int level) {
    char buf[224];
    size_t i = 0;
    auto app = [&](const char* s) { while (*s && i < sizeof(buf) - 24) buf[i++] = *s++; };
    auto appi = [&](int x) {
        char t[16];
        int n = 0;
        unsigned int u;
        if (x < 0) { buf[i++] = '-'; u = (unsigned int)(-(long long)x); }
        else u = (unsigned int)x;
        if (u == 0) t[n++] = '0';
        while (u && n < 15) { t[n++] = (char)('0' + u % 10); u /= 10; }
        while (n) buf[i++] = t[--n];
    };
    app("sbx-FAIL site=");
    app(site);
    app(" errno=");
    appi(err);
    app(" level=");
    appi(level);
    app("\n");
    sbxDebugAppend(buf, i);
}

// ── 文件 IO 映射目标（父进程内构建，子进程只读）────────────────
// host:   主机路径（Linux bind 源 / macOS 链接目标）
// target: workingDir 内的绝对目标路径
struct SbxFioMount {
    std::string host;
    std::string target;
};

// ── 文件 IO: 在 workDir 内逐级创建目录，拒绝符号链接组件 ─────
// 防止工作目录中预置的 "data -> /etc" 之类链接把创建/挂载导向沙箱外。
inline bool sbxMakeDirTreeUnder(const std::string& baseReal, const std::string& rel,
                                std::string& out) {
    std::string cur = baseReal;
    size_t pos = 0;
    while (true) {
        size_t sep = rel.find('/', pos);
        bool last = (sep == std::string::npos);
        std::string comp = rel.substr(pos, last ? std::string::npos : sep - pos);
        cur += "/" + comp;
        struct stat st;
        if (lstat(cur.c_str(), &st) != 0) {
            if (mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) return false;
        } else if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
            return false;
        }
        if (last) break;
        pos = sep + 1;
    }
    out = cur;
    return true;
}

// ── 文件 IO: 为文件型映射准备父目录与占位目标文件 ─────────────
// bind mount 文件要求目标已存在；占位必须是普通文件（拒绝链接/目录）。
inline bool sbxPrepareFileUnder(const std::string& baseReal, const std::string& rel,
                                std::string& out) {
    size_t sep = rel.rfind('/');
    std::string parentRel = (sep == std::string::npos) ? std::string() : rel.substr(0, sep);
    std::string leaf = (sep == std::string::npos) ? rel : rel.substr(sep + 1);
    std::string dir = baseReal;
    if (!parentRel.empty() && !sbxMakeDirTreeUnder(baseReal, parentRel, dir)) return false;
    std::string target = dir + "/" + leaf;
    struct stat st;
    if (lstat(target.c_str(), &st) == 0) {
        if (S_ISLNK(st.st_mode)) {
            if (unlink(target.c_str()) != 0) return false;
        } else if (!S_ISREG(st.st_mode)) {
            return false;
        }
    }
    int fd = open(target.c_str(), O_WRONLY | O_CREAT, 0644);
    if (fd < 0) return false;
    close(fd);
    out = target;
    return true;
}

#if defined(__linux__)
// ── 统计目标进程组内的进程数（maxProcesses 轮询实现）──────────
inline size_t countPgidProcs(pid_t pgid) {
    DIR* d = opendir("/proc");
    if (!d) return 0;
    size_t n = 0;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
        char path[300];
        snprintf(path, sizeof(path), "/proc/%s/stat", e->d_name);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        char buf[512];
        ssize_t len = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (len <= 0) continue;
        buf[len] = '\0';
        // comm 字段可含空格/括号 → 以最后一个 ')' 之后的 state/ppid/pgrp 为准
        char* rp = strrchr(buf, ')');
        if (!rp) continue;
        char state;
        int ppid, pgrp;
        if (sscanf(rp + 1, " %c %d %d", &state, &ppid, &pgrp) == 3 && pgrp == (int)pgid)
            n++;
    }
    closedir(d);
    return n;
}

// 诊断日志前置声明（定义在后文）
inline void sbxDebugLog(const char* site, int err, int level);

// ── cgroup v2 限额（整棵进程树的聚合口径）────────────────────
// 说明:
//   - memory.max 设为 2×限制 (与 RLIMIT_AS 兜底一致): 不在 1× 处直接杀进程,
//     而是让峰值越界后被轮询/回收时读到 → 判 MLE; 2× 由 cgroup OOM 兜底。//   - memory.peak 为整树峰值 (kernel ≥ 5.19); 老内核则轮询 memory.current。
//   - pids.max 只作 fork 炸弹兜底 (留 64× 余量, 线程也会计入 pids);
//     精确的"进程数"仍由父进程轮询进程组计数判定, 避免误杀多线程运行时。
//   - 拿不到 cgroup (未挂载/未委派/内核不支持) 时 meta 标注 mem_scope=process。
#ifndef CGROUP2_SUPER_MAGIC
#define CGROUP2_SUPER_MAGIC 0x63677270
#endif

struct CgroupLimits {
    std::string dir;
    bool mem = false;
    bool pids = false;
};

inline bool cgroupV2Mounted() {
    struct statfs sf;
    if (statfs("/sys/fs/cgroup", &sf) != 0) return false;
    return (unsigned long)sf.f_type == (unsigned long)CGROUP2_SUPER_MAGIC;
}

// 当前进程所在的 cgroup 目录（/proc/self/cgroup 的 "0::<path>"）
inline std::string selfCgroupDir() {
    FILE* f = fopen("/proc/self/cgroup", "r");
    if (!f) return "";
    char line[512];
    std::string path;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "0::", 3) == 0) {
            size_t n = strlen(line);
            while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
            path = line + 3;
            break;
        }
    }
    fclose(f);
    if (path.empty()) return "";
    std::string root = "/sys/fs/cgroup";
    if (path == "/") return root;
    return root + (path[0] == '/' ? path : ("/" + path));
}

// 返回 0 成功, -1 失败（用于 cgroup 接口文件写入）
inline int writeCgroupFile(const std::string& path, const std::string& v) {
    int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = write(fd, v.data(), v.size());
    close(fd);
    return n == (ssize_t)v.size() ? 0 : -1;
}

inline size_t readCgroupKB(const std::string& path) {
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char buf[64];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';
    return (size_t)(strtoull(buf, nullptr, 10) / 1024);
}

inline CgroupLimits setupCgroup(size_t memBytes, unsigned int maxProcs) {
    CgroupLimits c;
    if (!cgroupV2Mounted()) return c;

    static unsigned long seq = 0;
    auto tryMake = [](const std::string& parent, const std::string& name, std::string& out) -> bool {
        // 已启用时重复写无副作用; 有进程的内部节点会 EBUSY → 本层不可用
        writeCgroupFile(parent + "/cgroup.subtree_control", "+memory +pids");
        std::string dir = parent + "/" + name;
        if (mkdir(dir.c_str(), 0755) != 0) return false;
        out = dir;
        return true;
    };

    const std::string root = "/sys/fs/cgroup";
    std::string name = "clijudge-" + std::to_string((long)getpid()) + "-" +
                       std::to_string(seq++);
    std::string dir;
    std::string self = selfCgroupDir();
    if ((self.empty() || !tryMake(self, name, dir)) && !tryMake(root, name, dir))
        return c;

    c.dir = dir;
    if (memBytes > 0 &&
        writeCgroupFile(dir + "/memory.max", std::to_string(memBytes)) == 0) {
        c.mem = true;
        writeCgroupFile(dir + "/memory.oom.group", "1"); // OOM 时杀整组
    }
    // 线程也计入 pids，故留足余量；精确进程数由轮询判定
    unsigned long long pidsCap = maxProcs > 0 ? (unsigned long long)maxProcs * 64ULL : 0;
    if (pidsCap > 0 &&
        writeCgroupFile(dir + "/pids.max", std::to_string(pidsCap)) == 0)
        c.pids = true;

    if (!c.mem && !c.pids) {
        rmdir(dir.c_str());
        c.dir.clear();
    }
    return c;
}

inline void cleanupCgroup(const CgroupLimits& c) {
    if (c.dir.empty()) return;
    writeCgroupFile(c.dir + "/cgroup.kill", "1"); // kernel ≥ 5.14
    if (rmdir(c.dir.c_str()) != 0)
        sbxDebugLog("cgroup-rmdir", errno, 0);
}

// 子进程 → 父进程的安装状态记录（fork 后 async-signal-safe 裸写）：
// magic 'C','J', level, mountBits, stage, 0
//   stage: 0=安装完成 3=stdio 4=挂载/只读根 5=chdir 6=seccomp
// mountBits: 1=workdir bind, 2=tmp bind, 4=proc, 8=sys umount, 16=ro root
inline void sbxWriteStatus(int fd, unsigned char level, unsigned char mounts,
                           unsigned char stage) {
    if (fd < 0) return;
    unsigned char b[6] = { 'C', 'J', level, mounts, stage, 0 };
    (void)!write(fd, b, sizeof(b));
}

#ifndef SECCOMP_RET_KILL_PROCESS
#define SECCOMP_RET_KILL_PROCESS 0x80000000U
#endif

// ── 构建 seccomp 过滤器（仅 x86_64/aarch64; 父进程内构建, 子进程内安装）────
// denyProcessCreate: untrusted 且 maxProcesses==1 → 拒绝创建进程
//   (fork/vfork/clone 无 CLONE_THREAD → EPERM; clone3 → ENOSYS 使 glibc
//    回退到 clone; 线程创建不受限 — 对齐 Windows ActiveProcessLimit=1;
//    aarch64 无 fork/vfork 系统调用, glibc fork/vfork 经 clone → 同样被拦)。
// 恒定规则: socket → EAFNOSUPPORT (无网络, 补 NEWNET 缺失时的兜底);
//   敌意系统调用 → SIGSYS; 探测型 (clone3/io_uring/bpf/...) → ENOSYS。
// 系统调用号一律取 __NR_* 宏 (aarch64 编号与 x86_64 完全不同); 该架构
// 不存在的调用 (fork/vfork/mknod/iopl/ioperm/modify_ldt/uselib) 用
// #ifdef 跳过, 保证两侧行为一致。
// 其它架构 (如 -m32 走 i386) 一律放行。
#if defined(__x86_64__) || defined(__aarch64__)
#define CLIJUDGE_SECCOMP_ARCH 1
#endif

#ifdef CLIJUDGE_SECCOMP_ARCH
inline std::vector<struct sock_filter> buildSeccompFilter(bool denyProcessCreate) {
    std::vector<struct sock_filter> f;
    auto stmt = [&](unsigned short code, unsigned int k) {
        f.push_back(sock_filter{code, 0, 0, k});
    };
    auto jmp = [&](unsigned short code, unsigned int k, unsigned char jt, unsigned char jf) {
        f.push_back(sock_filter{code, jt, jf, k});
    };
    // 架构检查: 非本架构 (如 arm64 上的 AArch32 兼容进程) → 直接放行
    stmt(BPF_LD | BPF_W | BPF_ABS, 4);
#ifdef __aarch64__
    jmp(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_AARCH64, 1, 0);
#else
    jmp(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0);
#endif
    stmt(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
    // 载入系统调用号 (A 此前是 arch, 后续 JEQ 需要 nr)
    stmt(BPF_LD | BPF_W | BPF_ABS, 0);
    // 单条规则: 匹配 → 执行动作, 不匹配 → 跳过下一条 RET
    auto rule = [&](unsigned int nr, unsigned int action) {
        jmp(BPF_JMP | BPF_JEQ | BPF_K, nr, 0, 1);
        stmt(BPF_RET | BPF_K, action);
    };
    rule(__NR_clone3, SECCOMP_RET_ERRNO | (unsigned int)ENOSYS);       // clone3
    rule(__NR_socket, SECCOMP_RET_ERRNO | (unsigned int)EAFNOSUPPORT); // socket
    if (denyProcessCreate) {
#ifdef __NR_fork
        rule(__NR_fork, SECCOMP_RET_ERRNO | (unsigned int)EPERM);      // fork
#endif
#ifdef __NR_vfork
        rule(__NR_vfork, SECCOMP_RET_ERRNO | (unsigned int)EPERM);     // vfork
#endif
        // clone: 读 args[0] flags, CLONE_THREAD 线程 → 放行, 否则 EPERM
        jmp(BPF_JMP | BPF_JEQ | BPF_K, __NR_clone, 0, 3);
        stmt(BPF_LD | BPF_W | BPF_ABS, 16);
        jmp(BPF_JMP | BPF_JSET | BPF_K, 0x00010000u, 1, 0);
        stmt(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (unsigned int)EPERM);
        stmt(BPF_LD | BPF_W | BPF_ABS, 0);  // A 之前是 flags → 重新载入 nr
    }
    // 恒定规则: 禁止脱离当前进程组/会话——父进程按进程组整组击杀,
    // 若允许 setsid/setpgid, 子进程可另起会话逃过 kill(-pid)。
    // (子进程自身在安装过滤器之前已完成 setpgid(0,0))
#ifdef __NR_setsid
    rule(__NR_setsid, SECCOMP_RET_ERRNO | (unsigned int)EPERM);    // setsid
#endif
    rule(__NR_setpgid, SECCOMP_RET_ERRNO | (unsigned int)EPERM);   // setpgid
    // 敌意系统调用 → SIGSYS (mount/namespace/ptrace/提权/时钟/模块/网络配置...)
    static const long killNrs[] = {
        __NR_mount, __NR_umount2, __NR_pivot_root, __NR_swapon, __NR_swapoff,
        __NR_setns, __NR_unshare, __NR_chroot, __NR_ptrace,
        __NR_process_vm_readv, __NR_process_vm_writev,
        __NR_kexec_load, __NR_kexec_file_load, __NR_init_module,
        __NR_finit_module, __NR_delete_module, __NR_reboot,
        __NR_settimeofday, __NR_clock_settime, __NR_clock_adjtime,
        __NR_adjtimex, __NR_sethostname, __NR_setdomainname,
        __NR_syslog, __NR_mknodat, __NR_acct, __NR_quotactl,
#ifdef __NR_mknod
        __NR_mknod,
#endif
#ifdef __NR_iopl
        __NR_iopl,
#endif
#ifdef __NR_ioperm
        __NR_ioperm,
#endif
#ifdef __NR_modify_ldt
        __NR_modify_ldt,
#endif
#ifdef __NR_uselib
        __NR_uselib,
#endif
#ifdef __NR_fsopen
        __NR_fsopen, __NR_fsconfig, __NR_fsmount, __NR_fspick, __NR_move_mount,
        __NR_open_tree, __NR_mount_setattr,
#endif
#ifdef __NR_keyctl
        __NR_keyctl, __NR_add_key, __NR_request_key,
#endif
#ifdef __NR_open_by_handle_at
        __NR_open_by_handle_at, __NR_name_to_handle_at,
#endif
    };
    for (long nr : killNrs) rule((unsigned int)nr, SECCOMP_RET_KILL_PROCESS);
    // 探测型系统调用 → ENOSYS (运行时优雅回退)
    static const long nosysNrs[] = {
        __NR_io_uring_setup, __NR_io_uring_enter, __NR_io_uring_register,
        __NR_bpf, __NR_perf_event_open, __NR_userfaultfd
    };
    for (long nr : nosysNrs) rule((unsigned int)nr, SECCOMP_RET_ERRNO | (unsigned int)ENOSYS);
    rule(__NR_pidfd_getfd, SECCOMP_RET_ERRNO | (unsigned int)EPERM);   // pidfd_getfd
    stmt(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
    return f;
}
#endif

// ── 写入 /proc 文件（子进程内 async-signal-safe, 不分配）────────
inline bool writeProcFile(const char* path, const char* s) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return false;
    ssize_t n = (ssize_t)strlen(s);
    bool ok = (write(fd, s, (size_t)n) == n);
    close(fd);
    return ok;
}

// ── 诊断埋点: 记录 /proc/self/attr/current（AppArmor 等 LSM 标签）────
inline void sbxDebugAttr(const char* tag, int level) {
    const char* path = getenv("CLIJUDGE_SANDBOX_DEBUG");
    if (!path || !path[0]) return;
    char aa[96];
    ssize_t m = 0;
    int fd = open("/proc/self/attr/current", O_RDONLY);
    if (fd >= 0) { m = read(fd, aa, sizeof(aa) - 1); close(fd); }
    if (m < 0) m = 0;
    aa[m] = 0;
    for (ssize_t k = 0; k < m; k++) if (aa[k] == '\n') aa[k] = ' ';
    char line[208];
    int n = snprintf(line, sizeof(line), "sbx-ATTR site=%s level=%d aa=%s\n", tag, level, aa);
    if (n > 0) sbxDebugAppend(line, (size_t)n);
}

// ── 沙箱能力预检 (每进程一次): 用与 level2 完全相同的 clone flags 起
//    探测子进程, 验证 uid_map 自写与 seccomp 安装。返回位掩码:
//    bit0=uid_map 可写, bit1=seccomp 可安装; 探测无法进行 → 3 (不降级)。
//    Ubuntu 24.04+ AppArmor (apparmor_restrict_unprivileged_userns=1) 等
//    加固环境会令 uid_map 写入 EPERM, 此时命名空间阶梯应直接从 level0
//    起步 (seccomp+rlimit 兜底), 避免子进程 fail-closed 126 全量拒跑。 ──
inline int probeSandboxCaps() {
    uid_t u = geteuid();
    gid_t g = getegid();
    pid_t pid = (pid_t)syscall(SYS_clone,
        (unsigned long)(CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID |
                        CLONE_NEWNET | CLONE_NEWIPC | CLONE_NEWUTS | SIGCHLD), 0);
    if (pid < 0) return 3; // 连 clone 都起不来 → 交给阶梯自然降级, seccomp 假定可用
    if (pid == 0) {
        int bits = 0;
        char um[64], gm[64];
        snprintf(um, sizeof(um), "0 %u 1\n", (unsigned)u);
        snprintf(gm, sizeof(gm), "0 %u 1\n", (unsigned)g);
        writeProcFile("/proc/self/setgroups", "deny");
        if (writeProcFile("/proc/self/uid_map", um) &&
            writeProcFile("/proc/self/gid_map", gm))
            bits |= 1;
#ifdef CLIJUDGE_SECCOMP_ARCH
        if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0) {
            std::vector<struct sock_filter> f = buildSeccompFilter(false);
            struct sock_fprog prog;
            prog.len = (unsigned short)f.size();
            prog.filter = f.data();
            if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) == 0)
                bits |= 2;
        }
#else
        bits |= 2;
#endif
        _exit(bits);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) return 3;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 3;
}

// ── fork/clone 子进程初始化上下文（父进程内构建, 子进程只读）──────
struct LinuxChildCtx {
    int level = 0;               // 2=完整命名空间 1=user+mnt 0=普通 fork
    std::string workDirReal;     // canonical 后的可写绑定路径
    std::string tmpDir;          // canonical 临时目录 (TMPDIR 或 /tmp)
    bool applySeccomp = false;
    bool requireRo = false;      // untrusted 必须只读根生效，否则子进程拒绝执行
    bool strictLevel = false;    // untrusted 必须 level>=2，否则子进程拒绝执行
    std::string cgroupProcs;     // cgroup v2 的 cgroup.procs 路径（空=未启用）
    std::vector<SbxFioMount> fioMounts; // 文件 IO: 额外只读绑定（父进程构建）
    std::vector<struct sock_filter> filter;
    char uidMap[64];
    char gidMap[64];
};

// ── 主运行函数（签名与 Windows 分支一致）────────────────────
// 隔离手段 (对齐 Windows 分支语义):
//   1. 命名空间阶梯: trusted=false 依次尝试 CLONE_NEWUSER|NEWNS|NEWPID|NEWNET|
//      NEWIPC|NEWUTS → 仅 USER|NS → 普通 fork; trusted=true 直接普通 fork。
//   2. 只读根 + 可写绑定: make-rprivate / → 绑定 workDir 与临时目录 → 全新 /proc、
//      卸载 /sys → remount,bind,ro /。untrusted 严格模式要求只读根必须生效，
//      任一关键步失败即 SANDBOX_ERROR 拒跑 (fail-closed)；各步结果汇总进
//      status 管道与 meta.sandbox（ro_root / level）。
//   3. 网络: NEWNET 空网卡 + seccomp 拒绝 socket 双重兜底。
//   4. 环境: 最小白名单 (buildMinEnv, 语义对齐 Windows) + extraEnv。
//   5. maxProcesses: untrusted 且上限为 1 时 seccomp 拒绝创建进程 (对齐
//      ActiveProcessLimit=1: 进程创建失败而线程不受限); 其余场景父进程轮询
//      进程组计数, 超限即整组 SIGKILL 且 meta 信号写 PROC_LIMIT → 上层判 RE
//      (与 TLE 区分; Windows 侧由 ActiveProcessLimit 拦在创建时, 无此分支)。
//   6. seccomp 黑名单: mount/ptrace/... → SIGSYS; clone3/io_uring/bpf → ENOSYS;
//      仅 x86_64/aarch64 启用, 其余架构放行 (兼容 -m32)。
// io/workingDir/extraEnv/outputLimitBytes/trusted: 语义与 Windows 分支一致。
inline SandboxResult sandbox_run(
    unsigned int timeLimitMs,
    size_t memLimitMB,
    unsigned int maxProcesses,
    const char* metaFile,
    const char* exePath,
    const std::vector<std::string>& args = {},
    bool fileIoMode = false,
    const SandboxStdio* io = nullptr,
    const std::string& workingDir = "",
    const std::vector<std::string>& extraEnv = {},
    size_t outputLimitBytes = 0,
    bool trusted = false,
    const std::vector<SandboxFileMount>& fileMounts = {}
) {
    SandboxResult result = { 0, 0, 0, "null", false };
    (void)fileIoMode;

    const size_t memLimitKB = memLimitMB * 1024;
    // RLIMIT_AS 留出富余，作为轮询间隙内疯狂分配的主机保护兜底；
    // 精确的 MLE 判定仍以 VmHWM 轮询（以及回收时 ru_maxrss 复核）为准。
    const rlim_t asBackstopBytes =
        memLimitMB > 0 ? (rlim_t)memLimitMB * 1024 * 1024 * 2 : (rlim_t)0;
    const rlim_t stackLimitBytes =
        memLimitMB > 0 ? (rlim_t)memLimitMB * 1024 * 1024 : (rlim_t)0;

    // ── fork 前在父进程内构建 argv/envp 并解析路径 ────────────
    // fork 后子进程只做 async-signal-safe 操作（open/write/dup2/mount/chdir/
    // prctl/execve 等系统调用），多线程评测下避免在子进程里调用分配器造成死锁。
    std::string resolved = resolveInPath(exePath);

    std::vector<std::string> storage;
    storage.reserve(1 + args.size());
    storage.push_back(exePath);
    storage.insert(storage.end(), args.begin(), args.end());
    std::vector<char*> argv;
    argv.reserve(storage.size() + 1);
    for (auto& s : storage) argv.push_back(&s[0]);
    argv.push_back(nullptr);

    std::vector<std::string> envStorage = buildMinEnv(extraEnv);
    std::vector<char*> envp;
    envp.reserve(envStorage.size() + 1);
    for (auto& s : envStorage) envp.push_back(&s[0]);
    envp.push_back(nullptr);

    // ── 克隆上下文与命名空间阶梯 ─────────────────────────────
    LinuxChildCtx ctx;
    snprintf(ctx.uidMap, sizeof(ctx.uidMap), "0 %u 1\n", (unsigned)geteuid());
    snprintf(ctx.gidMap, sizeof(ctx.gidMap), "0 %u 1\n", (unsigned)getegid());
    {
        std::error_code ec;
        if (!workingDir.empty()) {
            ctx.workDirReal = std::filesystem::weakly_canonical(workingDir, ec).string();
            if (ec) ctx.workDirReal = workingDir;
        }
        // 临时目录绑定: TMPDIR 优先 (Termux 等环境无 /tmp, TMPDIR=$PREFIX/tmp)
        const char* tmpEnv = getenv("TMPDIR");
        ctx.tmpDir = std::filesystem::weakly_canonical(
            std::string((tmpEnv && tmpEnv[0]) ? tmpEnv : "/tmp"), ec).string();
        if (ec) ctx.tmpDir.clear();
    }

    // ── 文件 IO: 在父进程内完成路径校验、建目录与占位文件 ─────
    // 子进程只做 mount(); 同时保证目标不逃出 workingDir（拒绝符号链接组件）。
    if (!fileMounts.empty()) {
        if (ctx.workDirReal.empty()) {
            sbxDebugLog("fio-noworkdir", 0, 0);
        } else {
            for (const auto& fm : fileMounts) {
                std::string rel;
                if (!sbxNormalizeRelPath(fm.sandboxPath, rel)) {
                    sbxDebugLog("fio-relpath", 0, 0);
                    continue;
                }
                if (fm.hostPath.empty()) {
                    sbxDebugLog("fio-host", ENOENT, 0);
                    continue;
                }
                std::error_code fec;
                if (!std::filesystem::exists(fm.hostPath, fec)) {
                    sbxDebugLog("fio-host", ENOENT, 0);
                    continue;
                }
                // 转绝对路径：子进程 mount() 时不受 cwd 影响
                std::string hostAbs = std::filesystem::absolute(fm.hostPath, fec).string();
                if (fec) hostAbs = fm.hostPath;
                const bool hostDir = std::filesystem::is_directory(fm.hostPath, fec);
                std::string target;
                const bool prepared = hostDir
                    ? sbxMakeDirTreeUnder(ctx.workDirReal, rel, target)
                    : sbxPrepareFileUnder(ctx.workDirReal, rel, target);
                if (!prepared) {
                    sbxDebugLog("fio-target", errno, 0);
                    continue;
                }
                ctx.fioMounts.push_back({ hostAbs, target });
            }
        }
    }
    // 进程数控制: untrusted 且上限 1 → seccomp 直接拒绝创建进程 (对齐 Windows
    // ActiveProcessLimit=1 的失败语义, 线程不受限); 其余场景父进程轮询进程组计数。
    // maxProcesses == 0 两侧一致：不限进程数。
    bool denyProcessCreate = !trusted && maxProcesses == 1;
    static const int kSbxCaps = probeSandboxCaps();
#ifdef CLIJUDGE_SECCOMP_ARCH
    ctx.applySeccomp = !trusted && (kSbxCaps & 2);
    if (ctx.applySeccomp) ctx.filter = buildSeccompFilter(denyProcessCreate);
#else
    denyProcessCreate = false; // 非 x86_64/aarch64 无过滤器规则 → 退回轮询计数
#endif
    // B3: seccomp 不可用 (探测失败/非受支持架构) 时必须退回轮询计数 —
    // 否则 denyProcessCreate 挂起而过滤器没装, 进程数完全不受限。
    if (!ctx.applySeccomp) denyProcessCreate = false;

    // ── 严格策略（untrusted）────────────────────────────────
    // level<2 或只读根未生效 → 拒绝运行（fail-closed）。受限环境可显式设置
    // CLIJUDGE_SANDBOX_ALLOW_DEGRADED=1 降级，meta.sandbox 仍标注实际口径。
    const char* degradedEnv = getenv("CLIJUDGE_SANDBOX_ALLOW_DEGRADED");
    const bool allowDegraded = degradedEnv && degradedEnv[0] == '1';
    ctx.strictLevel = !trusted && !allowDegraded;
    ctx.requireRo = !trusted && !allowDegraded;

    // 预检 uid_map 不可写 → 阶梯只能落到 level0；严格模式直接拒跑（不创建子进程）
    if (ctx.strictLevel && !(kSbxCaps & 1)) {
        sbxDebugLog("policy-level", 0, 0);
        writeMeta(metaFile, -1, 0, 0, "SANDBOX_ERROR",
                  ",\"sandbox\":{\"level\":0,\"ro_root\":false,"
                  "\"mem_scope\":\"process\",\"proc_scope\":\"process\"}");
        return result;
    }

    // cgroup v2：整棵进程树的内存/进程数聚合；拿不到时降级为主进程口径
    CgroupLimits cg = trusted ? CgroupLimits()
                              : setupCgroup((size_t)memLimitMB * 1024 * 1024 * 2, maxProcesses);
    ctx.cgroupProcs = cg.dir.empty() ? "" : (cg.dir + "/cgroup.procs");

    // 子进程 → 父进程安装状态管道（写端 CLOEXEC：exec 成功后自动关闭）
    int statusFd[2] = { -1, -1 };
    if (pipe2(statusFd, O_CLOEXEC) != 0)
        statusFd[0] = statusFd[1] = -1;

    auto metaExtra = [&](bool ro) {
        std::string e = ",\"sandbox\":{\"level\":" + std::to_string(ctx.level) +
                        ",\"ro_root\":" + (ro ? "true" : "false") +
                        ",\"mem_scope\":\"" + (cg.mem ? "cgroup" : "process") + "\"" +
                        ",\"proc_scope\":\"" + (cg.pids ? "cgroup" : "process") + "\"}";
        return e;
    };

    static const int kLevelFlags[3] = {
        CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWNET |
        CLONE_NEWIPC | CLONE_NEWUTS,
        CLONE_NEWUSER | CLONE_NEWNS,
        0
    };
    const int attempts = trusted ? 1 : 3;
    pid_t pid = -1;
    int attemptErrno[3] = {-1, -1, -1};
    // 预检 uid_map 不可写 → 跳过全部命名空间层, 直接 level0 (seccomp+rlimit)
    const int startA = (trusted || (kSbxCaps & 1)) ? 0 : 2;
    for (int a = startA; a < attempts; a++) {
        ctx.level = trusted ? 0 : 2 - a;
        int flags = trusted ? 0 : kLevelFlags[a];
        pid = (flags == 0) ? fork()
                           : (pid_t)syscall(SYS_clone, (unsigned long)(flags | SIGCHLD), 0);
        if (pid >= 0) break;
        attemptErrno[a] = errno;
    }
    if (pid < 0) {
        sbxDebugLog("clone-all", errno, ctx.level);
        if (statusFd[0] >= 0) close(statusFd[0]);
        if (statusFd[1] >= 0) close(statusFd[1]);
        cleanupCgroup(cg);
        std::string ex = metaExtra(false);
        writeMeta(metaFile, -1, 0, 0, "SYSTEM_ERROR", ex.c_str());
        return result;
    }
    if (pid > 0) {
        char info[224];
        int n = snprintf(info, sizeof(info),
                         "sbx-INFO level=%d trusted=%d caps=%d a0=%d a1=%d a2=%d euid=%u pid=%d\n",
                         ctx.level, trusted ? 1 : 0, kSbxCaps,
                         attemptErrno[0], attemptErrno[1], attemptErrno[2],
                         (unsigned)geteuid(), (int)pid);
        if (n > 0) sbxDebugAppend(info, (size_t)n);
    }

    if (pid == 0) {
        // 状态管道：子进程只写不读
        if (statusFd[0] >= 0) close(statusFd[0]);
        const unsigned char sbxLevel = (unsigned char)(ctx.level < 0 ? 0 : ctx.level);

        // 严格模式：untrusted 必须落位完整命名空间 (level 2)，否则拒跑。
        // 不能在父进程判定——level 只有阶梯实际克隆尝试后才确定。
        if (ctx.strictLevel && ctx.level < 2) {
            sbxDebugLog("policy-level", 0, ctx.level);
            sbxWriteStatus(statusFd[1], sbxLevel, 0, 2);
            _exit(126);
        }

        // 用户命名空间映射 (level>=1): 子进程自写; 失败即中止
        if (ctx.level >= 1) {
            if (!writeProcFile("/proc/self/setgroups", "deny"))
                sbxDebugLog("setgroups", errno, ctx.level);
            if (!writeProcFile("/proc/self/uid_map", ctx.uidMap)) {
                sbxDebugLog("uid_map", errno, ctx.level);
                sbxDebugAttr("uid_map", ctx.level);
                sbxWriteStatus(statusFd[1], sbxLevel, 0, 2);
                _exit(126);
            }
            if (!writeProcFile("/proc/self/gid_map", ctx.gidMap)) {
                sbxDebugLog("gid_map", errno, ctx.level);
                sbxDebugAttr("gid_map", ctx.level);
                sbxWriteStatus(statusFd[1], sbxLevel, 0, 2);
                _exit(126);
            }
        }

        // 独立进程组：超时/OOM 时父进程 kill(-pid) 可整组击杀
        setpgid(0, 0);

        // cgroup 自挂：必须在 /sys 卸载与根只读之前完成（此后 /sys/fs/cgroup
        // 在子进程命名空间内不可达）。父进程随后再兜底一次。
        if (!ctx.cgroupProcs.empty()) {
            char pidBuf[32];
            int pn = snprintf(pidBuf, sizeof(pidBuf), "%d\n", (int)getpid());
            if (pn > 0 && !writeProcFile(ctx.cgroupProcs.c_str(), pidBuf))
                sbxDebugLog("cgroup-self", errno, ctx.level);
        }

        struct rlimit rl;
        if (timeLimitMs > 0) {
            // CPU 时间兜底（软限），超出触发 SIGXCPU；墙钟轮询通常先命中
            rl.rlim_cur = rl.rlim_max = (timeLimitMs + 999) / 1000 + 1;
            setrlimit(RLIMIT_CPU, &rl);
        }
        if (asBackstopBytes > 0) {
            rl.rlim_cur = rl.rlim_max = asBackstopBytes;
            setrlimit(RLIMIT_AS, &rl);
        }
        if (stackLimitBytes > 0) {
            // 栈大小跟随内存限制（与 LemonLime watcher 行为一致）
            rl.rlim_cur = rl.rlim_max = stackLimitBytes;
            setrlimit(RLIMIT_STACK, &rl);
        }
        if (outputLimitBytes > 0) {
            // 写文件大小上限，超出触发 SIGXFSZ → 上层判定 OUTPUT_LIMIT
            rl.rlim_cur = rl.rlim_max = (rlim_t)outputLimitBytes;
            setrlimit(RLIMIT_FSIZE, &rl);
        }
        rl.rlim_cur = rl.rlim_max = 0;
        setrlimit(RLIMIT_CORE, &rl);

        // 标准句柄（文件在子进程内打开 —— 线程安全）
        if (io && !io->inherit) {
            int inFd = io->fdStdin;
            int outFd = io->fdStdout;
            int errFd = io->fdStderr;
            if (inFd < 0 && !io->stdinPath.empty()) {
                inFd = open(io->stdinPath.c_str(), O_RDONLY);
                if (inFd < 0) {
                    sbxDebugLog("io-stdin", errno, ctx.level);
                    sbxWriteStatus(statusFd[1], sbxLevel, 0, 3);
                    _exit(126);
                }
            }
            if (outFd < 0 && !io->stdoutPath.empty()) {
                outFd = open(io->stdoutPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (outFd < 0) {
                    sbxDebugLog("io-stdout", errno, ctx.level);
                    sbxWriteStatus(statusFd[1], sbxLevel, 0, 3);
                    _exit(126);
                }
            }
            if (errFd < 0 && !io->stderrPath.empty()) {
                errFd = open(io->stderrPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (errFd < 0) {
                    sbxDebugLog("io-stderr", errno, ctx.level);
                    sbxWriteStatus(statusFd[1], sbxLevel, 0, 3);
                    _exit(126);
                }
            }
            if (inFd >= 0 && inFd != STDIN_FILENO) { dup2(inFd, STDIN_FILENO); if (inFd > STDERR_FILENO) close(inFd); }
            if (outFd >= 0 && outFd != STDOUT_FILENO) { dup2(outFd, STDOUT_FILENO); if (outFd > STDERR_FILENO) close(outFd); }
            if (errFd >= 0 && errFd != STDERR_FILENO) { dup2(errFd, STDERR_FILENO); if (errFd > STDERR_FILENO) close(errFd); }
        }

        // 命名空间挂载: 私有化 → 绑定可写目录 → 全新 /proc → 卸载 /sys → 只读根
        // 每一步都检查返回值并累计 mountBits（供父进程写 meta、判定只读根是否生效）
        unsigned char mountBits = 0;
        if (ctx.level >= 1) {
            if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0) {
                if (!ctx.workDirReal.empty()) {
                    if (mount(ctx.workDirReal.c_str(), ctx.workDirReal.c_str(),
                              NULL, MS_BIND, NULL) == 0)
                        mountBits |= 1;
                    else
                        sbxDebugLog("bind-workdir", errno, ctx.level);
                }
                if (!ctx.tmpDir.empty()) {
                    if (mount(ctx.tmpDir.c_str(), ctx.tmpDir.c_str(),
                              NULL, MS_BIND, NULL) == 0)
                        mountBits |= 2;
                    else
                        sbxDebugLog("bind-tmp", errno, ctx.level);
                }
                // 文件 IO: 额外文件/目录只读绑定（目标已由父进程准备在 workDir 内）
                for (size_t fi = 0; fi < ctx.fioMounts.size(); fi++) {
                    const char* src = ctx.fioMounts[fi].host.c_str();
                    const char* tgt = ctx.fioMounts[fi].target.c_str();
                    if (mount(src, tgt, NULL, MS_BIND, NULL) != 0) {
                        sbxDebugLog("fio-bind", errno, ctx.level);
                        continue;
                    }
                    if (mount(NULL, tgt, NULL,
                              MS_BIND | MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV,
                              NULL) != 0)
                        sbxDebugLog("fio-ro", errno, ctx.level);
                }
                umount2("/proc", MNT_DETACH);
                if (mount("proc", "/proc", "proc", MS_NOSUID | MS_NOEXEC | MS_NODEV, NULL) == 0)
                    mountBits |= 4;
                else
                    sbxDebugLog("mount-proc", errno, ctx.level);
                if (umount2("/sys", MNT_DETACH) == 0)
                    mountBits |= 8;
                else
                    sbxDebugLog("umount-sys", errno, ctx.level);
                if (mount(NULL, "/", NULL,
                          MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID | MS_NODEV, NULL) == 0)
                    mountBits |= 16;
                else
                    sbxDebugLog("ro-root", errno, ctx.level);
            } else {
                sbxDebugLog("make-rprivate", errno, ctx.level);
            }
        }
        // level 0（可信/降级）没有挂载命名空间，无法提供额外只读绑定
        if (ctx.level < 1 && !ctx.fioMounts.empty())
            sbxDebugLog("fio-nomnt", 0, ctx.level);

        // 严格模式：只读根必须真正生效（level>=1 才有挂载操作；level 0 已在上面拒跑）
        if (ctx.requireRo && !(mountBits & 16)) {
            sbxDebugLog("policy-ro", 0, ctx.level);
            sbxWriteStatus(statusFd[1], sbxLevel, mountBits, 4);
            _exit(126);
        }

        if (!workingDir.empty()) {
            if (chdir(workingDir.c_str()) != 0) {
                sbxDebugLog("chdir", errno, ctx.level);
                sbxWriteStatus(statusFd[1], sbxLevel, mountBits, 5);
                _exit(126);
            }
        }

        // 能力清理: user namespace 内的 root 在 exec 前全部放弃
        if (ctx.level >= 1) {
            for (int cap = 0; cap < 64; cap++)
                prctl(PR_CAPBSET_DROP, (unsigned long)cap, 0, 0, 0);
            struct __user_cap_header_struct capHdr;
            struct __user_cap_data_struct capData[2];
            memset(&capHdr, 0, sizeof(capHdr));
            memset(capData, 0, sizeof(capData));
            capHdr.version = _LINUX_CAPABILITY_VERSION_3;
            capHdr.pid = 0;
            syscall(SYS_capset, &capHdr, capData);
        }

        // 关闭继承自父进程的全部多余 fd。多线程并行评测/双进程管道评测下,
        // 父进程同时持有其它评测的管道端; 不关闭会导致对端永远读不到 EOF。
        // 此时 0/1/2 已是需要的句柄, 其余 (≥3) 一律关闭后再 exec。
        // statusFd[1] 例外：seccomp 安装成功后才写最终状态并显式关闭。
        {
            long openMax = sysconf(_SC_OPEN_MAX);
            if (openMax < 0 || openMax > 4096) openMax = 1024;
            for (int fd = 3; fd < (int)openMax; fd++) {
                if (fd == statusFd[1]) continue;
                close(fd);
            }
        }

        prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);

        if (ctx.applySeccomp) {
            struct sock_fprog prog;
            prog.len = (unsigned short)ctx.filter.size();
            prog.filter = ctx.filter.data();
            if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0) {
                sbxDebugLog("seccomp", errno, ctx.level);
                sbxWriteStatus(statusFd[1], sbxLevel, mountBits, 6);
                _exit(126); // 过滤器安装失败 → 拒绝执行 (fail-closed)
            }
        }

        // 安装全部完成：上报实际 level/挂载口径，然后关闭写端（CLOEXEC 双保险）
        sbxWriteStatus(statusFd[1], sbxLevel, mountBits, 0);
        if (statusFd[1] >= 0) close(statusFd[1]);

        execve(resolved.c_str(), argv.data(), envp.data());
        _exit(127); // exec 失败
    }

    // 父进程兜底设置进程组（防子进程先于 setpgid 退出的竞态无害）
    setpgid(pid, pid);

    // 父进程不写状态管道；关闭写端以便读到 EOF（子进程写完/exec 成功后关闭）
    if (statusFd[1] >= 0) close(statusFd[1]);
    statusFd[1] = -1;

    // cgroup 兜底：子进程若在自挂前失败，父进程再挂一次（写入的目标始终是子进程 pid）
    if (!ctx.cgroupProcs.empty()) {
        char pidBuf[32];
        int pn = snprintf(pidBuf, sizeof(pidBuf), "%d\n", (int)pid);
        if (pn > 0 && !writeProcFile(ctx.cgroupProcs.c_str(), pidBuf))
            sbxDebugLog("cgroup-parent", errno, ctx.level);
    }

    auto start = std::chrono::steady_clock::now();
    int status = 0;
    struct rusage ru;
    memset(&ru, 0, sizeof(ru));

    bool exited = false, timedOut = false, oom = false, procLimited = false;
    size_t peakKB = 0;
    // seccomp 已拒绝创建进程时无需轮询计数; 其余 (trusted / 上限>1) 靠轮询兜底
    const bool pollProcCount = (maxProcesses > 0) && !denyProcessCreate;

    while (true) {
        pid_t w = wait4(pid, &status, WNOHANG, &ru);
        if (w == pid) { exited = true; break; }

        auto now = std::chrono::steady_clock::now();
        unsigned int elapsed =
            (unsigned int)std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();

        if (timeLimitMs > 0 && elapsed >= timeLimitMs) {
            timedOut = true;
            break;
        }

        // 内存采样：有 cgroup 时取整棵进程树的 memory.current，否则退回主进程 VmHWM
        size_t curKB = cg.mem ? readCgroupKB(cg.dir + "/memory.current")
                              : readVmHwmKB(pid);
        if (curKB > peakKB) peakKB = curKB;
        if (memLimitKB > 0 && curKB > memLimitKB) {
            oom = true;
            break;
        }

        if (pollProcCount && countPgidProcs(pid) > (size_t)maxProcesses) {
            procLimited = true;
            break;
        }

        usleep(10 * 1000); // 10ms
    }

    // 超时/OOM/进程数超限: 击杀整个进程组并收割
    if (timedOut || oom || procLimited) {
        kill(-pid, SIGKILL);
        wait4(pid, &status, 0, &ru);
    } else if (exited) {
        // 正常退出: 清理残余的组内进程 (对齐 Windows KILL_ON_JOB_CLOSE)
        kill(-pid, SIGKILL);
    }

    // 回收时的 rusage 复核（覆盖轮询间隙超限后进程自行退出的场景）
    if ((size_t)ru.ru_maxrss > peakKB) peakKB = (size_t)ru.ru_maxrss;
    // cgroup 整树峰值（memory.peak, kernel ≥ 5.19；读不到则保持轮询/rusage 结果）
    if (cg.mem) {
        size_t treePeak = readCgroupKB(cg.dir + "/memory.peak");
        if (treePeak > peakKB) peakKB = treePeak;
    }

    // 子进程安装状态：stage=0 隔离链完整安装；>0 中途失败；-1 未收到记录
    // （进程在写状态前被击杀）。mountBits 用于 meta.sandbox.ro_root 的真实口径。
    int sbxStage = -1;
    unsigned char sbxMounts = 0;
    if (statusFd[0] >= 0) {
        unsigned char b[6] = { 0, 0, 0, 0, 0, 0 };
        ssize_t n = read(statusFd[0], b, sizeof(b));
        close(statusFd[0]);
        if (n == (ssize_t)sizeof(b) && b[0] == 'C' && b[1] == 'J') {
            ctx.level = (int)b[2];
            sbxMounts = b[3];
            sbxStage = (int)b[4];
        }
    }

    // SIGXCPU（CPU 软限触发）视为超时
    if (!timedOut && !oom && WIFSIGNALED(status) && WTERMSIG(status) == SIGXCPU)
        timedOut = true;

    // SIGXFSZ（RLIMIT_FSIZE 写文件超限触发）→ 输出超限
    bool outLimited = false;
    if (!timedOut && !oom && WIFSIGNALED(status) && WTERMSIG(status) == SIGXFSZ)
        outLimited = true;

    // 轮询间隙内超过内存限制但进程已自行退出 → 补判 MLE
    if (!oom && memLimitKB > 0 && peakKB > memLimitKB)
        oom = true;

    // stdout 文件超限补判（轮询间隙内写完退出）
    if (!oom && !timedOut && !outLimited && outputLimitBytes > 0 && io && !io->stdoutPath.empty()) {
        std::error_code ec;
        auto sz = std::filesystem::file_size(io->stdoutPath, ec);
        if (!ec && (size_t)sz > outputLimitBytes) outLimited = true;
    }

    int exitCode = 0;
    if (exited) {
        if (WIFEXITED(status)) exitCode = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) exitCode = 128 + WTERMSIG(status);
    }

    unsigned int timeUsed = (unsigned int)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();

    // 沙箱安装失败：状态管道报告 stage>0，或保留退出码 126/127（两侧统一约定）
    const bool sandboxError =
        (sbxStage > 0) ||
        (exited && WIFEXITED(status) && (exitCode == 126 || exitCode == 127));
    // seccomp 击杀（SIGSYS）单独标识，便于上层区分“程序违规”与普通 RE
    const bool seccompKilled =
        (exited && WIFSIGNALED(status) && WTERMSIG(status) == SIGSYS);

    const char* signal = "null";
    if (sandboxError) signal = "SANDBOX_ERROR";
    else if (oom) signal = "MEMORY_LIMIT";
    else if (timedOut) signal = "SIGKILL";
    else if (seccompKilled) signal = "SECCOMP";
    else if (procLimited) signal = "PROC_LIMIT";
    else if (outLimited) signal = "OUTPUT_LIMIT";

    // 清理 cgroup 目录（必须在读取 memory.peak 之后）
    cleanupCgroup(cg);

    writeMeta(metaFile, exitCode, timeUsed, peakKB, signal,
              metaExtra((sbxMounts & 16) != 0).c_str());

    result.exitCode = exitCode;
    result.timeUsedMs = timeUsed;
    result.memoryUsedKB = peakKB;
    result.signal = signal;
    result.success = !sandboxError;
    return result;
}

#elif defined(__APPLE__)
// ──────────────────────────── macOS 分支 ────────────────────────────
// 隔离方案: Seatbelt（sandbox_init + SBPL）做「能力」限制，
//           setrlimit + 父进程轮询做「资源」限制。
//
// 与 Linux 分支的对应关系（对外语义保持一致）:
//   只读根 + 挂载命名空间  → SBPL (deny default) + 白名单 (subpath ...)
//   seccomp 拒绝 socket    → SBPL (deny network*)
//   seccomp 拒绝 fork      → maxProcesses==1 时不放行 process-fork
//   cgroup / VmHWM 内存    → proc_pid_rusage(ri_phys_footprint) 轮询
//   进程组计数             → proc_listpids(PROC_PGID_ONLY)
//   RLIMIT_CPU/FSIZE/CORE  → 完全相同（另加 RLIMIT_DATA/STACK 兜底）
//
// 不设置 RLIMIT_AS: dyld 共享缓存占用的虚拟地址空间远超常见内存限制，
// 设了会让正常程序连动态库都加载不了；内存判定以 phys_footprint 轮询为准。

// 屏蔽 sandbox_init 的 deprecated 告警（10.8 起标注 deprecated，但仍可用）
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#endif

// ── 进程内存采样: phys_footprint（字节 → kB）─────────
// 口径与 Windows PeakProcessMemoryUsed / Linux VmHWM 可比。
// 同时取 proc_pidinfo(PROC_PIDTASKINFO).pti_resident_size 作冗余：不同 macOS
// 版本上 proc_pid_rusage 的可用性/口径并不一致（实测某些 runner 上
// ri_phys_footprint 恒为极小值），两者取大值可避免漏判 MLE。
#ifndef PROC_PIDTASKINFO
#define PROC_PIDTASKINFO 4 // libproc.h 中恒为 4，老 SDK 缺失时兜底
#endif
inline size_t readPhysFootprintKB(pid_t pid) {
    size_t kb = 0;
    struct rusage_info_v2 ri;
    memset(&ri, 0, sizeof(ri));
    if (proc_pid_rusage((int)pid, RUSAGE_INFO_V2, (rusage_info_t*)&ri) == 0) {
        size_t fp = (size_t)(ri.ri_phys_footprint / 1024);
        if (fp > kb) kb = fp;
    }
    struct proc_taskinfo ti;
    memset(&ti, 0, sizeof(ti));
    if (proc_pidinfo((int)pid, PROC_PIDTASKINFO, 0, &ti, (int)sizeof(ti)) == (int)sizeof(ti)) {
        size_t rss = (size_t)(ti.pti_resident_size / 1024);
        if (rss > kb) kb = rss;
    }
    return kb;
}

// ── 统计目标进程组内的进程数（proc_listpids PROC_PGRP_ONLY）────
// 与 Linux 的 /proc 扫描同义: 线程不计入，只数进程。
#ifndef PROC_PGRP_ONLY
#define PROC_PGRP_ONLY 2 // 老 SDK 缺失时的固定值（libproc.h 中恒为 2）
#endif
inline size_t countPgidProcs(pid_t pgid) {
    pid_t buf[1024];
    int n = proc_listpids(PROC_PGRP_ONLY, (uint32_t)pgid, buf, (int)sizeof(buf));
    if (n <= 0) return 0;
    return (size_t)n / sizeof(pid_t);
}

// ── 诊断: 记录一段文本（profile 生成/安装错误等，无 errno 语义）──
inline void sbxDebugNote(const char* tag, const char* msg) {
    const char* path = getenv("CLIJUDGE_SANDBOX_DEBUG");
    if (!path || !path[0] || !msg) return;
    char buf[512];
    int n = snprintf(buf, sizeof(buf), "sbx-NOTE tag=%s msg=%s\n", tag, msg);
    if (n > 0) sbxDebugAppend(buf, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1));
}

// ── SBPL 字符串字面量转义 ────────────────────────────────
inline std::string sbplQuote(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    out += '"';
    return out;
}

// ── 生成 Seatbelt profile (SBPL) ──────────────────────────
// 设计取舍（与 Linux 分支的「只读根 + 可写 bind」一一对应）:
//   读：全系统可读      ←→  Linux remount 只读根（系统文件本来就人人可读）
//   写：仅 workingDir / TMPDIR / 系统临时目录  ←→  bind 可写目录
//   网络：deny network*  ←→  空网卡 + seccomp 拒 socket
//   进程：allowFork=false 时不放行 process-fork  ←→  seccomp 拒 fork
//
// 为什么不用 (deny default) + 逐路径读白名单：任意语言的运行时在启动阶段都会
// 用到 mach-lookup / ipc-posix-shm 等不被路径描述的能力，白名单式 profile 会让
// 进程在 exec 之后**静默 SIGABRT**（stdout/stderr 全空，无法诊断），判题场景
// 不可接受。判题真正关心的是「不能改系统、不能联网、不能乱起进程」，
// 这三条由 deny network* + 写白名单 + fork 限制覆盖。
//
// exePath:  允许 exec 的那个可执行文件（literal，禁止跳到别的程序）
inline std::string buildSeatbeltProfile(const std::string& exePath,
                                        const std::string& workDir,
                                        const std::string& tmpDir,
                                        bool allowFork) {
    std::string p;
    p.reserve(1024);
    p += "(version 1)\n";
    p += "(deny default)\n";              // 未显式放行的一律拒绝
    p += "(deny network*)\n";             // 对应 Linux 空网卡 + seccomp 拒 socket
    p += "(allow file-read*)\n";          // 读全放行（对齐只读根）
    p += "(allow sysctl-read)\n";         // uname / hw.ncpu 等只读探测
    p += "(allow mach-lookup)\n";         // 运行时/框架初始化（网络仍被 deny network* 拦住）
    p += "(allow ipc-posix-shm*)\n";      // 运行时/多进程运行时的命名共享内存
    p += "(allow process-info* (target self))\n";
    p += "(allow signal (target self))\n";
    // 可写区域: 工作目录 + 临时目录（含 /private/var/folders 下的每用户 TMPDIR）
    p += "(allow file-write*\n";
    if (!workDir.empty()) p += "  (subpath " + sbplQuote(workDir) + ")\n";
    if (!tmpDir.empty()) p += "  (subpath " + sbplQuote(tmpDir) + ")\n";
    p += "  (subpath \"/private/tmp\")\n";
    p += "  (subpath \"/private/var/tmp\")\n";
    p += "  (subpath \"/private/var/folders\")\n";
    p += ")\n";
    // 设备写入（stdout/stderr 重定向到 /dev/null 等常见用法）
    p += "(allow file-write-data (literal \"/dev/null\") (literal \"/dev/zero\")"
         " (literal \"/dev/stdout\") (literal \"/dev/stderr\"))\n";
    // 自身可执行文件: profile 在 exec 之前生效，不放行则 execve 直接被拒
    p += "(allow process-exec (literal " + sbplQuote(exePath) + "))\n";
    if (allowFork) {
        p += "(allow process-fork)\n";
        // 解释器/编译器等需要 exec 子程序；进程数仍由父进程轮询约束
        p += "(allow process-exec)\n";
    }
    return p;
}

// ── Seatbelt 可用性预检（每进程一次）────────────────────────
// 用最小 profile 起一个探测子进程: 成功 → 可用。
// 宿主已被上游沙箱包裹 / 平台裁剪过 seatbelt 时会失败，此时 untrusted 严格
// 模式直接拒跑（fail-closed），受限环境可用 CLIJUDGE_SANDBOX_ALLOW_DEGRADED=1
// 显式降级为「仅 rlimit + 轮询」。
inline bool probeSeatbelt() {
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        char* err = nullptr;
        int rc = sandbox_init("(version 1)\n(deny default)\n(allow file-read-metadata)\n",
                              0, &err);
        if (err) sandbox_free_error(err);
        _exit(rc == 0 ? 0 : 1);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) return false;
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

// ── 文件 IO: 用符号链接把主机文件/目录映射到 workDir 内 ─────────
// macOS 没有挂载命名空间，无法 bind mount；这里让目标路径成为指向主机原件的
// 符号链接，程序按相对路径（如 "data/1.in"）打开即可。写保护由 SBPL 保证:
// profile 只对该主机路径放行 file-read*，file-write* 一律拒绝 —— 主机原件
// 永远不会被程序修改（链接本身位于可写的 workDir 内）。
inline bool sbxLinkMountUnder(const std::string& baseReal, const std::string& rel,
                              const std::string& hostAbs) {
    size_t sep = rel.rfind('/');
    std::string parentRel = (sep == std::string::npos) ? std::string() : rel.substr(0, sep);
    std::string leaf = (sep == std::string::npos) ? rel : rel.substr(sep + 1);
    std::string dir = baseReal;
    if (!parentRel.empty() && !sbxMakeDirTreeUnder(baseReal, parentRel, dir)) return false;
    std::string target = dir + "/" + leaf;
    struct stat st;
    if (lstat(target.c_str(), &st) == 0) {
        // 上一次运行留下的链接/占位文件: 只删这两类，目录不删（防误删）
        if (!S_ISLNK(st.st_mode) && !S_ISREG(st.st_mode)) return false;
        if (unlink(target.c_str()) != 0) return false;
    }
    return symlink(hostAbs.c_str(), target.c_str()) == 0;
}

// ── 主运行函数（签名与 Windows / Linux 分支一致）────────────────
// io/workingDir/extraEnv/outputLimitBytes/trusted/fileMounts 语义与其它平台一致。
inline SandboxResult sandbox_run(
    unsigned int timeLimitMs,
    size_t memLimitMB,
    unsigned int maxProcesses,
    const char* metaFile,
    const char* exePath,
    const std::vector<std::string>& args = {},
    bool fileIoMode = false,
    const SandboxStdio* io = nullptr,
    const std::string& workingDir = "",
    const std::vector<std::string>& extraEnv = {},
    size_t outputLimitBytes = 0,
    bool trusted = false,
    const std::vector<SandboxFileMount>& fileMounts = {}
) {
    SandboxResult result = { 0, 0, 0, "null", false };
    (void)fileIoMode;

    const size_t memLimitKB = memLimitMB * 1024;
    // 只设栈/CPU/文件大小等兜底，不设 RLIMIT_DATA：
    // macOS 上 RLIMIT_DATA 的基线占用几乎吃掉整个额度（实测 64MB 限额下程序
    // 首次 malloc 即失败），既不符合"超限判 MLE"的语义，也会误伤正常程序。
    // 内存判定完全交给 phys_footprint 轮询（见下方 5ms 采样）。
    const rlim_t stackLimitBytes =
        memLimitMB > 0 ? (rlim_t)memLimitMB * 1024 * 1024 : (rlim_t)0;

    // ── fork 前在父进程内构建 argv/envp/profile ────────────
    // fork 后子进程只做 open/dup2/chdir/setrlimit/sandbox_init/execve 等
    // 系统调用，不在子进程里触碰分配器（多线程评测下会死锁）。
    std::string resolved = resolveInPath(exePath);
    {
        // Seatbelt 按「真实路径」匹配策略，且子进程会 chdir，故先转绝对路径并消解
        // 符号链接：macOS 上 /var、/tmp 都指向 /private/...，只做 absolute() 会让
        // process-exec (literal /var/...) 与实际的 /private/var/... 对不上而被拒。
        std::error_code ec;
        std::string canon = std::filesystem::weakly_canonical(resolved, ec).string();
        if (ec || canon.empty()) {
            ec.clear();
            canon = std::filesystem::absolute(resolved, ec).string();
        }
        if (!ec && !canon.empty() && canon[0] == '/') resolved = canon;
    }

    std::vector<std::string> storage;
    storage.reserve(1 + args.size());
    storage.push_back(resolved);
    storage.insert(storage.end(), args.begin(), args.end());
    std::vector<char*> argv;
    argv.reserve(storage.size() + 1);
    for (auto& s : storage) argv.push_back(&s[0]);
    argv.push_back(nullptr);

    std::vector<std::string> envStorage = buildMinEnv(extraEnv);
    std::vector<char*> envp;
    envp.reserve(envStorage.size() + 1);
    for (auto& s : envStorage) envp.push_back(&s[0]);
    envp.push_back(nullptr);

    // ── 工作目录 / 临时目录规范化 ─────────────────────────
    std::string workDirReal, tmpDirReal;
    {
        std::error_code ec;
        if (!workingDir.empty()) {
            workDirReal = std::filesystem::weakly_canonical(workingDir, ec).string();
            if (ec) workDirReal = workingDir;
        }
        const char* tmpEnv = getenv("TMPDIR");
        tmpDirReal = std::filesystem::weakly_canonical(
            std::string((tmpEnv && tmpEnv[0]) ? tmpEnv : "/tmp"), ec).string();
        if (ec) tmpDirReal.clear();
    }

    // ── 文件 IO: 父进程内完成路径校验与链接建立 ─────────────
    if (!fileMounts.empty()) {
        if (workDirReal.empty()) {
            sbxDebugLog("fio-noworkdir", 0, 0);
        } else {
            for (const auto& fm : fileMounts) {
                std::string rel;
                if (!sbxNormalizeRelPath(fm.sandboxPath, rel)) {
                    sbxDebugLog("fio-relpath", 0, 0);
                    continue;
                }
                if (fm.hostPath.empty()) {
                    sbxDebugLog("fio-host", ENOENT, 0);
                    continue;
                }
                std::error_code fec;
                if (!std::filesystem::exists(fm.hostPath, fec)) {
                    sbxDebugLog("fio-host", ENOENT, 0);
                    continue;
                }
                std::string hostAbs = std::filesystem::weakly_canonical(fm.hostPath, fec).string();
                if (fec) {
                    fec.clear();
                    hostAbs = std::filesystem::absolute(fm.hostPath, fec).string();
                }
                if (!sbxLinkMountUnder(workDirReal, rel, hostAbs)) {
                    sbxDebugLog("fio-link", errno, 0);
                    continue;
                }
            }
        }
    }

    // ── 隔离级别：Seatbelt 可用性预检 + 严格策略（fail-closed）──
    const char* degradedEnv = getenv("CLIJUDGE_SANDBOX_ALLOW_DEGRADED");
    const bool allowDegraded = degradedEnv && degradedEnv[0] == '1';
    const bool strict = !trusted && !allowDegraded;
    static const bool kSeatbeltOk = probeSeatbelt();
    const bool useSeatbelt = !trusted && kSeatbeltOk;
    const int level = useSeatbelt ? 2 : 0;   // 2=Seatbelt+rlimit 0=仅 rlimit

    auto metaExtra = [&](bool ro) {
        std::string e = ",\"sandbox\":{\"level\":" + std::to_string(level) +
                        ",\"ro_root\":" + (ro ? "true" : "false") +
                        ",\"mem_scope\":\"process\",\"proc_scope\":\"process\"}";
        return e;
    };

    if (strict && !kSeatbeltOk) {
        // 拿不到 Seatbelt 就不放行不可信程序（与 Linux 严格模式同语义）
        sbxDebugLog("policy-seatbelt", 0, 0);
        std::string ex = metaExtra(false);
        writeMeta(metaFile, -1, 0, 0, "SANDBOX_ERROR", ex.c_str());
        return result;
    }

    // 进程数: 上限 1 且不可信 → 不放行 process-fork（对齐 Linux seccomp 拒 fork；
    // pthread_create 不受 process-fork 约束，线程仍可用）
    const bool denyProcessCreate = useSeatbelt && maxProcesses == 1;
    std::string profile;
    if (useSeatbelt) {
        profile = buildSeatbeltProfile(resolved, workDirReal, tmpDirReal, !denyProcessCreate);
    }

    pid_t pid = fork();
    if (pid < 0) {
        sbxDebugLog("fork", errno, level);
        std::string ex = metaExtra(false);
        writeMeta(metaFile, -1, 0, 0, "SYSTEM_ERROR", ex.c_str());
        return result;
    }

    if (pid == 0) {
        // 独立进程组: 超时/OOM/进程数超限时父进程 kill(-pid) 整组击杀
        setpgid(0, 0);

        struct rlimit rl;
        if (timeLimitMs > 0) {
            // CPU 时间兜底（软限），超出触发 SIGXCPU；墙钟轮询通常先命中
            rl.rlim_cur = rl.rlim_max = (timeLimitMs + 999) / 1000 + 1;
            setrlimit(RLIMIT_CPU, &rl);
        }
        if (stackLimitBytes > 0) {
            // 栈大小跟随内存限制（与其它平台行为一致）
            rl.rlim_cur = rl.rlim_max = stackLimitBytes;
            setrlimit(RLIMIT_STACK, &rl);
        }
        if (outputLimitBytes > 0) {
            // 写文件大小上限，超出触发 SIGXFSZ → 上层判定 OUTPUT_LIMIT
            rl.rlim_cur = rl.rlim_max = (rlim_t)outputLimitBytes;
            setrlimit(RLIMIT_FSIZE, &rl);
        }
        rl.rlim_cur = rl.rlim_max = 0;
        setrlimit(RLIMIT_CORE, &rl);

        // 标准句柄（文件在子进程内打开 —— 线程安全，且发生在 Seatbelt 之前，
        // 因此结果文件位于 workingDir 之外也能正常写）
        if (io && !io->inherit) {
            int inFd = io->fdStdin;
            int outFd = io->fdStdout;
            int errFd = io->fdStderr;
            if (inFd < 0 && !io->stdinPath.empty()) {
                inFd = open(io->stdinPath.c_str(), O_RDONLY);
                if (inFd < 0) { sbxDebugLog("io-stdin", errno, level); _exit(126); }
            }
            if (outFd < 0 && !io->stdoutPath.empty()) {
                outFd = open(io->stdoutPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (outFd < 0) { sbxDebugLog("io-stdout", errno, level); _exit(126); }
            }
            if (errFd < 0 && !io->stderrPath.empty()) {
                errFd = open(io->stderrPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (errFd < 0) { sbxDebugLog("io-stderr", errno, level); _exit(126); }
            }
            if (inFd >= 0 && inFd != STDIN_FILENO) { dup2(inFd, STDIN_FILENO); if (inFd > STDERR_FILENO) close(inFd); }
            if (outFd >= 0 && outFd != STDOUT_FILENO) { dup2(outFd, STDOUT_FILENO); if (outFd > STDERR_FILENO) close(outFd); }
            if (errFd >= 0 && errFd != STDERR_FILENO) { dup2(errFd, STDERR_FILENO); if (errFd > STDERR_FILENO) close(errFd); }
        }

        if (!workingDir.empty() && chdir(workingDir.c_str()) != 0) {
            sbxDebugLog("chdir", errno, level);
            _exit(126);
        }

        // 关闭继承自父进程的全部多余 fd（多线程并行评测/双进程管道评测下，
        // 不关会让对端永远读不到 EOF）。0/1/2 已是目标句柄。
        {
            long openMax = sysconf(_SC_OPEN_MAX);
            if (openMax < 0 || openMax > 4096) openMax = 1024;
            for (int fd = 3; fd < (int)openMax; fd++) close(fd);
        }

        // Seatbelt 必须在 execve 之前安装：profile 会约束随后加载的程序
        if (useSeatbelt) {
            char* err = nullptr;
            if (sandbox_init(profile.c_str(), 0, &err) != 0) {
                if (err) {
                    sbxDebugNote("seatbelt", err);
                    sandbox_free_error(err);
                } else {
                    sbxDebugLog("seatbelt", 0, level);
                }
                _exit(126); // 安装失败 → 拒绝执行（fail-closed）
            }
            if (err) sandbox_free_error(err);
        }

        execve(resolved.c_str(), argv.data(), envp.data());
        sbxDebugLog("execve", errno, level); // exec 被拒/路径失效：上层按 127 判 SANDBOX_ERROR
        _exit(127);
    }

    // 父进程兜底设置进程组（防子进程先于 setpgid 退出的竞态，无害）
    setpgid(pid, pid);

    auto start = std::chrono::steady_clock::now();
    int status = 0;

    bool exited = false, timedOut = false, oom = false, procLimited = false;
    size_t peakKB = 0;
    // Seatbelt 已拒绝 fork 时无需轮询计数；其余（可信用/上限>1/降级）靠轮询兜底
    const bool pollProcCount = (maxProcesses > 0) && !denyProcessCreate;

    while (true) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid || w < 0) { exited = true; break; }

        auto now = std::chrono::steady_clock::now();
        unsigned int elapsed =
            (unsigned int)std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();

        if (timeLimitMs > 0 && elapsed >= timeLimitMs) {
            timedOut = true;
            break;
        }

        size_t curKB = readPhysFootprintKB(pid);
        if (curKB > peakKB) peakKB = curKB;
        if (memLimitKB > 0 && curKB > memLimitKB) {
            oom = true;
            break;
        }

        if (pollProcCount && countPgidProcs(pid) > (size_t)maxProcesses) {
            procLimited = true;
            break;
        }

        // 5ms: macOS 没有 cgroup/VmHWM 那样的精确峰值口径，采样越密漏判越少
        usleep(5 * 1000);
    }

    // 超时/OOM/进程数超限: 击杀整个进程组并收割
    if (timedOut || oom || procLimited) {
        kill(-pid, SIGKILL);
        waitpid(pid, &status, 0);
    } else if (exited) {
        // 正常退出: 清理残余的组内进程（对齐 Windows KILL_ON_JOB_CLOSE）
        kill(-pid, SIGKILL);
    }

    // SIGXCPU（CPU 软限触发）视为超时
    if (!timedOut && !oom && WIFSIGNALED(status) && WTERMSIG(status) == SIGXCPU)
        timedOut = true;

    // SIGXFSZ（RLIMIT_FSIZE 写文件超限触发）→ 输出超限
    bool outLimited = false;
    if (!timedOut && !oom && WIFSIGNALED(status) && WTERMSIG(status) == SIGXFSZ)
        outLimited = true;

    // 轮询间隙内超过内存限制但进程已自行退出 → 补判 MLE
    if (!oom && memLimitKB > 0 && peakKB > memLimitKB)
        oom = true;

    // stdout 文件超限补判（轮询间隙内写完退出）
    if (!oom && !timedOut && !outLimited && outputLimitBytes > 0 && io && !io->stdoutPath.empty()) {
        std::error_code ec;
        auto sz = std::filesystem::file_size(io->stdoutPath, ec);
        if (!ec && (size_t)sz > outputLimitBytes) outLimited = true;
    }

    int exitCode = 0;
    if (exited) {
        if (WIFEXITED(status)) exitCode = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) exitCode = 128 + WTERMSIG(status);
    }

    unsigned int timeUsed = (unsigned int)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();

    // 沙箱安装失败：保留退出码 126/127（各平台统一约定）
    const bool sandboxError =
        exited && WIFEXITED(status) && (exitCode == 126 || exitCode == 127);

    const char* signal = "null";
    if (sandboxError) signal = "SANDBOX_ERROR";
    else if (oom) signal = "MEMORY_LIMIT";
    else if (timedOut) signal = "SIGKILL";
    else if (procLimited) signal = "PROC_LIMIT";
    else if (outLimited) signal = "OUTPUT_LIMIT";

    writeMeta(metaFile, exitCode, timeUsed, peakKB, signal, metaExtra(useSeatbelt).c_str());

    result.exitCode = exitCode;
    result.timeUsedMs = timeUsed;
    result.memoryUsedKB = peakKB;
    result.signal = signal;
    result.success = !sandboxError;
    return result;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#endif // __linux__ / __APPLE__

} // namespace clijudge

#endif // _WIN32

// ══════════════════════════════════════════════════════════════
// 双进程互连运行（交互题 / 自交互题 / 通信题）—— 三平台共用
//
// 语义: A.stdout → B.stdin, B.stdout → A.stdin；两侧各自独立沙箱
// （时限/内存/进程数/可信级别可分别指定）。
// 一方结束后父进程立刻关闭自己持有的该侧管道端副本，使对端读到 EOF，
// 避免双方互相等待而死锁（谁先结束谁先断开）。
//
// stderr 与 meta 落盘到 resultDir（缺省 = workDir），文件名固定为
// pair_a_stderr.txt / pair_b_stderr.txt / pair_a_meta.json / pair_b_meta.json；
// stdout 已接入管道，不单独落盘（需要选手标准输出的题型用单进程 sandbox_run）。
//
// 注意: untrusted 侧不要设置 trusted=true；interactor/grader 需要在工作目录
// 写结果文件或启动对端进程时，把该侧 spec.trusted 置为 true。
// ══════════════════════════════════════════════════════════════
#include <chrono>
#include <future>
#include <thread>
#include <filesystem>
#include <fstream>

namespace clijudge {

// 单侧运行配置（两侧同一结构，便于自交互题复用同一可执行文件）
struct SandboxPairSpec {
    std::string exe;                        // 可执行文件
    std::vector<std::string> args;          // 参数
    std::vector<std::string> extraEnv;      // 追加环境变量 "K=V"
    int timeLimitMs = 2000;                 // 时限 (含宽限的杀进程时限)
    int memoryLimitMB = 256;                // 内存上限
    int maxProcesses = 1;                   // 进程树上限 (可信侧需放开)
    bool trusted = false;                   // 可信运行 (交互器/grader)
};

struct SandboxPairResult {
    SandboxResult a = { 0, 0, 0, "null", false };
    SandboxResult b = { 0, 0, 0, "null", false };
    std::string aStderrPath;
    std::string bStderrPath;
    std::string aMetaPath;
    std::string bMetaPath;
    std::string error;   // 非空 = 管道创建/准备失败 (两侧均未运行)
};

inline SandboxPairResult sandbox_run_pair(
    const SandboxPairSpec& a,
    const SandboxPairSpec& b,
    const std::string& workDir,
    const std::string& resultDir = "",
    size_t outputLimitBytes = 0
) {
    SandboxPairResult pr;
    std::error_code ec;
    std::filesystem::create_directories(workDir, ec);
    const std::string rdir = resultDir.empty() ? workDir : resultDir;
    std::filesystem::create_directories(rdir, ec);

    pr.aStderrPath = (std::filesystem::path(rdir) / "pair_a_stderr.txt").string();
    pr.bStderrPath = (std::filesystem::path(rdir) / "pair_b_stderr.txt").string();
    pr.aMetaPath = (std::filesystem::path(rdir) / "pair_a_meta.json").string();
    pr.bMetaPath = (std::filesystem::path(rdir) / "pair_b_meta.json").string();
    std::remove(pr.aMetaPath.c_str());
    std::remove(pr.bMetaPath.c_str());

    SandboxStdio aIo;
    aIo.inherit = false;
    aIo.stderrPath = pr.aStderrPath;
    SandboxStdio bIo;
    bIo.inherit = false;
    bIo.stderrPath = pr.bStderrPath;

#ifdef _WIN32
    SECURITY_ATTRIBUTES saN = {};
    saN.nLength = sizeof(saN);
    saN.bInheritHandle = FALSE;  // 只在各自 spawn 窗口内临时开启所需端
    HANDLE a2bR = NULL, a2bW = NULL, b2aR = NULL, b2aW = NULL;
    if (!CreatePipe(&a2bR, &a2bW, &saN, 0) || !CreatePipe(&b2aR, &b2aW, &saN, 0)) {
        // 任一管道失败: 关闭已创建的句柄，避免泄漏
        if (a2bR) CloseHandle(a2bR);
        if (a2bW) CloseHandle(a2bW);
        if (b2aR) CloseHandle(b2aR);
        if (b2aW) CloseHandle(b2aW);
        pr.error = "System Error: pipe creation failed";
        return pr;
    }
    aIo.hStdout = a2bW;   // A 写 → B 读
    bIo.hStdin = a2bR;
    bIo.hStdout = b2aW;   // B 写 → A 读
    aIo.hStdin = b2aR;
    // 关闭 A 侧持有的管道端 (A 结束后调用, 让 B 读到 EOF)
    auto closeA = [&]() {
        if (a2bW) { CloseHandle(a2bW); a2bW = NULL; }
        if (b2aR) { CloseHandle(b2aR); b2aR = NULL; }
    };
    // 关闭 B 侧持有的管道端 (B 结束后调用, 让 A 读到 EOF)
    auto closeB = [&]() {
        if (a2bR) { CloseHandle(a2bR); a2bR = NULL; }
        if (b2aW) { CloseHandle(b2aW); b2aW = NULL; }
    };
#else
    int a2b[2] = { -1, -1 }, b2a[2] = { -1, -1 };
    if (pipe(a2b) != 0 || pipe(b2a) != 0) {
        if (a2b[0] >= 0) ::close(a2b[0]);
        if (a2b[1] >= 0) ::close(a2b[1]);
        if (b2a[0] >= 0) ::close(b2a[0]);
        if (b2a[1] >= 0) ::close(b2a[1]);
        pr.error = "System Error: pipe creation failed";
        return pr;
    }
    aIo.fdStdout = a2b[1];   // A 写 → B 读
    bIo.fdStdin = a2b[0];
    bIo.fdStdout = b2a[1];   // B 写 → A 读
    aIo.fdStdin = b2a[0];
    auto closeA = [&]() {
        if (a2b[1] >= 0) { ::close(a2b[1]); a2b[1] = -1; }
        if (b2a[0] >= 0) { ::close(b2a[0]); b2a[0] = -1; }
    };
    auto closeB = [&]() {
        if (a2b[0] >= 0) { ::close(a2b[0]); a2b[0] = -1; }
        if (b2a[1] >= 0) { ::close(b2a[1]); b2a[1] = -1; }
    };
#endif
    auto closeAll = [&]() { closeA(); closeB(); };

    auto futA = std::async(std::launch::async, [&]() {
        return sandbox_run((unsigned int)a.timeLimitMs, (size_t)a.memoryLimitMB,
                           (unsigned int)a.maxProcesses, pr.aMetaPath.c_str(),
                           a.exe.c_str(), a.args, false, &aIo, workDir,
                           a.extraEnv, outputLimitBytes, a.trusted);
    });
    auto futB = std::async(std::launch::async, [&]() {
        return sandbox_run((unsigned int)b.timeLimitMs, (size_t)b.memoryLimitMB,
                           (unsigned int)b.maxProcesses, pr.bMetaPath.c_str(),
                           b.exe.c_str(), b.args, false, &bIo, workDir,
                           b.extraEnv, outputLimitBytes, b.trusted);
    });

    // 轮询: 一方结束后立刻关闭其父进程端副本 (否则对端等不到 EOF)
    bool aDone = false, bDone = false;
    while (!aDone || !bDone) {
        if (!aDone && futA.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            aDone = true;
            closeA();
        }
        if (!bDone && futB.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            bDone = true;
            closeB();
        }
        if (!aDone || !bDone)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    pr.a = futA.get();
    pr.b = futB.get();
    closeAll();
    return pr;
}

// ══════════════════════════════════════════════════════════════
// 链式（线性）运行：stage[0].stdout → stage[1].stdin →
//                  stage[1].stdout → stage[2].stdin → ...
//
// 语义: 依次串联 N 个进程，前一段的 stdout 直接接到后一段的 stdin；
// 首段 stdin 为空文件（显式 EOF，不继承评测进程标准输入），末段 stdout
// 落盘为 chain_last_stdout.txt（上层需要从 stdout 取最终答案时使用）。
// 各段时限/内存/进程数/可信级别独立；stderr 与 meta 落盘到 resultDir
// （缺省 = workDir），文件名为 chain_<i>_stderr.txt / chain_<i>_meta.json。
//
// 所有段并发启动：任何一段的输出都可能写满管道缓冲，串行启动会互相阻塞。
// 某段结束后父进程立刻关闭它持有的该段管道端，让下游读到 EOF。
// ══════════════════════════════════════════════════════════════
struct SandboxChainResult {
    std::vector<SandboxResult> stages;
    std::vector<std::string> stderrPaths;
    std::vector<std::string> metaPaths;
    std::string lastStdoutPath;   // 末段 stdout 落盘路径
    std::string error;            // 非空 = 管道创建/准备失败 (各段均未运行)
};

inline SandboxChainResult sandbox_run_chain(
    const std::vector<SandboxPairSpec>& stages,
    const std::string& workDir,
    const std::string& resultDir = "",
    size_t outputLimitBytes = 0
) {
    SandboxChainResult cr;
    const size_t n = stages.size();
    if (n == 0) {
        cr.error = "System Error: empty run chain";
        return cr;
    }
    std::error_code ec;
    std::filesystem::create_directories(workDir, ec);
    const std::string rdir = resultDir.empty() ? workDir : resultDir;
    std::filesystem::create_directories(rdir, ec);

    cr.stages.assign(n, SandboxResult{ 0, 0, 0, "null", false });
    cr.stderrPaths.resize(n);
    cr.metaPaths.resize(n);
    cr.lastStdoutPath = (std::filesystem::path(rdir) / "chain_last_stdout.txt").string();
    std::remove(cr.lastStdoutPath.c_str());

    std::vector<SandboxStdio> ios(n);
    for (size_t i = 0; i < n; i++) {
        ios[i].inherit = false;
        cr.stderrPaths[i] = (std::filesystem::path(rdir) /
                             ("chain_" + std::to_string(i) + "_stderr.txt")).string();
        cr.metaPaths[i] = (std::filesystem::path(rdir) /
                           ("chain_" + std::to_string(i) + "_meta.json")).string();
        ios[i].stderrPath = cr.stderrPaths[i];
        std::remove(cr.metaPaths[i].c_str());
    }
    ios[n - 1].stdoutPath = cr.lastStdoutPath;
    // 首段 stdin: 空文件, 保证读到 EOF 而不是继承评测进程的标准输入
    const std::string emptyIn = (std::filesystem::path(rdir) / "chain_empty_in.txt").string();
    {
        std::ofstream f(emptyIn, std::ios::binary);
        if (!f) {
            cr.error = "System Error: cannot prepare chain stdin";
            return cr;
        }
    }
    ios[0].stdinPath = emptyIn;

    // 管道端持有者: 第 i 根管子连接 stage[i] 的 stdout 与 stage[i+1] 的 stdin,
    // 两端分别只交给一个进程使用 (spawn 窗口内各自临时开启继承)。
    struct ChainPipe {
#ifdef _WIN32
        HANDLE rd = NULL;
        HANDLE wr = NULL;
#else
        int rd = -1;
        int wr = -1;
#endif
    };
    std::vector<ChainPipe> pipes(n > 1 ? n - 1 : 0);

#ifdef _WIN32
    SECURITY_ATTRIBUTES saN = {};
    saN.nLength = sizeof(saN);
    saN.bInheritHandle = FALSE;
    for (size_t i = 0; i + 1 < n; i++) {
        if (!CreatePipe(&pipes[i].rd, &pipes[i].wr, &saN, 0)) {
            for (auto& p : pipes) {
                if (p.rd) CloseHandle(p.rd);
                if (p.wr) CloseHandle(p.wr);
            }
            cr.error = "System Error: pipe creation failed";
            return cr;
        }
    }
    for (size_t i = 0; i + 1 < n; i++) {
        ios[i].hStdout = pipes[i].wr;       // stage i 写
        ios[i + 1].hStdin = pipes[i].rd;    // stage i+1 读
    }
    // 关闭某段持有的两端 (该段结束后调用, 让下游读到 EOF)
    auto closeStage = [&](size_t i) {
        if (i + 1 < n && pipes[i].wr) { CloseHandle(pipes[i].wr); pipes[i].wr = NULL; }
        if (i > 0 && pipes[i - 1].rd) { CloseHandle(pipes[i - 1].rd); pipes[i - 1].rd = NULL; }
    };
    auto closeAll = [&]() {
        for (auto& p : pipes) {
            if (p.rd) { CloseHandle(p.rd); p.rd = NULL; }
            if (p.wr) { CloseHandle(p.wr); p.wr = NULL; }
        }
    };
#else
    for (size_t i = 0; i + 1 < n; i++) {
        int fds[2] = { -1, -1 };
        if (pipe(fds) != 0) {
            for (auto& p : pipes) {
                if (p.rd >= 0) ::close(p.rd);
                if (p.wr >= 0) ::close(p.wr);
            }
            cr.error = "System Error: pipe creation failed";
            return cr;
        }
        pipes[i].rd = fds[0];
        pipes[i].wr = fds[1];
    }
    for (size_t i = 0; i + 1 < n; i++) {
        ios[i].fdStdout = pipes[i].wr;
        ios[i + 1].fdStdin = pipes[i].rd;
    }
    auto closeStage = [&](size_t i) {
        if (i + 1 < n && pipes[i].wr >= 0) { ::close(pipes[i].wr); pipes[i].wr = -1; }
        if (i > 0 && pipes[i - 1].rd >= 0) { ::close(pipes[i - 1].rd); pipes[i - 1].rd = -1; }
    };
    auto closeAll = [&]() {
        for (auto& p : pipes) {
            if (p.rd >= 0) { ::close(p.rd); p.rd = -1; }
            if (p.wr >= 0) { ::close(p.wr); p.wr = -1; }
        }
    };
#endif

    std::vector<std::future<SandboxResult>> futs;
    futs.reserve(n);
    for (size_t i = 0; i < n; i++) {
        futs.push_back(std::async(std::launch::async, [&, i]() {
            return sandbox_run((unsigned int)stages[i].timeLimitMs,
                               (size_t)stages[i].memoryLimitMB,
                               (unsigned int)stages[i].maxProcesses,
                               cr.metaPaths[i].c_str(), stages[i].exe.c_str(),
                               stages[i].args, false, &ios[i], workDir,
                               stages[i].extraEnv, outputLimitBytes, stages[i].trusted);
        }));
    }

    // 轮询: 一段结束后立刻关闭其父进程端副本 (否则下游等不到 EOF)
    std::vector<bool> done(n, false);
    size_t remaining = n;
    while (remaining > 0) {
        for (size_t i = 0; i < n; i++) {
            if (done[i]) continue;
            if (futs[i].wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
                done[i] = true;
                remaining--;
                closeStage(i);
            }
        }
        if (remaining > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    for (size_t i = 0; i < n; i++) cr.stages[i] = futs[i].get();
    closeAll();
    return cr;
}

} // namespace clijudge

#endif // CLIJUDGE_SANDBOX_RUNNER_HPP