#!/bin/bash
# Milestone 8 tests: the fault lab. Run with: make test-lab
# It needs root rights, and a lab that is not running. Your own lab, in
# ~/.local/share/vmm-lab, is not touched.
#   TIMES=100     how often the lab is created and removed (default 20). In
#                 every fifth time, it is killed halfway.
#   SECONDS_EACH=5  length of each measurement (default 3)
#   LOOSE=1       for slow machines: accept larger differences
cd "$(dirname "$0")/.." || exit 1
PATH=$PATH:/usr/sbin:/sbin
if [ "$(id -u)" -ne 0 ]; then
    exec sudo --preserve-env=TIMES,SECONDS_EACH,LOOSE bash "$0"
fi
if [ -e /sys/fs/cgroup/vmm-lab ]; then
    echo "FAIL  a lab is running. First: ./vmostafa lab down"
    exit 1
fi
work=$(mktemp -d "$PWD/build/m8.XXXXXX") || exit 1
[ -n "${SUDO_UID:-}" ] && chown "$SUDO_UID:$SUDO_GID" "$work"
export VMM_LAB_HOME=$work/lab
trap './vmostafa lab down --force >/dev/null 2>&1; rm -rf "${work:?}"' EXIT
each=${SECONDS_EACH:-3}
loose=${LOOSE:-}
failed=0
pass() { echo "PASS  $1"; }
fail() {
    echo "FAIL  $1"
    [ -s "$work/out" ] && tail -n 20 "$work/out" | sed 's/^/      /'
    [ -s /run/vmm-lab/log ] && tail -n 8 /run/vmm-lab/log | sed 's/^/      lab: /'
    failed=1
}
v() { ./vmostafa "$@" >"$work/out" 2>&1 </dev/null; code=$?; }
on() { ./vmostafa --host "$@" >"$work/out" 2>&1 </dev/null; code=$?; }
# near VALUE WANTED PERCENT ABSOLUTE: is it close enough?
near() {
    [[ $1 =~ ^-?[0-9.]+$ && $2 =~ ^-?[0-9.]+$ ]] || return 1
    awk -v v="$1" -v w="$2" -v p="$3" -v a="$4" -v l="${loose:-0}" 'BEGIN {
        if (l) { p *= 5; a = a * 5 + 3 }
        d = v - w; d = d < 0 ? -d : d; exit !(d <= w * p / 100 || d <= a) }'
}
minus() { awk -v a="$1" -v b="$2" 'BEGIN { printf "%.3f", a - b }'; }

# What is there that belongs to a lab? Nothing, after its end.
leftovers() {
    ls -d /sys/fs/cgroup/vmm-lab /run/vmm-lab/socket 2>/dev/null
    ls /sys/block/*/dm/name 2>/dev/null | xargs -r cat | grep '^vmm-lab'
    grep -l "vmm-lab" /sys/block/loop*/loop/backing_file 2>/dev/null
    losetup -a 2>/dev/null | grep "$work"
    pgrep -f "$work" | while read -r pid; do
        [ "$pid" = $$ ] || tr '\0' ' ' <"/proc/$pid/cmdline" 2>/dev/null
    done | grep -v "m8.sh"
    ip link 2>/dev/null | grep -E ' (switch|cable|lab[0-9])[:@]'
}

# --- T4.1: create and remove ------------------------------------------------

ok=1
for i in $(seq "${TIMES:-20}"); do
    if [ $((i % 5)) -ne 0 ]; then
        v lab up
        [ "$code" -eq 0 ] || { ok=0; break; }
        [ "$i" -eq 1 ] && v lab disk one --size 16M
        v fault inject all disk-delay mild
        v fault inject lab2 disk-stall severe
        [ "$code" -eq 0 ] || { ok=0; break; }
        v lab down
        [ "$code" -eq 0 ] || { ok=0; break; }
    else
        # Killed at some moment: while it starts, or while a disk stands.
        ./vmostafa lab up >"$work/out" 2>&1 &
        sleep "$((RANDOM % 3)).$((RANDOM % 10))"
        ./vmostafa fault inject all disk-stall severe >/dev/null 2>&1
        ./vmostafa fault inject lab1 cpu severe >/dev/null 2>&1
        pids=$(pgrep -f "vmostafa lab up")
        case $((RANDOM % 3)) in
        0) kill -KILL $pids 2>/dev/null ;;                      # both
        1) kill -KILL $(echo "$pids" | head -n 1) 2>/dev/null ;; # the parent
        2) kill -KILL $(echo "$pids" | tail -n 1) 2>/dev/null ;; # the service
        esac
        { wait; } 2>/dev/null
        sleep 1
        v lab down --force                   # the normal way to clean up
    fi
    if [ -n "$(leftovers)" ]; then
        sleep 2                              # some things take a moment
        leftovers >"$work/out"
        [ -s "$work/out" ] && { ok=0; echo "      time $i"; break; }
    fi
