#!/bin/bash
# Milestone 11 tests: the dashboard, encrypted connections, and VM processes
# that can do little harm. Run with: make test
cd "$(dirname "$0")/.." || exit 1
PATH=$PATH:/usr/sbin:/sbin
work=$(mktemp -d "$PWD/build/m11.XXXXXX") || exit 1
export VMM_HOME=$work/vms
trap './vmostafa stop safe --force >/dev/null 2>&1; rm -rf "${work:?}"' EXIT
failed=0
pass() { echo "PASS  $1"; }
fail() { echo "FAIL  $1"; failed=1; }

./build/securetest self || failed=1
./build/sandbox || failed=1

# A real VM
./vmostafa run --name safe --no-net --kernel build/testos.bin --mem 32M \
    --cmd "counter 0 100" >"$work/out" 2>&1 || cat "$work/out"
pid=$(pgrep -f "vmostafa-run.*$work/vms/safe" | head -n 1)
limits=$(awk '$1 == "Seccomp:" || $1 == "NoNewPrivs:" || $1 == "CapEff:" ||
              $1 == "CapPrm:" { printf "%s%s ", $1, $2 }' "/proc/$pid/status")
if [ "$limits" = "CapPrm:0000000000000000 CapEff:0000000000000000 NoNewPrivs:1 Seccomp:2 " ]; then
    pass "a running VM has no special rights, and only the system calls it needs"
else
    fail "a running VM: $limits"
fi
if [ "$(stat -c %a "$work/vms")" = 700 ]; then
    pass "nobody else can look into the folder of the VMs"
else
    fail "others can look into $work/vms"
fi

if command -v python3 >/dev/null; then
    python3 tests/dashboard.py || failed=1
else
    echo "INFO  no python3, so the dashboard was not tested"
fi
[ "$failed" -eq 0 ] && echo "All milestone 11 tests passed."
exit "$failed"
