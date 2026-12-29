#!/bin/bash
# Milestone 9 tests: rules and automatic moves, in the fault lab. Run with:
# make test-lab. It needs root rights, and a lab that is not running. Your own
# lab, in ~/.local/share/vmm-lab, is not touched.
#   EPISODES=30   how often each kind of severe fault is tried (default 3)
#   HEALTHY=86400 seconds without any fault, in which nothing may move
#                 (default 120)
#   FAULTS="cpu"  only some kinds (default: disk-delay disk-stall net-delay
#                 packet-loss cpu memory)
#   LOOSE=1       for slow machines: accept longer times
cd "$(dirname "$0")/.." || exit 1
PATH=$PATH:/usr/sbin:/sbin
if [ "$(id -u)" -ne 0 ]; then
    exec sudo --preserve-env=EPISODES,HEALTHY,FAULTS,LOOSE bash "$0"
fi
if [ -e /sys/fs/cgroup/vmm-lab ]; then
    echo "FAIL  a lab is running. First: ./vmostafa lab down"
    exit 1
fi
work=$(mktemp -d "$PWD/build/m9.XXXXXX") || exit 1
export VMM_LAB_HOME=$work/lab
trap './vmostafa lab down --force >/dev/null 2>&1; rm -rf "${work:?}"' EXIT
episodes=${EPISODES:-3}
healthy=${HEALTHY:-120}
view=lab1                                    # we ask here, never the sick host
faults=" ${FAULTS:-disk-delay disk-stall net-delay packet-loss cpu memory} "
loose=${LOOSE:-}
failed=0
log=$VMM_LAB_HOME/controller/events.log
pass() { echo "PASS  $1"; }
fail() {
    echo "FAIL  $1"
    [ -s "$work/out" ] && tail -n 20 "$work/out" | sed 's/^/      /'
    ./vmostafa --host $view watch --once 2>/dev/null | tail -n 12 | sed 's/^/      /'
    failed=1
}
v() { ./vmostafa "$@" >"$work/out" 2>&1 </dev/null; code=$?; }
on() { ./vmostafa --host "$@" >"$work/out" 2>&1 </dev/null; code=$?; }
# How many events of this kind came after line FROM? count FROM TYPE [HOST]
count() {
    tail -n +$(($1 + 1)) "$log" |
        grep -c "\"type\": \"$2\", \"host\": \"${3:-}"
}
lines() { wc -l <"$log"; }
where() {                                    # where VM: the host that has it
    ./vmostafa --host $view hosts 2>/dev/null |
        awk -v vm="$1" '{ for (i = 5; i <= NF; i++) { sub(",", "", $i)
            if ($i == vm) print $1 } }'
}
emptiest() {                                 # the host with the fewest VMs
    ./vmostafa --host $view hosts 2>/dev/null |
        awk '/online/ { print NF, $1 }' | sort -n | awk 'NR == 1 { print $2 }'
}
# until SECONDS COMMAND...
until_ok() {
    local end=$((SECONDS + $1))
    shift
    while [ $SECONDS -lt $end ]; do
        "$@" && return 0
        sleep 0.3
    done
    return 1
}
all_fine() {
    [ "$(./vmostafa --host $view hosts 2>/dev/null | grep -c 'online *healthy')" -eq 3 ]
}
number() { sed -n "s/.*\"$1\": \([0-9]*\).*/\1/p"; }

# --- Six VMs with a normal load ---------------------------------------------

mkdir -p "$VMM_LAB_HOME/controller" "$work/files"
# So that the next test does not have to wait for ten minutes.
echo '{"stay_s": 1, "settle_s": 10'"${loose:+, \"wait_pm\": 600, \"net_us\": 6000, \"disk_us\": 20000, \"stall_us\": 700000}"'}' \
    | sed 's/}}/}/' >"$VMM_LAB_HOME/controller/limits.json"
# It reads from its disk, and talks over the network, a few times per second.
cat >"$work/files/load.sh" <<'X'
ping 10.77.0.1 >/dev/null &
(while :; do ping -c 1 -W 1 10.77.0.1 >/dev/null; sleep 0.2; done) &
i=0
while :; do
    i=$(((i * 5 + 1) % 4096))
    dd if=/dev/vda of=/dev/null bs=4k count=1 skip=$i iflag=direct 2>/dev/null
    sleep 0.1
