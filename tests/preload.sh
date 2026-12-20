#!/usr/bin/env bash
# Runs real, unmodified programs with slaballoc injected via LD_PRELOAD.
set -euo pipefail
LIB=$(realpath "$1")
fail=0
run() {
  local name=$1; shift
  if out=$(LD_PRELOAD="$LIB" "$@" 2>&1); then echo "ok    $name"; else echo "FAIL  $name"; echo "$out" | tail -5; fail=1; fi
}
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
seq 1 300000 | shuf --random-source=<(yes) > "$tmp/nums"
run "ls -laR /usr/include"         ls -laR /usr/include
run "sort 300k lines"              bash -c "sort -n '$tmp/nums' | tail -1 | grep -qx 300000"
run "python3 dict/list churn"      python3 -c "
d={}
for i in range(300000): d[str(i)]=[i]*(i%17)
assert sum(len(v) for v in d.values())>0
import threading
def w():
    x=[bytes(i%3000) for i in range(20000)]
ts=[threading.Thread(target=w) for _ in range(8)]
[t.start() for t in ts]; [t.join() for t in ts]"
run "python3 subprocess (fork)"    python3 -c "import subprocess; assert subprocess.run(['true']).returncode==0"
run "gzip/gunzip round trip"       bash -c "gzip -c '$tmp/nums' | gunzip | cmp - '$tmp/nums'"
run "grep -E over /usr/include"    bash -c "grep -rEc 'struct [a-z_]+ \{' /usr/include >/dev/null"
if command -v git >/dev/null; then
  run "git init/commit/log"        bash -c "cd '$tmp' && git init -q r && cd r && seq 1 1000 > f && git add f && git -c user.name=t -c user.email=t@t commit -qm m && git log --oneline | grep -q m"
fi
exit $fail
