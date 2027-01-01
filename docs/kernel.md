# dxx-judge-kernel 评测内核

`dxx-judge-kernel` 是从 CliJudge 判题流程里抽出来的**独立沙箱执行内核**：给它一个可执行文件，
它在受限环境里跑完、按限额监控，然后把退出码、真实耗时、峰值内存和 stdout/stderr 一次性回传。

一次调用 = 一行 JSON 进、一行 JSON 出。没有守护进程、没有数据库、没有状态。

```
                    ┌──────────────────────────────┐
  请求 JSON  ──────▶ │  dxx-judge-kernel（单次进程） │ ──────▶  响应 JSON
   (stdin)          │   沙箱 + 限额 + 输出捕获      │        (stdout)
                    └──────────────────────────────┘
```

---

## 为什么用它

### 与 CliJudge 判题内核同源

内核就是 CliJudge 判题时用的 `sandbox_runner.hpp` 编译产物，与命令行判题、GUI 判题共享同一份
沙箱实现。你在本地用 kernel 测出来的时间、内存和信号，和真正判题时一致，不存在"本地能过、
判题机超时"的两套标准。

### 预编译、零依赖、装完就能用

npm 包内置 7 个平台的二进制，`npm install` 不需要编译器、不需要 CMake、不需要管理员权限：

| 平台 | 文件 |
| --- | --- |
| Windows x64 | `prebuilds/windows/dxx-judge-kernel.exe` |
| Windows arm64 | `prebuilds/windows-arm64/dxx-judge-kernel-windows-arm64.exe` |
| Linux x64 | `prebuilds/linux/dxx-judge-kernel-linux.bin` |
| Linux arm64 | `prebuilds/linux-arm64/dxx-judge-kernel-linux-arm64.bin` |
| macOS x64 | `prebuilds/macos/dxx-judge-kernel-macos.bin` |
| macOS arm64 | `prebuilds/macos-arm64/dxx-judge-kernel-macos-arm64.bin` |
| Android arm64 | `prebuilds/android-arm64/dxx-judge-kernel-android-arm64.bin` |

> macOS 二进制链接系统 libSystem，无需额外依赖；从 macOS 11 起可直接运行。
> CI 用单个 `macos-latest` runner 构建，产物随 runner 架构落在 `prebuilds/macos`（Intel）
> 或 `prebuilds/macos-arm64`（Apple Silicon）；`index.js` 在原生架构缺失时回退另一架构
> （Apple Silicon 可经 Rosetta 2 运行 x64）。

二进制是静态链接的，拷到别的机器上也能直接跑；对任何语言都只暴露"stdin 进 JSON、stdout 出 JSON"
这一种协议，Python、Go、PHP、Java 都能调用。

### 真沙箱，而不是 ulimit 摆设

| 平台 | 隔离手段 |
| --- | --- |
| Windows | Job Object（KILL_ON_JOB_CLOSE、禁 BREAKAWAY、进程数与内存上限）+ 受限令牌（LUA + WRITE_RESTRICTED，剥离调试/模拟等高危特权）+ 工作目录降为 Low 完整性级别 |
| Linux / Android | 命名空间阶梯（user/mnt/pid/net/ipc/uts）→ 只读根 + 可写工作目录 → seccomp 拦截危险系统调用 → cgroup v2 内存/进程限额 → `RLIMIT_*` 兜底 |
| macOS | Seatbelt（`sandbox_init` + SBPL），语义对齐 Linux 的只读根：**读全放行**，写入仅限工作目录与 TMPDIR，`deny network*` 封网，`process-exec` 仅允许程序自身，`maxProcesses: 1` 时拒绝 `process-fork`（线程不受限）。资源侧用 `RLIMIT_CPU/STACK/FSIZE/CORE` 兜底 + 5ms 轮询（`proc_pid_rusage` 的 `phys_footprint` 与 `proc_pidinfo` 的 `pti_resident_size` 取大；`proc_listpids` 计进程数） |

> macOS 为什么不采用 `(deny default)` + 逐路径读白名单：这类 profile 会连运行时启动所需的
> 非路径能力（`mach-lookup`、`ipc-posix-shm`）一并拦掉，进程在 exec 之后会**静默 SIGABRT**
> （stdout/stderr 全空，无法诊断）。判题真正需要的"不改系统、不联网、不乱起进程"由写白名单 +
> `deny network*` + fork 限制覆盖，与 Linux 的只读根语义一致。
>
> 另外 macOS 不设 `RLIMIT_AS`/`RLIMIT_DATA`：前者会被 dyld 共享缓存的巨大虚拟地址空间撑爆，
> 后者基线占用几乎吃掉额度（实测 64MB 限额下程序首次 `malloc` 即失败）。因此内存上限是
> **轮询采样判定**，口径为单进程，与 Windows/Linux 的整树精确峰值略有差异。