done
X
[ -n "${SUDO_UID:-}" ] && chown -R "$SUDO_UID:$SUDO_GID" "$work"
v lab up
[ "$code" -eq 0 ] || { fail "starting the lab"; exit 1; }
ok=1
vms="a b c d e f"
[ -n "$loose" ] && vms="a b c d"
i=0
for vm in $vms; do
    truncate -s 32M "$work/$vm.img"
    mkfs.ext4 -q -F -d "$work/files" "$work/$vm.img"
    [ -n "${SUDO_UID:-}" ] && chown "$SUDO_UID" "$work/$vm.img"
    v lab disk $vm --image "$work/$vm.img"
    [ "$code" -eq 0 ] || ok=0
    on lab$((i % 3 + 1)) run --name $vm --mem 128M \
        --disk "$VMM_LAB_HOME/disks/$vm" --cmd "vmm.run=/disk/load.sh"
    [ "$code" -eq 0 ] || ok=0
    i=$((i + 1))
done
busy() {                                     # do all of them have work?
    for h in 1 2 3; do ./vmostafa --host $view why lab$h --raw 2>/dev/null; done |
        awk -v want="$(echo $vms | wc -w)" '/^V/ && $10 >= 1 && $14 >= 2 { n++ }
            END { exit !(n == want) }'
}
until_ok 180 busy || ok=0
sleep 5                                      # starting is hard work, too
for h in 1 2 3; do v --host $view clear lab$h; done
until_ok 60 all_fine || ok=0
./vmostafa --host $view hosts >"$work/out" 2>&1
if [ "$ok" -eq 1 ]; then
    pass "three healthy hosts with $(echo $vms | wc -w) working VMs"
else
    fail "a healthy lab with working VMs"
    exit 1
fi

# --- T4.3: are the measurements right? ---------------------------------------

ok=1
on lab2 run --name part --no-net --mem 32M --kernel build/testos.bin \
    --cpu 40 --cmd "cpu_burn 1000000"
sleep 4
status() { ./vmostafa --host lab2 show part --json 2>/dev/null | tr -d '\n'; }
cpu0=$(status | number cpu_ms)
time0=$(date +%s%3N)
sum=0
for _ in 1 2 3 4 5; do
    sleep 1.6
    run=$(./vmostafa --host $view why lab2 --raw | awk '$1 == "V" && $3 == "part" { print $7 }')
    sum=$((sum + ${run:-0}))
done
cpu1=$(status | number cpu_ms)
time1=$(date +%s%3N)
truth=$(((cpu1 - cpu0) * 1000 / (time1 - time0)))
seen=$((sum / 5))
off=$(((seen - truth) * 100 / (truth ? truth : 1)))
[ "${off#-}" -le $((5 + ${loose:-0} * 15)) ] || ok=0
# How much does it cost to know all this?
pid=$(for p in $(cat /sys/fs/cgroup/vmm-lab/lab2/cgroup.procs); do
    grep -qz '^host$' "/proc/$p/cmdline" 2>/dev/null &&
        [ "$(ls "/proc/$p/task" | wc -l)" -gt 1 ] && echo "$p"; done | head -n 1)
ticks() { awk '{ print $14 + $15 }' "/proc/$pid/stat"; }
t0=$(ticks)
sleep 10
t1=$(ticks)
cost=$(awk -v t=$((t1 - t0)) -v hz="$(getconf CLK_TCK)" \
    'BEGIN { printf "%.2f", t * 100 / hz / 10 }')
missed=$(./vmostafa --host $view why lab2 --raw | awk '$1 == "H" { print $14 / 10 }')
awk -v c="$cost" -v m="$missed" -v l="${loose:-0}" \
    'BEGIN { exit !(c <= 2 + l * 18 && m <= 1 + l * 9) }' || ok=0
on lab2 stop part --force
on lab2 delete part --yes
if [ "$ok" -eq 1 ]; then
    pass "a VM uses $((truth / 10)).$((truth % 10))% of a processor, measured: $((seen / 10)).$((seen % 10))%. Cost: $cost% of a processor, $missed% of the samples missed"
else
    fail "the measurements: $seen instead of $truth per mille, cost $cost%, missed $missed%"
fi

# --- T4.5: nothing moves without a reason -------------------------------------