done
if [ "$ok" -eq 1 ]; then
    pass "the lab was created and removed $i times, sometimes killed halfway. Nothing is left"
else
    fail "creating and removing the lab"
    exit 1
fi

# --- What the lab can do ----------------------------------------------------

ok=1
v lab up
[ "$code" -eq 0 ] || ok=0
v lab status
grep -c healthy "$work/out" | grep -q 3 || ok=0
grep -q "Disks: one" "$work/out" || ok=0     # it remembers its disks
on lab1 hosts
[ "$(grep -c online "$work/out")" -eq 3 ] || ok=0
v lab exec lab2 id -u
[ "$(cat "$work/out")" = "${SUDO_UID:-0}" ] || ok=0
v lab exec lab2 sh -c 'exit 7'
[ "$code" -eq 7 ] || ok=0
if [ "$ok" -eq 1 ]; then
    pass "three hosts, a controller, and programs inside them as a normal user"
else
    fail "the hosts of the lab"
fi

refused=1
no() {                                       # no CODE ARGUMENTS...
    local want=$1
    shift
    v "$@"
    [ "$code" -eq "$want" ] && [ -s "$work/out" ] && return
    refused=0
    echo "      exit code $code instead of $want: vmostafa $*"
}
no 4 lab up
no 2 lab up --hosts 0
no 3 fault inject lab9 cpu severe
no 2 fault inject lab1 fire severe
no 2 fault inject lab1 cpu 200
no 2 fault inject lab1 cpu enormous
no 2 fault inject lab1 cpu 50 --for x
no 2 fault inject lab1
no 3 fault clear lab9
no 3 lab exec lab9 true
no 4 lab disk one --size 16M
no 2 lab disk "a b" --size 16M
no 2 lab disk two --size 0M
no 3 lab disk two --remove
no 1 lab disk two --image /nowhere
setpriv --reuid 65534 --regid 65534 --clear-groups ./vmostafa fault clear \
    >"$work/out" 2>&1 && { refused=0; echo "      a stranger was let in"; }
if [ "$refused" -eq 1 ]; then
    pass "15 wrong commands and a stranger are refused"
else
    fail "commands that must be refused"
fi

# --- T4.2: is each fault as strong as it says? ------------------------------

disk=$VMM_LAB_HOME/disks/one
./vmostafa lab exec switch build/netcheck server 5000 >/dev/null 2>&1 &
sleep 0.5
probe() {                                    # probe HOST KIND: some numbers
    case $2 in
    disk) ./vmostafa lab exec "$1" build/labprobe disk "$disk" "${3:-$each}" ;;
    cpu) ./vmostafa lab exec "$1" build/labprobe cpu "$each" 2 ;;
    net) ./vmostafa lab exec "$1" build/labprobe net 10.77.0.1 5000 "${3:-2000}" ;;
    esac 2>>"$work/out"
}
: >"$work/out"
read -r disk0 _ <<<"$(probe lab2 disk)"
read -r net0 lost0 <<<"$(probe lab2 net)"
read -r cpu0 <<<"$(probe lab2 cpu)"
read -r other_disk0 _ <<<"$(probe lab1 disk)"
read -r other_net0 _ <<<"$(probe lab1 net)"
read -r other_cpu0 <<<"$(probe lab1 cpu)"
echo "INFO  healthy: disk $disk0 ms, network $net0 ms, $cpu0 processors"