不可信程序（`trusted: false`）在 Linux 上是 **fail-closed**：拿不到达标的隔离（没有可用命名空间、
只读根没建起来）就直接回 `SANDBOX_ERROR` 拒绝运行，而不是悄悄降级成"裸跑"。受限环境
（容器、部分 VPS）可以用 `CLIJUDGE_SANDBOX_ALLOW_DEGRADED=1` 显式允许降级，此时 meta 里会标注
实际隔离等级，调用方自己决定是否接受。macOS 同理：Seatbelt 装不上（例如内核进程本身已被上游
沙箱包裹）时同样 fail-closed。

### 限额粒度细

时间（wall）、峰值内存（整棵进程树优先）、进程数、单文件输出上限都能单独设置；
超出限额不是杀掉进程了事，而是给出明确信号：`SIGKILL`（超时）、`MEMORY_LIMIT`、`PROC_LIMIT`、
`OUTPUT_LIMIT`、`SECCOMP`。

### 覆盖特殊题型

除普通单进程运行外，还支持三类判题场景，都是同一套沙箱：

- **交互题 / 通信题**：`interactor` 指定对端程序，两侧 stdio 通过管道直接对接；
- **自交互题**：`selfInteraction` 让同一个可执行文件跑两份、stdio 互连，用参数和环境变量区分角色；
  给出 `selfInteraction.middle` 时改为链式（首份 → 中间程序 → 第二份）；
- **构造题**：`checker` 在主程序结束后运行校验器，kernel 回传其退出码供调用方判定。

---

## 如何调用

### 1. Node.js（推荐）

```bash
npm install dxx-judge-kernel
```

```js
const kernel = require('dxx-judge-kernel');

const r = kernel.run({
  exe: './a.exe',
  args: [],
  stdin: '1 2\n',
  timeLimitMs: 1000,
  memoryLimitMB: 256,
  maxProcesses: 1,
  outputLimitBytes: 0
});

console.log(r.exitCode, r.timeMs, r.memoryKB);   // 0 15 656
console.log(r.stdout);                            // "3\n"
if (r.timedOut) console.log('超时');
```

`run()` 是同步的，`runAsync()` 返回 Promise，二者结果结构相同；`encoding: 'buffer'` 可拿到
原始二进制输出。沙箱本身启动失败（不是程序崩溃）时 `run()` 会抛异常，异常对象带 `signal` 字段。

### 2. 直接调用二进制（任意语言）

```bash
echo '{"exe":"/path/a.out","args":[],"stdin":"1 2\n","timeLimitMs":1000,"memoryLimitMB":256}' \
  | ./dxx-judge-kernel-linux.bin
```

```powershell
'{"exe":"C:\path\a.exe","stdin":"1 2`n"}' | .\dxx-judge-kernel.exe
```

```python
import json, subprocess

req = {"exe": "./a.out", "stdin": "1 2\n", "timeLimitMs": 1000, "memoryLimitMB": 256}
p = subprocess.run(["./dxx-judge-kernel-linux.bin"],
                   input=json.dumps(req).encode(), capture_output=True)