v --host $view mode auto
[ "$code" -eq 0 ] || fail "the automatic mode"
until_ok 60 all_fine
from=$(lines)
sleep "$healthy"
if [ "$(count "$from" move)" -eq 0 ] && [ "$(count "$from" marked)" -eq 0 ]; then
    pass "$healthy seconds without a fault, and nothing moved"
else
    fail "something moved without a reason"
fi

# A VM that changes a lot of memory fills the network when it moves. That must
# not look like a sick host.
from=$(lines)
at=$(emptiest)
[ "$at" = lab1 ] && to=lab2 || to=lab1
on "$at" run --name big --no-net --mem 512M --kernel build/testos.bin \
    --cmd "memcheck 460 100 0"
sleep $((5 + ${loose:-0} * 20))
start=$SECONDS
on "$at" migrate big --to "$to" --at-most 5000
moved=$code
cp "$work/out" "$work/move"
took=$((SECONDS - start))
sleep 15
if [ "$moved" -eq 0 ] && [ "$(count "$from" move)" -eq 0 ] &&
    [ "$(count "$from" marked)" -eq 0 ]; then
    pass "a busy VM moved by hand in $took s, and no host looked sick"
else
    cat "$work/move"
    fail "moving a busy VM by hand (exit code $moved)"
fi
at=$(where big)
on "${at:-lab1}" stop big --force
on "${at:-lab1}" delete big --yes
for h in 1 2 3; do v --host $view clear lab$h; done
v --host $view mode auto

# --- T4.4: severe faults, and VMs that leave by themselves --------------------

: >"$work/delays"
: >"$work/pauses"
wrong=0
tried=0
declare -A seen_of
episode() {                                  # episode FAULT VM
    local fault=$1 vm=$2 host from start seen
    host=$(where "$vm")
    [ "$host" = lab1 ] && view=lab2 || view=lab1
    until_ok 60 all_fine
    from=$(lines)
    tried=$((tried + 1))
    v fault inject "$host" "$fault" severe
    start=$(tail -n 1 "$VMM_LAB_HOME/faults.log" | number time_ms)
    recognised() { [ "$(count "$from" marked "$host")" -ge 1 ]; }
    # Swapping is so slow on a slow machine that it would take forever.
    away() {
        [ -n "$loose" ] && [ "$fault" = memory ] && return
        [ -n "$(where "$vm")" ] && [ "$(where "$vm")" != "$host" ]
    }
    if until_ok 40 recognised; then
        seen=$(tail -n +$((from + 1)) "$log" |
            grep "\"type\": \"marked\", \"host\": \"$host\"" | head -n 1 |
            number time_ms)
        echo $((seen - start)) >>"$work/delays"
        seen_of[$fault]="${seen_of[$fault]:-} $(((seen - start + 500) / 1000))"
        until_ok 240 away || { wrong=$((wrong + 1)); echo "      $fault: $vm did not leave $host"; }
    else
        seen_of[$fault]="${seen_of[$fault]:-} -"
        ./vmostafa --host $view why "$host" | sed 's/^/      /'
    fi
    for h in lab1 lab2 lab3; do
        [ "$h" = "$host" ] || [ "$(count "$from" marked $h)" -eq 0 ] ||
            { wrong=$((wrong + 1)); echo "      $fault on $host: $h was blamed"; }
    done
    v fault clear
    sleep 12                                 # until all moves are judged
    v --host $view clear "$host"
    v --host $view mode auto                  # also if it has stopped
}
for _ in $(seq "$episodes"); do
    for fault in disk-delay disk-stall net-delay packet-loss; do
        [[ $faults == *" $fault "* ]] && episode $fault a
    done
    # Processors matter only for VMs that need them.
    if [[ $faults == *" cpu "* ]]; then
    host=$(where a)
    for vm in x y; do
        on "$host" run --name $vm --no-net --mem 32M \
            --kernel build/testos.bin --cmd "cpu_burn 1000000"
    done
    sleep 3
    episode cpu x
    for vm in x y; do
        at=$(where $vm)
        on "${at:-lab1}" stop $vm --force
        on "${at:-lab1}" delete $vm --yes
    done
    fi
    # Memory can only be taken when Linux may move it to swap space.
    if [[ $faults != *" memory "* ]]; then
        :
    elif [ "$(awk '/SwapFree/ { print $2 }' /proc/meminfo)" -gt 300000 ]; then
        # It must be memory that somebody needs. Next to idle VMs, Linux would
        # take theirs, and nobody would suffer.
        on "$(emptiest)" run --name m --no-net --mem 512M \
            --kernel build/testos.bin --cmd "memcheck 460 100 0"
        sleep $((10 + ${loose:-0} * 15))
        episode memory m
        at=$(where m)
        on "${at:-lab1}" stop m --force
        on "${at:-lab1}" delete m --yes
    else
        echo "INFO  no swap space, so the memory fault was not tested"
    fi