ok=1
others=1
report=
other() {                                    # lab1 must not notice anything
    local now
    read -r now _ <<<"$(probe lab1 "$1")"
    if ! near "$now" "$2" 5 "$3"; then
        others=0
        echo "      lab1 changed too: $1 was $2, and is $now"
    fi
}
check() {                                    # check TEXT GOT WANTED PERCENT ABS
    report="$report $2"
    near "$2" "$3" "$4" "$5" && return
    ok=0
    echo "      $1: $2 instead of $3"
}
result() {
    v fault clear
    if [ "$ok" -eq 1 ]; then pass "$1:$report"; else fail "$1"; fi
    ok=1
    report=
}

for ms in 5 20 80; do
    v fault inject lab2 disk-delay $ms
    read -r now _ <<<"$(probe lab2 disk)"
    # Linux rounds long waits up to the next 8 ms, so allow that at 80 ms.
    check "disk-delay $ms" "$(minus "$now" "$disk0")" $ms 10 \
        $([ $ms = 80 ] && echo 9 || echo 1.1)
    [ $ms = 80 ] && other disk "$other_disk0" 0.3
done
result "disk delays of 5, 20 and 80 ms"

for ms in 100 500 2000; do
    v fault inject lab2 disk-stall $ms
    read -r _ longest count _ <<<"$(probe lab2 disk 11)"
    check "disk-stall $ms" "$longest" $ms 10 25
    [ "$count" -ge 2 ] && [ "$count" -le 4 ] ||
        { [ -n "$loose" ] || { ok=0; echo "      $count stalls in 11 seconds"; }; }
done
result "disks that stand still for 100, 500 and 2000 ms"

for ms in 2 10 50; do
    v fault inject lab2 net-delay $ms
    read -r now _ <<<"$(probe lab2 net)"
    check "net-delay $ms" "$(minus "$now" "$net0")" $ms 10 0.3
    [ $ms = 50 ] && other net "$other_net0" 0.3
done
result "network delays of 2, 10 and 50 ms"

for percent in 0.5 2 8; do
    v fault inject lab2 packet-loss $percent
    read -r _ lost <<<"$(probe lab2 net 20000)"
    # An answer needs two packets. Chance alone changes the result a little.
    want=$(awk -v p=$percent 'BEGIN { q = p / 100; print 100 * (1 - (1-q)*(1-q)) }')
    check "packet-loss $percent" "$lost" "$want" 10 "$(awk -v w="$want" \
        'BEGIN { print 3 * sqrt(w * (100 - w) / 20000) }')"
done
result "0.5%, 2% and 8% lost packets in each direction, so answers"

for percent in 80 50 25; do
    v fault inject lab2 cpu $percent
    read -r now <<<"$(probe lab2 cpu)"
    check "cpu $percent" "$(awk -v n="$now" -v c="$cpu0" 'BEGIN {
        printf "%.1f", 100 * n / c }')" $percent 10 1
    [ $percent = 25 ] && other cpu "$other_cpu0" 0.05
done
result "80%, 50% and 25% of the processors"

if [ "$others" -eq 1 ]; then
    pass "a sick host does not make another one sick"
else
    fail "the other hosts changed too"
fi

# Memory can only be taken when Linux may move it to swap space.
if [ "$(awk '/SwapFree/ { print $2 }' /proc/meminfo)" -gt 200000 ]; then
    ./vmostafa lab exec lab2 build/labprobe use 200 >"$work/use" 2>&1 &
    for _ in $(seq 50); do grep -q ready "$work/use" && break; sleep 0.1; done
    group=/sys/fs/cgroup/vmm-lab/lab2
    before=$(cat $group/memory.current)
    v fault inject lab2 memory severe
    sleep 3
    limit=$(cat $group/memory.high)
    during=$(cat $group/memory.current)
    moved=$(cat $group/memory.swap.current)
    v fault clear
    pkill -f "labprobe use"
    # The limit must be exact, and the host must stay below it. How far below,
    # Linux decides: it often takes more than it has to, down to 53% here.
    check "memory limit" "$(awk -v a="$limit" -v b="$before" 'BEGIN {
        printf "%.0f", 100 * a / b }')" 70 0 2
    left=$(awk -v a="$during" -v b="$before" 'BEGIN {
        printf "%.0f", 100 * a / b }')
    report="$report, in use $left"
    [ "$left" -ge 35 ] && [ "$left" -le 72 ] ||
        { ok=0; echo "      $left% of the memory is still in use"; }
    [ "$moved" -gt 20000000 ] ||
        { ok=0; echo "      only $moved bytes went to the swap space"; }
    result "30% of the memory taken, percent allowed"