res = json.loads(p.stdout)
print(res["exitCode"], res["timeMs"], res["memoryKB"])
```

成功时进程退出码为 `0`，响应里 `ok` 为 `true`；请求字段非法或沙箱启动失败时退出码为 `2`，
`ok` 为 `false`，`error` 里是原因。

### 3. 在 CliJudge 内部

命令行判题与 GUI 判题直接调用同一头文件里的 `sandbox_run()` / `sandbox_run_pair()`，
不经过 JSON 协议——kernel 只是把这层能力暴露给外部语言。

---

## 请求字段

| 字段 | 类型 | 默认 | 说明 |
| --- | --- | --- | --- |
| `exe` | string | — | 必填，要运行的程序（不走 shell，参数原样传递） |
| `args` | string[] | `[]` | 程序参数 |
| `cwd` | string | 自动临时目录 | 工作目录；省略时创建临时目录并在结束后删除 |
| `stdin` | string | `""` | 一次性写入子进程 stdin 的数据 |
| `env` | object | `{}` | 追加/覆盖到最小环境白名单（PATH、SystemRoot 等） |
| `timeLimitMs` | number | `2000` | 时间限制，上限 24 小时 |
| `memoryLimitMB` | number | `256` | 内存限制，上限 1048576 MB |
| `maxProcesses` | number | `1` | 进程树内最大进程数，1–4096 |
| `outputLimitBytes` | number | `0` | 单个输出文件上限，0 = 不限，最大 16 MB |
| `trusted` | boolean | `false` | 放宽隔离，仅用于编译器、SPJ 等可信程序 |
| `interactor` | object | — | 交互题/通信题的对端进程 |
| `selfInteraction` | object | — | 自交互题：同一 exe 跑两份并互连 stdio（给出 `middle` 时改为链式） |
| `checker` | object | — | 主程序结束后运行的校验器（退出码 0 = 通过） |
| `encoding` | `'utf8'` \| `'buffer'` | `'utf8'` | 仅 Node 封装层：stdout/stderr 的解码方式 |

`interactor` / `selfInteraction` / `checker` 的子字段与顶层同名（`exe`、`args`、`env`、
`timeLimitMs`、`memoryLimitMB`、`maxProcesses`、`trusted`），未指定的限额继承顶层值；
`checker.trusted` 默认 `true`（校验器属于出题方提供的可信程序）。

`selfInteraction.middle` 是可选中间程序（子字段同上，`trusted` 默认 `true`）：给出时两次运行
不再直接互连，而是串联成 `exe.stdout → middle.stdin`、`middle.stdout → peer.stdin`；
末段 stdout 落盘后回传，`pairMode` 变为 `selfInteractionChain`，中间程序结果在 `middle`。

---

## 响应字段

| 字段 | 说明 |
| --- | --- |
| `ok` / `success` | 程序是否被沙箱成功拉起并跑完（与退出码无关） |
| `exitCode` | 程序退出码 |
| `signal` | 字符串：`"null"`（正常结束）、`SIGKILL`、`MEMORY_LIMIT`、`OUTPUT_LIMIT`、`PROC_LIMIT`、`SECCOMP`、`SANDBOX_ERROR` |
| `timeMs` | 实际耗时（wall time） |
| `memoryKB` | 峰值内存（整棵进程树优先，口径见下） |
| `stdout` / `stderr` | 输出内容，原生协议为 Base64，Node 层自动解码 |
| `stdoutTruncated` / `stderrTruncated` | 是否触发 16 MB 捕获上限 |
| `pairMode` | 双进程/链式模式下为 `interactor`、`selfInteraction` 或 `selfInteractionChain` |
| `peer` | 双进程模式下第二个进程的结果，字段与本表一致 |
| `middle` | 链式自交互题中中间程序的结果，字段与本表一致 |
| `checker` | 请求了 `checker` 时存在，结构与本表一致（判定看 `checker.exitCode`） |
| `error` | `ok=false` 时的原因描述 |

Node 封装额外把 `signal` 折算成布尔量：`timedOut`、`memoryExceeded`、`outputExceeded`、
`processLimitExceeded`、`seccompKilled`、`sandboxError`。

---

## 特殊题型示例

```js
// 交互题 / 通信题：选手 stdout → 交互器 stdin，交互器 stdout → 选手 stdin
kernel.run({
  exe: 'player.exe',
  interactor: { exe: 'interactor.exe', args: ['1.in'] },
  timeLimitMs: 2000
});

// 自交互题：同一个程序跑两份，角色由参数与环境变量区分
kernel.run({
  exe: 'player.exe',
  selfInteraction: {
    args0: ['0'], args1: ['1'],
    env0: { ROLE: '0' }, env1: { ROLE: '1' }
  }
});

// 自交互题 + 中间程序：exe.stdout → middle.stdin，middle.stdout → peer.stdin
kernel.run({
  exe: 'player.exe',
  selfInteraction: {
    args0: ['0'], args1: ['1'],
    middle: { exe: 'middle.exe', args: ['score.txt', 'message.txt'] }
  }
});