done
for fault in "${!seen_of[@]}"; do
    echo "INFO  $fault: recognised after${seen_of[$fault]} s"
done
right=$(wc -l <"$work/delays")
# "Half of them" says little about one or two.
most=$((10000 + ${loose:-0} * 10000))
[ "$tried" -ge 4 ] || most=20000
half=$(sort -n "$work/delays" | awk '{ v[NR] = $1 } END { print v[int((NR + 1) / 2)] }')
if [ "$wrong" -eq 0 ] && [ $((right * 100)) -ge $((tried * 90)) ] &&
    [ "${half:-99999}" -le "$most" ]; then
    pass "$right of $tried severe faults recognised, half of them within $((half / 1000)).$((half / 100 % 10)) s. The VMs left by themselves"
else
    fail "recognising sick hosts: $right of $tried, half within ${half:-?} ms, $wrong other problems"
fi

# --- T4.6: when nothing should move -------------------------------------------

until_ok 60 all_fine
from=$(lines)
v fault inject all disk-delay severe
shared() { [ "$(tail -n +$((from + 1)) "$log" | grep -c 'shared problem')" -ge 2 ]; }
until_ok 40 shared
got=$?
sleep 5
if [ $got -eq 0 ] && [ "$(count "$from" move)" -eq 0 ]; then
    pass "all hosts have the same problem, so nothing moves"
else
    fail "a problem of all hosts"
fi
v fault clear
sleep 8
for h in 1 2 3; do v --host $view clear lab$h; done
v --host $view mode auto
until_ok 60 all_fine

from=$(lines)
host=$(where b)
on "$host" run --name tight --no-net --mem 32M --kernel build/testos.bin \
    --cpu 10 --cmd "cpu_burn 1000000"
problem() { tail -n +$((from + 1)) "$log" | grep -q "VM problem.*tight"; }
until_ok 40 problem
got=$?
sleep 3
moves=$(count "$from" move)
on "$host" limit tight 100
limit=$code
sleep 4
run=$(./vmostafa --host $view why "$host" --raw | awk '$1 == "V" && $3 == "tight" { print $7 }')
on "$host" stop tight --force
on "$host" delete tight --yes
if [ $got -eq 0 ] && [ "$moves" -eq 0 ] && [ $limit -eq 0 ] &&
    [ "${run:-0}" -gt $((800 - ${loose:-0} * 400)) ]; then
    pass "a VM that is too small is reported, not moved. A new limit works at once"
else
    fail "a VM problem (seen: $got, moves: $moves, limit: $limit, then $run)"
fi

# --- The measuring process may die, too ---------------------------------------

pkill -KILL -f "vmostafa host run --name lab3"
sleep 2
measures() { v --host $view why lab3 --raw; grep -q "^H 2 " "$work/out"; }
if until_ok 30 measures && until_ok 60 all_fine; then
    pass "a killed service of a host comes back, and measures again"
else
    fail "a host whose service was killed"
fi

v --host $view mode off                       # nothing moves any more
idle() { ! for h in 1 2 3; do ./vmostafa --host $view why lab$h; done | grep -q moving; }
until_ok 60 idle
ok=1
for vm in $vms; do
    at=$(where "$vm")
    ./vmostafa --host "${at:-lab1}" show "$vm" >"$work/out" 2>&1
    grep -q running "$work/out" || { ok=0; echo "      $vm does not run:"; tail -n 3 "$work/out"; }
    ./vmostafa --host "${at:-lab1}" log "$vm" 2>/dev/null |
        grep -iE "I/O error|panic|corrupt" && ok=0
done
v lab down
if [ "$ok" -eq 1 ] && [ "$code" -eq 0 ]; then
    pass "after all that, every VM still runs, without a disk error"
else
    fail "VMs after many moves"
fi

[ "$failed" -eq 0 ] && echo "All milestone 9 tests passed."
exit "$failed"
