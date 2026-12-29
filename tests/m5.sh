#!/bin/bash
# Milestone 5 tests: the vmm command and the network. Run with: make test
#   NET_MB=1000      data for each network transfer (default 500)
#   PEER_MB=5        data between two VMs (default: as NET_MB)
#   NET_SECONDS=3600 repeat the transfers for this long (default 0: once)
#   SEEDS=5          runs of the hostile network driver (default 20)
cd "$(dirname "$0")/.." || exit 1
PATH=$PATH:/usr/sbin:/sbin

[ -f guest/out/bzImage ] || { echo "FAIL  run 'make guest' first"; exit 1; }
mkdir -p build
work=$(mktemp -d "$PWD/build/m5.XXXXXX") || exit 1
export VMM_HOME=$work/vms
# Never leave a VM behind, whatever happens.
cleanup() {
    for vm in "$VMM_HOME"/*/; do
        vm=$(basename "$vm")
        ./vmostafa stop "$vm" --force >/dev/null 2>&1
    done
    rm -rf "$work"
}
trap cleanup EXIT
failed=0

pass() { echo "PASS  $1"; }
fail() {
    echo "FAIL  $1"
    [ -s "$work/out" ] && tail -n 30 "$work/out" | sed 's/^/      /'
    failed=1
}

# v ARGUMENTS...: run vmm, keep its output and exit code
v() { ./vmostafa "$@" >"$work/out" 2>&1 </dev/null; code=$?; }

# wrong CODE ARGUMENTS...: vmm must refuse this with the given exit code
all_refused=1
wrong() {
    local want=$1
    shift
    v "$@"
    [ "$code" -eq "$want" ] && [ -s "$work/out" ] && return
    all_refused=0
    echo "      exit code $code instead of $want: vmostafa $*"
}

# number NAME FIELD: one number from "vmostafa show --json"
number() { ./vmostafa show "$1" --json | tr ',' '\n' | sed -n "s/.*\"$2\": \([0-9]*\).*/\1/p"; }
state() { ./vmostafa show "$1" --json | sed -n 's/.*"state": "\([a-z]*\)".*/\1/p'; }
# wait_for NAME TEXT: until the console shows it, at most 60 seconds
wait_for() {
    for _ in $(seq 600); do
        ./vmostafa log "$1" 2>/dev/null | grep -qF -- "$2" && return 0
        sleep 0.1
    done
    return 1
}
counter() { ./vmostafa log "$1" | grep -c '^count'; }

# --- T2.7: every command ---------------------------------------------------

ok=1
v list && grep -q "no VMs" "$work/out" || ok=0
v run --name one --no-net --kernel build/testos.bin --mem 32M --cmd "counter 0 20"
[ "$code" -eq 0 ] && [ "$(state one)" = running ] || ok=0
v run --name two --no-net --kernel build/testos.bin --cmd "counter 0 20"
[ "$code" -eq 0 ] || ok=0
v list
[ "$(grep -c running "$work/out")" -eq 2 ] || ok=0
wait_for one "count 5" || ok=0
if [ "$ok" -eq 1 ]; then
    pass "VMs run in the background, and are listed"
else
    fail "running and listing VMs"
fi

if command -v python3 >/dev/null; then
    ok=1
    ./vmostafa list --json >"$work/out"
    python3 -c 'import json, sys
vms = json.load(open(sys.argv[1]))
assert [v["name"] for v in vms] == ["one", "two"]
assert all(v["state"] == "running" and v["pid"] > 0 for v in vms)
' "$work/out" >"$work/error" 2>&1 || ok=0
    ./vmostafa show one --json | python3 -m json.tool >/dev/null || ok=0
    [ "$ok" -eq 1 ] && pass "the JSON output is valid" || fail "JSON output"
fi

v pause one
paused=$(state one)
before=$(counter one)
other=$(counter two)
sleep 1
after=$(counter one)
other_after=$(counter two)
v resume one
sleep 1
if [ "$paused" = paused ] && [ "$before" -eq "$after" ] &&
    [ "$other_after" -gt "$other" ] && [ "$(counter one)" -gt "$after" ] &&
    [ "$(state one)" = running ]; then
    pass "a VM can be paused and resumed, and others go on"
else
    fail "pause and resume ($paused, $before, $after, $(counter one))"
fi

wrong 2
wrong 2 fly
wrong 2 run
wrong 2 run --name "../x"
wrong 2 run --name ""
wrong 2 run --name x --cpu 0
wrong 2 run --name x --cpu 101
wrong 2 run --name x --cpu 5x
wrong 2 run --name x extra
wrong 1 run --name x --mem 7
wrong 1 run --name x --image "$work/missing"
wrong 1 run --name x --kernel tests/m5.sh
wrong 4 run --name one
wrong 4 start one
wrong 4 delete one --yes
wrong 3 show nobody
wrong 3 start nobody
wrong 3 stop nobody
wrong 2 show
wrong 2 show one two
wrong 2 stop one --fast
wrong 2 list one
wrong 2 network sideways
v list
grep -q '^x ' "$work/out" && all_refused=0
if [ "$all_refused" -eq 1 ]; then
    pass "23 wrong commands are refused with the right exit code"
else
    fail "wrong commands"
fi

ok=1
v stop one
[ "$code" -eq 0 ] && [ "$(state one)" = stopped ] || ok=0
wrong 1 stop one
wrong 1 pause one
wrong 1 console one
v start one
[ "$code" -eq 0 ] && [ "$(state one)" = running ] || ok=0
kill -KILL "$(number one pid)"
sleep 0.5
[ "$(state one)" = failed ] || ok=0
v start one
[ "$code" -eq 0 ] && [ "$(state one)" = running ] || ok=0
v stop one --force
[ "$code" -eq 0 ] || ok=0
wrong 4 delete one
[ "$(state one)" = stopped ] || ok=0
v delete one --yes
[ "$code" -eq 0 ] || ok=0
wrong 3 show one
v delete two --yes
[ "$code" -eq 4 ] || ok=0
v stop two
v delete two --yes
[ "$code" -eq 0 ] && [ "$all_refused" -eq 1 ] || ok=0
[ -z "$(ls "$VMM_HOME")" ] || ok=0
if [ "$ok" -eq 1 ]; then
    pass "stop, start, crash, restart and delete"
else
    fail "stop, start and delete"
fi

# --- T2.5: CPU limits ------------------------------------------------------

v run --name slow --no-net --kernel build/testos.bin --cpu 20 --cmd "cpu_burn 100"
v run --name fast --no-net --kernel build/testos.bin --cpu 60 --cmd "cpu_burn 100"
sleep 1
shares=
ok=1
s0=$(number slow cpu_ms) t0=$(number slow uptime_ms)
f0=$(number fast cpu_ms) u0=$(number fast uptime_ms)
sleep 5
s1=$(number slow cpu_ms) t1=$(number slow uptime_ms)
f1=$(number fast cpu_ms) u1=$(number fast uptime_ms)
slow=$(((s1 - s0) * 1000 / (t1 - t0)))
fast=$(((f1 - f0) * 1000 / (u1 - u0)))
shares="$((slow / 10)).$((slow % 10))% and $((fast / 10)).$((fast % 10))%"
if [ "$slow" -ge 180 ] && [ "$slow" -le 220 ] && [ "$fast" -ge 540 ] &&
    [ "$fast" -le 660 ]; then
    pass "limits of 20% and 60% of a CPU are kept ($shares)"
else
    fail "limits of 20% and 60% of a CPU ($shares)"
fi
v stop slow
v stop fast
v delete slow --yes
v delete fast --yes

# --- Linux in the background -----------------------------------------------

ok=1
truncate -s 64M "$work/disk.img"
mkfs.ext4 -q -F "$work/disk.img"
v run --name linux --no-net --disk "$work/disk.img"
[ "$code" -eq 0 ] || ok=0
wait_for linux "disk mounted" || ok=0
sleep 1
# The sum is calculated by the guest, so its echo of our input is no proof.
(printf 'echo sum $((40 + 2)) $(hostname)\n'; sleep 2) |
    ./vmostafa console linux >"$work/out" 2>&1
grep -q "sum 42 linux" "$work/out" || ok=0
if [ "$ok" -eq 1 ]; then
    pass "the console of a VM in the background works"
else
    fail "the console of a VM in the background"
fi

ok=1
# Not saved on purpose: "vmostafa stop" has to do that.
(printf 'echo precious >/disk/file\n'; sleep 1) |
    ./vmostafa console linux >/dev/null 2>&1
v stop linux
[ "$code" -eq 0 ] && ! grep -q "by force" "$work/out" || ok=0
e2fsck -fn "$work/disk.img" >"$work/out" 2>&1 || ok=0
v start linux
wait_for linux "disk mounted" || ok=0
sleep 1
(printf 'cat /disk/file\n'; sleep 2) |
    ./vmostafa console linux >"$work/out" 2>&1
grep -q "^precious" "$work/out" || ok=0
v pause linux
v stop linux
[ "$code" -eq 0 ] || ok=0
if [ "$ok" -eq 1 ]; then
    pass "stop saves the disk and turns Linux off cleanly"
else
    fail "a clean stop of Linux"
fi

ok=1
v delete linux --yes
[ -f "$work/disk.img" ] || ok=0
v run --name linux --no-net --disk "$work/disk.img"
v stop linux --force
v delete linux --yes --disks
[ "$code" -eq 0 ] && [ ! -e "$work/disk.img" ] || ok=0
if [ "$ok" -eq 1 ]; then
    pass "disk images are deleted only when asked"
else
    fail "deleting disk images"
fi

# --- Network ---------------------------------------------------------------

# The tests get a network of their own, so they never touch the real one.
# Some systems allow that only for root.
if unshare -rnm sh -c 'ip link add x type bridge' 2>/dev/null; then
    own="unshare -rnm"
elif [ "$(id -u)" -eq 0 ]; then
    own="unshare -nm"
else
    echo "      The network tests need root rights on this system."
    own="sudo unshare -nm"
fi
$own env "PATH=$PATH" "NET_MB=${NET_MB:-500}" \
    "PEER_MB=${PEER_MB:-${NET_MB:-500}}" "NET_SECONDS=${NET_SECONDS:-0}" \
    "SEEDS=${SEEDS:-20}" bash tests/net.sh || failed=1

[ "$failed" -eq 0 ] && echo "All milestone 5 tests passed."
exit "$failed"