// 构造题：先跑程序，再运行校验器
const r = kernel.run({
  exe: 'player.exe',
  checker: { exe: 'checker.exe', args: ['1.in', '1.ans'] }
});
const accepted = r.checker.exitCode === 0;
```

双进程模式下两侧管道直接对接：`stdin` 字段被忽略，`stdout` 不再单独捕获（它已经流给对端），
顶层字段描述第一个进程，第二个进程的结果在 `peer` 里。

链式（给出 `middle`）时首段 stdout 同样流走，末段 stdout 落盘后回传到 `peer.stdout`；
中间程序写出的判题结果（若使用 CliJudge 约定，即 `argv = (scoreFile, messageFile)`）
由调用方自行读取。

---

## 边界与限制

使用前请确认这些边界，它们不是缺陷，而是有意的设计取舍：

**输出与输入**

- stdout/stderr 各自最多回传 16 MB，超出部分截断并置 `*Truncated`；`outputLimitBytes` 上限也是 16 MB。
- `stdin` 是一次性写入后关闭的，不支持真正的交互式 TTY；需要对话请用 `interactor` 双进程模式。
- 双进程模式下 `stdout` 不捕获，只能从对端或程序自己写的文件里拿结果。

**资源**

- 时间限制按 wall time 计（包含调度与 I/O 等待），不是纯 CPU 时间。
- 内存读数是**峰值**：Windows 优先取整个 Job 树的 `PeakJobMemoryUsed`，Linux 优先取 cgroup v2 的
  `memory.peak`；拿不到整树口径时退回主进程 `VmHWM`，此时数值只代表主进程。
- 进程数限制为 1 时，Linux 侧由 seccomp 拒绝创建新进程、macOS 侧由 SBPL 拒绝 `process-fork`
  （线程不受限）；需要多进程的程序请显式调大。
- `maxProcesses` 上限 4096，`memoryLimitMB` 上限 1048576，`timeLimitMs` 上限 24 小时，超出会被钳制。

**平台**

- Windows 会把工作目录（`cwd` 或自动临时目录）的完整性标签降为 Low：**不要把 `cwd` 指向系统目录
  或存放个人文件的目录**，否则这些文件的读写行为会受影响。
- Windows 没有挂载命名空间，文件映射靠复制 + 只读属性实现；Linux 用 bind mount + remount ro；
  macOS 用指向主机原件的符号链接，写保护由 Seatbelt 的写白名单保证。
- Linux 不可信运行是 fail-closed：容器里没有 user namespace 时会直接 `SANDBOX_ERROR`，
  需要显式设置 `CLIJUDGE_SANDBOX_ALLOW_DEGRADED=1` 才允许降级。
- macOS 不可信运行同样是 fail-closed：Seatbelt 装不上（例如 kernel 进程本身已被上游沙箱包裹、
  或缺少 Xcode Command Line Tools）时直接 `SANDBOX_ERROR`；设 `CLIJUDGE_SANDBOX_DEBUG=<文件>`
  可拿到 `sbx-FAIL site=... errno=...` 失败点，受限环境再用 `CLIJUDGE_SANDBOX_ALLOW_DEGRADED=1` 降级。
- macOS 的内存上限是 5ms 轮询采样（单进程口径，`phys_footprint` 与 `pti_resident_size` 取大）：
  瞬时内存尖峰可能漏判，`memoryLimitMB` 卡得很紧时建议留余量；时间限制仍以墙钟准时击杀。
- Linux 无 root 且 cgroup 未委派时，内存/进程限额退化为 `RLIMIT_*` + 轮询口径，峰值读数同步退化。
- 不支持 Windows GUI 子系统程序（没有窗口与桌面，只有控制台）。

**职责边界**

- 只管"跑一次程序并如实报告资源与退出状态"，不做答案比对、不判题、不算分；
  `checker` 的退出码也原样回传，接受与否由调用方决定。
- 不含队列、并发调度、结果持久化与分布式执行——这些属于上层 OJ 系统。
- 同一个 `cwd` 不能并发执行两次 `run()`（内部会写 `.dxx-kernel.*` 临时文件）；
  批量评测请每次用独立目录（省略 `cwd` 由内核自动建临时目录即可）。
- 程序对工作目录有读写权限，请不要把不该被不可信程序读到的文件放进去。

---

## 安全建议

1. 评测不可信代码一律 `trusted: false`；`trusted: true` 只给编译器、SPJ、checker 这类可信程序。
2. 不要复用带敏感内容的目录作为 `cwd`；默认临时目录最安全。
3. 子进程只继承最小环境白名单，`process.env` 里的密钥不会泄露；但显式传入的 `env` 会被子进程看到。
4. 生产环境建议再套一层容器/低权限用户，把 kernel 当作"第二道防线"而不是唯一防线。
5. Linux 上优先保证 user namespace 可用；确实不可用时，明确接受 `CLIJUDGE_SANDBOX_ALLOW_DEGRADED=1`
   带来的隔离降级风险。macOS 同理：Seatbelt 不可用时默认拒跑，降级需显式开关。

---

## 兼容性与许可

- 请求/响应字段向后兼容：未知字段被忽略，旧版本内核不会因为新字段报错；新增能力（交互/自交互/checker）
  从 1.4.0 起提供。
- 许可：MIT。源码在 [CliJudge 仓库](https://github.com/dxxjudges/clijudge) 的 `npm/` 目录，
  沙箱实现见 `include/sandbox_runner.hpp`；npm 包页：[dxx-judge-kernel](https://www.npmjs.com/package/dxx-judge-kernel)。
