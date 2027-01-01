# dxx-judge-kernel

Node.js wrapper for the [CliJudge](https://github.com/dxxjudges/clijudge) sandbox kernel.
It runs an executable with time / memory / process limits and captures stdout & stderr.

- **Windows**: Job Object + restricted token (LUA + write-restricted) + Low integrity level
- **Linux / Android**: namespaces (`user/mount/pid/net/ipc/uts`) + seccomp + `RLIMIT_*`
- **macOS**: Seatbelt (`sandbox_init` + SBPL: writes/network/exec confinement) + `RLIMIT_*` + 5 ms polling
- Prebuilt binaries for Windows x64 / arm64, Linux x64 / arm64, macOS x64 / arm64, Android arm64 — no compiler needed at install time.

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
| `interactor` | object | — | Interaction / communication tasks: peer process whose stdio is wired to `exe` |
| `selfInteraction` | object | — | Self-interaction tasks: run `exe` twice with inter-connected stdio |
| `checker` | object | — | Checker run after the main program finishes (exit code `0` = accepted) |
| `encoding` | `'utf8'` \| `'buffer'` | `'utf8'` | Encoding of returned `stdout` / `stderr` |

### Interaction, self-interaction and checker

`interactor`, `selfInteraction` and `checker` accept the same per-process options as
the top level (`exe` / `args` / `env` / `timeLimitMs` / `memoryLimitMB` / `maxProcesses` /
`trusted`); unset limits inherit the top-level values.

```js
// Interaction / communication: exe.stdout -> interactor.stdin, interactor.stdout -> exe.stdin
kernel.run({ exe: 'program.exe', interactor: { exe: 'interactor.exe', args: ['1.in'] } });

// Self-interaction: the same exe runs twice; roles are distinguished by args/env
kernel.run({
  exe: 'program.exe',
  selfInteraction: { args0: ['0'], args1: ['1'], env0: { ROLE: '0' }, env1: { ROLE: '1' } }
});

// Self-interaction with a middle program: exe.stdout -> middle.stdin -> peer.stdin
kernel.run({
  exe: 'program.exe',
  selfInteraction: {
    args0: ['0'], args1: ['1'],
    middle: { exe: 'middle.exe', args: ['score.txt', 'message.txt'] }
  }
});

// Constructive task: run the program, then verify its output file with a checker
kernel.run({ exe: 'program.exe', checker: { exe: 'checker.exe', args: ['answer/1.out'] } });
```

- In pair mode the two processes are wired by pipes; `stdin` is ignored and the
  program's `stdout` is not captured (it goes to the peer). Top-level fields describe
  the first process (`exe`), the second one is reported in `peer` (`pairMode` is
  `'interactor'` or `'selfInteraction'`).
- `selfInteraction.middle` switches self-interaction into a linear chain:
  `exe.stdout → middle.stdin`, `middle.stdout → peer.stdin`. The two `exe` runs no
  longer talk to each other directly, `pairMode` becomes `'selfInteractionChain'`,
  the middle program is reported in `middle` (defaults to `trusted: true`) and the
  peer's `stdout` is captured in `peer.stdout` instead of being piped away.
- `checker` runs only when the main sandbox did not fail (`ok === true`), with an empty
  stdin, in the same `cwd`. Exit code `0` means accepted, anything else is a rejection;
  the kernel just reports the result (`checker.exitCode`), scoring is up to the caller.
  Checkers default to `trusted: true`.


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
| `pairMode`, `peer` | Present in pair mode: mode name and the result of the second process (`'selfInteractionChain'` when a middle program is used) |
| `middle` | Present in chained self-interaction: the middle program's result (`exitCode`, `signal`, `stderr`, ...) |
| `checker` | Present when `checker` was requested: its result (`exitCode`, `signal`, `stdout`, ...) |

`run()` is synchronous; `runAsync()` returns a Promise with the same result.

## Security notes

- Untrusted runs (`trusted: false`) apply the same restrictions as CliJudge judging:
  Windows uses a write-restricted Low-IL token; Linux drops namespaces, applies seccomp,
  a read-only root, cgroup v2 limits and `RLIMIT_*`.
- On Linux, untrusted runs are fail-closed: if full isolation (namespaces + read-only
  root) cannot be established, the kernel reports `SANDBOX_ERROR` instead of running
  the program. Restricted hosts (e.g. containers with unprivileged user namespaces
  disabled) can opt into graceful degradation with `CLIJUDGE_SANDBOX_ALLOW_DEGRADED=1`.
- On macOS an untrusted run gets a Seatbelt (SBPL) profile with the same semantics as
  the Linux read-only root: reads are allowed everywhere, writes are limited to `cwd`
  plus the temporary directory, `deny network*` blocks networking, `process-exec` is
  limited to the program itself, and `maxProcesses: 1` additionally denies
  `process-fork` (threads still work). A `(deny default)` profile with per-path read
  allow-lists is deliberately avoided: it blocks non-path capabilities (`mach-lookup`,
  `ipc-posix-shm`) that runtimes need at startup, making processes abort with a silent
  `SIGABRT`.
  Resources use `RLIMIT_CPU/STACK/FSIZE/CORE` plus 5 ms polling; the memory peak is
  per-process (`max(phys_footprint, pti_resident_size)`), so it is sampled rather than
  exact. If Seatbelt cannot be installed (e.g. the kernel binary is already sandboxed by
  a parent), the run fails closed with `SANDBOX_ERROR` unless
  `CLIJUDGE_SANDBOX_ALLOW_DEGRADED=1` is set.
- On Windows the effective working directory (`cwd`, or the generated temp directory)
  has its integrity label lowered; **do not point `cwd` at system or personal folders**.
- The child gets a minimal environment whitelist; secrets in `process.env` are not inherited.
- Output is captured through files inside the working directory and returned base64-encoded.

## License

MIT