else
    echo "INFO  no swap space, so the memory fault was not tested"
fi

# The list of faults has to be right to 100 ms.
sleep 1
probe lab2 disk 5 >"$work/began" &
sleep 2
v fault inject lab2 disk-delay 40 --for 2
wait $!
log=$(tail -n 2 "$VMM_LAB_HOME/faults.log")
start=$(echo "$log" | sed -n 's/.*time_ms": \([0-9]*\), "event": "start".*/\1/p')
end=$(echo "$log" | sed -n 's/.*time_ms": \([0-9]*\), "event": "end".*/\1/p')
read -r _ _ _ seen <"$work/began"
if near "$seen" "${start:-0}" 0 100 && near $((end - start)) 2000 0 100; then
    pass "the list of faults is right: $((seen - start)) ms away, and $((end - start)) ms for a fault of 2 seconds"
else
    echo "$log" >"$work/out"
    fail "the times of a fault (seen at $seen, written $start to $end)"
fi

# --- VMs in the lab ---------------------------------------------------------

ok=1
v lab disk data --size 64M
on lab1 run --name data --mem 64M --kernel build/testos.bin \
    --disk "$VMM_LAB_HOME/disks/data" --cmd "io_verify 32 ${VERIFY_MB:-1500}"
[ "$code" -eq 0 ] || ok=0
at=1
for i in $(seq 9); do
    to=$((at % 3 + 1))
    v fault inject lab$at disk-delay mild    # the VM leaves a sick host
    on lab$at migrate data --to lab$to --pause 1000
    if [ "$code" -ne 0 ]; then
        ./vmostafa --host lab$at log data 2>/dev/null | grep -q "^io_verify" || ok=0
        break
    fi
    v fault clear
    at=$to
done
v fault clear
for _ in $(seq 600); do
    ./vmostafa --host lab$at log data 2>/dev/null | grep -q "^io_verify" && break
    sleep 0.2
done
./vmostafa --host lab$at log data >"$work/out" 2>&1
grep -q " 0 errors, 0 wrong blocks" "$work/out" || ok=0
if [ "$ok" -eq 1 ]; then
    pass "a VM left a sick host $((i - 1 + (code == 0))) times, every block on its disk is correct"
else
    ./vmostafa --host lab$at show data >>"$work/out" 2>&1
    fail "a VM that moves in the lab"
fi

ok=1
on lab2 run --name net --mem 64M
[ "$code" -eq 0 ] || ok=0
for _ in $(seq 20); do
    ./vmostafa lab exec switch ping -c 1 -W 1 10.77.0.12 >"$work/out" 2>&1 && break
done
./vmostafa lab exec switch ping -c 3 -W 1 10.77.0.12 >"$work/out" 2>&1 || ok=0
pkill -KILL -f "vmostafa controller run"          # it is started again by itself
sleep 1
for _ in $(seq 50); do
    on lab2 migrate net --to lab3
    [ "$code" -eq 0 ] && break
    sleep 0.2
done
[ "$code" -eq 0 ] || ok=0
./vmostafa lab exec switch ping -c 3 -W 1 10.77.0.12 >"$work/out" 2>&1 || ok=0
if [ "$ok" -eq 1 ]; then
    pass "VMs answer over the switch, and a killed controller comes back"
else
    fail "the network of the lab"
fi

v lab down
sleep 1
leftovers >"$work/left"
e2fsck -fn "$VMM_LAB_HOME/one.img" >"$work/out" 2>&1
fsck=$?
if [ "$code" -eq 0 ] && [ ! -s "$work/left" ] && [ "$fsck" -eq 0 ]; then
    pass "the lab ends, with all VMs, and leaves nothing behind"
else
    cat "$work/left"
    fail "the end of the lab"
fi

[ "$failed" -eq 0 ] && echo "All milestone 8 tests passed."
exit "$failed"
