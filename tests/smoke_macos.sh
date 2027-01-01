#!/bin/bash
# CliJudge macOS smoke —— 验证 Seatbelt(SBPL) + setrlimit 沙箱的实际行为
#
# 与 smoke_linux.sh 的分工：
#   smoke_linux.sh 覆盖全部命令面（题目/文章/比赛/CDF/自定义语言…）；
#   本脚本只覆盖 macOS 分支特有的隔离语义（能力限制 + 资源限制），
#   因此刻意写得很短，且每条断言都对应一个可观察的沙箱行为。
#
# 依赖: clang (Xcode CLT 自带 g++/clang++)、bash
set -u
BIN="${CIJUDGE_BIN:-$(cd "$(dirname "$0")/.." && pwd)/clijudge}"
TROOT="${TMPDIR:-/tmp}/cj_mac_smoke"
export CLIJUDGE_DATA_DIR="$TROOT/data"
W="$TROOT/work"
rm -rf "$TROOT"
mkdir -p "$CLIJUDGE_DATA_DIR" "$W"
pass=0; fail=0
t() { # t <name> <0=pass> [detail]
  if [ "$2" -eq 0 ]; then pass=$((pass+1)); echo "PASS: $1"; else fail=$((fail+1)); echo "FAIL: $1  ${3:-}"; fi
}
run() { OUT=$("$BIN" "$@" 2>&1); CODE=$?; }

# 沙箱失败点会写进这个文件，失败时便于定位（Seatbelt profile 语法错误等）
export CLIJUDGE_SANDBOX_DEBUG="$TROOT/sbx.dbg"
uname -a
sw_vers 2>/dev/null || true

run help
[ $CODE -eq 0 ] && echo "$OUT" | grep -q Usage; t "help" $? "$OUT"

# ── 基础判题链路（编译 + Seatbelt 内执行）────────────────────
run problem create "A + B"
P1=$(echo "$OUT" | sed -n 's/.*ID: \([0-9]*\).*/\1/p' | head -1)
[ -n "$P1" ]; t "problem create" $? "$OUT"
printf '1 2\n' > "$W/in.txt"; printf '3\n' > "$W/out.txt"
run problem testdata "$P1" create "$W/in.txt" "$W/out.txt" 1000 256 50
echo "$OUT" | grep -q "Test case created"; t "testdata create" $? "$OUT"

cat > "$W/ac.cpp" <<'EOF'
#include <iostream>
int main(){long long a,b;std::cin>>a>>b;std::cout<<a+b<<std::endl;return 0;}
EOF
run problem submit "$P1" "$W/ac.cpp" --as alice
[ $CODE -eq 0 ] && echo "$OUT" | grep -q "Status: AC"; t "submit AC under seatbelt" $? "code=$CODE $OUT"

run ide run "$W/ac.cpp" "$W/in.txt"
[ $CODE -eq 0 ] && echo "$OUT" | grep -q "^3" && echo "$OUT" | grep -q "Exit code: 0"; t "ide run" $? "code=$CODE $OUT"

# ── 资源限制：TLE / MLE ──────────────────────────────────
run problem create "TLE"
P2=$(echo "$OUT" | sed -n 's/.*ID: \([0-9]*\).*/\1/p' | head -1)
run problem testdata "$P2" create "$W/in.txt" "$W/out.txt" 500 256 50
cat > "$W/tle.cpp" <<'EOF'
#include <cstdio>
int main(){volatile unsigned long x=0; for(;;) x++; return 0;}
EOF
run problem submit "$P2" "$W/tle.cpp" --as alice
echo "$OUT" | grep -q "Status: TLE"; t "TLE via wall-clock polling" $? "code=$CODE $OUT"

run problem create "MLE"
P3=$(echo "$OUT" | sed -n 's/.*ID: \([0-9]*\).*/\1/p' | head -1)
run problem testdata "$P3" create "$W/in.txt" "$W/out.txt" 3000 64 50
cat > "$W/mle.cpp" <<'EOF'
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
int main(){
  // 注意: 必须真的"用到"这些内存，否则 clang -O2 会把 malloc/memset 整段消除
  // （死存储消除），于是进程内存始终只有 1MB 左右，永远触发不了 MLE。
  static char* keep[512];
  volatile unsigned char sink = 0;
  int n = 0;
  for (int i = 0; i < 256; i++) {
    char* p = (char*)malloc(1 << 20);
    if (!p) break;
    for (int j = 0; j < (1 << 20); j += 4096) p[j] = (char)(i + j);  // 触页
    sink ^= (unsigned char)p[i & 1023];                             // 读取，阻止优化
    keep[n++] = p;
    usleep(5000);
  }
  sleep(1);
  printf("%d\n", (int)sink);
  return 0;
}
EOF
run problem submit "$P3" "$W/mle.cpp" --as alice
echo "$OUT" | grep -q "Status: MLE"; t "MLE via phys_footprint polling" $? "code=$CODE $OUT"

# ── 能力限制：进程数 / 网络 / 越界写入 ────────────────────
run problem create "FORK"
P4=$(echo "$OUT" | sed -n 's/.*ID: \([0-9]*\).*/\1/p' | head -1)
run problem testdata "$P4" create "$W/in.txt" "$W/out.txt" 1000 256 50
cat > "$W/fork.cpp" <<'EOF'
#include <cstdio>
#include <unistd.h>
int main(){
  long long a,b;
  if (scanf("%lld %lld",&a,&b)!=2) return 1;
  // maxProcesses==1 且不可信 → SBPL 不放行 process-fork，fork 应失败
  pid_t pid = fork();
  if (pid < 0) { printf("%lld\n", a+b); return 0; }
  printf("FORKED\n");
  return 0;
}
EOF
run problem submit "$P4" "$W/fork.cpp" --as alice
[ $CODE -eq 0 ] && echo "$OUT" | grep -q "Status: AC"; t "process-fork denied" $? "code=$CODE $OUT"

run problem create "NET"
P5=$(echo "$OUT" | sed -n 's/.*ID: \([0-9]*\).*/\1/p' | head -1)
run problem testdata "$P5" create "$W/in.txt" "$W/out.txt" 2000 256 50
cat > "$W/net.cpp" <<'EOF'
#include <cstdio>
#include <cstring>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
int main(){
  long long a,b;
  if (scanf("%lld %lld",&a,&b)!=2) return 1;
  bool blocked = false;
  int s = socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0) {
    blocked = true;                       // socket 创建即被拒
  } else {
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(80);
    inet_pton(AF_INET, "1.1.1.1", &sa.sin_addr);
    blocked = (connect(s, (struct sockaddr*)&sa, sizeof(sa)) != 0);
    close(s);
  }
  printf("%lld\n", blocked ? a + b : -1);
  return 0;
}
EOF
run problem submit "$P5" "$W/net.cpp" --as alice
[ $CODE -eq 0 ] && echo "$OUT" | grep -q "Status: AC"; t "network denied" $? "code=$CODE $OUT"

run problem create "WRITE"
P6=$(echo "$OUT" | sed -n 's/.*ID: \([0-9]*\).*/\1/p' | head -1)
run problem testdata "$P6" create "$W/in.txt" "$W/out.txt" 1000 256 50
cat > "$W/write.cpp" <<'EOF'
#include <cstdio>
#include <cstdlib>
#include <string>
int main(){
  long long a,b;
  if (scanf("%lld %lld",&a,&b)!=2) return 1;
  const char* home = getenv("HOME");
  std::string outside = std::string(home ? home : "/Users/Shared") + "/cj_mac_escape.txt";
  FILE* f = fopen(outside.c_str(), "w");   // workingDir 之外 → 必须被拒
  if (f) { fputs("escaped", f); fclose(f); printf("ESCAPED\n"); return 0; }
  FILE* g = fopen("inside.txt", "w");      // workingDir 之内 → 必须可写
  if (g) { fputs("ok", g); fclose(g); }
  printf("%lld\n", g ? a + b : -1);
  return 0;
}
EOF
run problem submit "$P6" "$W/write.cpp" --as alice
[ $CODE -eq 0 ] && echo "$OUT" | grep -q "Status: AC"; t "write outside workdir denied, inside allowed" $? "code=$CODE $OUT"

run problem create "READ"
P7=$(echo "$OUT" | sed -n 's/.*ID: \([0-9]*\).*/\1/p' | head -1)
run problem testdata "$P7" create "$W/in.txt" "$W/out.txt" 1000 256 50
cat > "$W/read.cpp" <<'EOF'
#include <cstdio>
int main(){
  long long a,b;
  if (scanf("%lld %lld",&a,&b)!=2) return 1;
  FILE* f = fopen("/etc/passwd", "rb");    // 系统只读路径 → 必须可读
  if (!f) { printf("-1\n"); return 0; }
  fclose(f);
  printf("%lld\n", a+b);
  return 0;
}
EOF
run problem submit "$P7" "$W/read.cpp" --as alice
[ $CODE -eq 0 ] && echo "$OUT" | grep -q "Status: AC"; t "system read-only path readable" $? "code=$CODE $OUT"

# 沙箱内不允许残留可执行逃逸：即使能写文件，也不能 exec（SBPL 只放行自身 exe）
run problem create "EXEC"
P8=$(echo "$OUT" | sed -n 's/.*ID: \([0-9]*\).*/\1/p' | head -1)
run problem testdata "$P8" create "$W/in.txt" "$W/out.txt" 1000 256 50
cat > "$W/exec.cpp" <<'EOF'
#include <cstdio>
#include <unistd.h>
int main(){
  long long a,b;
  if (scanf("%lld %lld",&a,&b)!=2) return 1;
  // 尝试 exec 系统程序: SBPL 只放行自身可执行文件 → 必须失败
  execl("/bin/echo", "echo", "ESCAPED", (char*)nullptr);
  printf("%lld\n", a+b);
  return 0;
}
EOF
run problem submit "$P8" "$W/exec.cpp" --as alice
[ $CODE -eq 0 ] && echo "$OUT" | grep -q "Status: AC"; t "exec of other binaries denied" $? "code=$CODE $OUT"

echo "----------------------------------------"
echo "macOS smoke: $pass passed, $fail failed"

# 失败时补充诊断: 用 kernel（它会回传子进程 stderr）直接跑一个最小程序，
# 分别覆盖 untrusted（Seatbelt）与 trusted（仅 rlimit），用于区分
# "Seatbelt 能力限制导致崩溃" 与 "资源限制导致崩溃"。
if [ "$fail" -ne 0 ]; then
  REPO="$(cd "$(dirname "$0")/.." && pwd)"
  DIAG="$TROOT/diag"
  mkdir -p "$DIAG"
  printf '#include <stdio.h>\nint main(){printf("hi\\n");return 0;}\n' > "$DIAG/hello.c"
  clang -O2 -o "$DIAG/hello" "$DIAG/hello.c" 2>/dev/null || true
  clang++ -std=c++17 -O2 -Wall -I "$REPO/include" -o "$DIAG/kernel" "$REPO/npm/kernel_main.cpp" 2>/dev/null || true
  if [ -x "$DIAG/hello" ] && [ -x "$DIAG/kernel" ]; then
    for trusted in false true; do
      echo "--- kernel diag: trusted=$trusted ---"
      printf '{"exe":"%s/hello","timeLimitMs":2000,"memoryLimitMB":256,"trusted":%s}\n' \
        "$DIAG" "$trusted" > "$DIAG/req.json"
      "$DIAG/kernel" < "$DIAG/req.json" > "$DIAG/res.json" 2>&1 || true
      python3 -c "import json,base64;d=json.load(open('$DIAG/res.json'));print({k:v for k,v in d.items() if k not in ('stdout','stderr')});print('STDOUT:',repr(base64.b64decode(d.get('stdout') or '')));print('STDERR:',repr(base64.b64decode(d.get('stderr') or '')))" 2>/dev/null || cat "$DIAG/res.json"
    done
  fi
  echo "--- sandbox debug ---"
  cat "$TROOT/sbx.dbg" 2>/dev/null || echo "(no sbx debug output)"

  # 内存口径实测: 直接验证 proc_pid_rusage / proc_pidinfo 在本机能否取到 RSS
  cat > "$DIAG/hog.c" <<'HOGEOF'
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/resource.h>
int main(void) {
  static char* keep[256];
  volatile unsigned char sink = 0;
  int n = 0;
  for (int i = 0; i < 128; i++) {
    char* p = (char*)malloc(1 << 20);
    if (!p) { printf("alloc-fail at %d\n", i); break; }
    for (int j = 0; j < (1 << 20); j += 4096) p[j] = (char)(i + j);
    sink ^= (unsigned char)p[i & 1023];
    keep[n++] = p;
  }
  sleep(3);
  struct rusage ru; memset(&ru, 0, sizeof(ru));
  getrusage(RUSAGE_SELF, &ru);
  printf("hog_maxrss_mb=%ld sink=%d\n", (long)(ru.ru_maxrss / (1024 * 1024)), (int)sink);
  return 0;
}
HOGEOF
  cat > "$DIAG/apiprobe.c" <<'PROBEEOF'
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <libproc.h>
int main(void) {
  pid_t pid = fork();
  if (pid == 0) { execl("./hog", "hog", (char*)0); _exit(127); }
  char cmd[128];
  snprintf(cmd, sizeof(cmd), "ps -o rss= -p %d", (int)pid);
  for (int i = 0; i < 4; i++) {
    usleep(300000);
    struct rusage_info_v2 ri; memset(&ri, 0, sizeof(ri));
    int r1 = proc_pid_rusage(pid, RUSAGE_INFO_V2, (rusage_info_t*)&ri);
    struct proc_taskinfo ti; memset(&ti, 0, sizeof(ti));
    int r2 = proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, (int)sizeof(ti));
    char psrss[64] = { 0 };
    FILE* pf = popen(cmd, "r");
    if (pf) { if (!fgets(psrss, sizeof(psrss), pf)) psrss[0] = 0; pclose(pf); }
    psrss[strcspn(psrss, "\r\n")] = 0;
    printf("iter=%d rusage_rc=%d footprint=%lluMB pidinfo_rc=%d rss=%lluMB ps_rss_kb=%s\n",
           i, r1, (unsigned long long)(ri.ri_phys_footprint >> 20),
           r2, (unsigned long long)(ti.pti_resident_size >> 20), psrss);
    fflush(stdout);
  }
  int st = 0;
  waitpid(pid, &st, 0);
  struct rusage ru; memset(&ru, 0, sizeof(ru));
  getrusage(RUSAGE_CHILDREN, &ru);
  printf("children_maxrss_mb=%ld\n", (long)(ru.ru_maxrss / (1024 * 1024)));
  return 0;
}
PROBEEOF
  if clang -O2 -o "$DIAG/hog" "$DIAG/hog.c" 2>/dev/null && \
     clang -O2 -o "$DIAG/apiprobe" "$DIAG/apiprobe.c" 2>/dev/null; then
    echo "--- memory api probe ---"
    ( cd "$DIAG" && ./apiprobe )
  fi
fi

[ "$fail" -eq 0 ]
