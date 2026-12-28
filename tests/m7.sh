#!/bin/bash
# Milestone 7 tests: live migration. Run with: make test
#   MOVES=10       how often each kind of VM moves (default 50)
#   FAULTS=1       how often each failure is tried at each of the 12 points
#                  (default 2, for the full test 25)
#   VERIFY_MB=200  data for each run of the disk test (default 4000)
cd "$(dirname "$0")/.." || exit 1
PATH=$PATH:/usr/sbin:/sbin

[ -f guest/out/bzImage ] || { echo "FAIL  run 'make guest' first"; exit 1; }
mkdir -p build
work=$(mktemp -d "$PWD/build/m7.XXXXXX") || exit 1
. tests/snapshot-lib.sh
. tests/migrate-lib.sh
trap cleanup EXIT
moves=${MOVES:-50}
testos=build/testos.bin

if ! cluster_up; then
    fail "starting a controller and two hosts"
    exit 1
fi

# --- T3.3: VMs that move while they work -----------------------------------

ok=1
at=A
on A run --name count --no-net --kernel $testos --mem 32M --cmd "counter 0 5"
[ "$code" -eq 0 ] || ok=0
for _ in $(seq "$moves"); do
    [ "$ok" -eq 1 ] && { move count || ok=0; }
done
sleep 0.3
# The console moves with the VM, so its new host has everything.
log_of "$at" count >"$work/log"
# The last line may not be complete yet.
total=$(grep -c "^count " "$work/log")
total=$((total - 1))
sed -n 's/^count //p' "$work/log" | head -n "$total" >"$work/got"
for _ in $(seq 50); do                       # the old host cleans up
    [ -z "$(state_on "$(other "$at")" count)" ] && break
    sleep 0.1
done
old=$(state_on "$(other "$at")" count)
seq "$total" | diff - "$work/got" >"$work/difference"
if [ "$ok" -eq 1 ] && [ "$total" -gt "$moves" ] &&
    [ ! -s "$work/difference" ] && [ -z "$old" ]; then
    pass "a counter moved $moves times: 1 to $total, nothing missing or repeated"
else
    head -n 5 "$work/difference"
    fail "a counter does not continue where it was (old copy: ${old:-none})"
fi
on "$at" stop count --force

# A guest that only calculates never gives its CPU back by itself.
ok=1
at=A
on A run --name burn --no-net --kernel $testos --mem 32M --cmd "cpu_burn 100000"
[ "$code" -eq 0 ] || ok=0
for _ in 1 2 3; do
    [ "$ok" -eq 1 ] && { move burn || ok=0; }
done
if [ "$ok" -eq 1 ]; then
    pass "a VM that only calculates can move, too"
else
    fail "moving a VM that only calculates"
fi
on "$at" stop burn --force

reports() { log_of "$at" memory | grep -c "^memcheck: .* checked"; }
ok=1
at=A
on A run --name memory --no-net --kernel $testos --mem 128M \
    --cmd "memcheck 64 ${MEMORY_RATE:-200} 0"
[ "$code" -eq 0 ] && wait_log A memory "memcheck: 1 s" || ok=0
for _ in $(seq "$moves"); do
    [ "$ok" -eq 1 ] && { move memory --pause 1000 || ok=0; }
done
last=$(reports)
for _ in $(seq 600); do
    [ "$ok" -eq 1 ] && [ "$(reports)" -le $((last + 1)) ] && sleep 0.1
done
[ "$(reports)" -gt $((last + 1)) ] || ok=0
log_of "$at" memory >"$work/log"
if [ "$ok" -eq 1 ] && ! grep -q WRONG "$work/log"; then
    pass "memory that changes all the time, moved $moves times: $(tail -n 1 "$work/log" | sed 's/.* s, //')"
else
    fail "the memory after moving"
fi
on "$at" stop memory --force

ok=1
moved=0
seed=1
truncate -s 64M "$work/verify.img"
while [ "$ok" -eq 1 ] && [ "$moved" -lt "$moves" ]; do
    at=A
    on A run --name disk$seed --no-net --kernel $testos \
        --disk "$work/verify.img" --cmd "io_verify 32 ${VERIFY_MB:-4000} $seed"
    [ "$code" -eq 0 ] || ok=0
    while [ "$ok" -eq 1 ] && [ "$moved" -lt "$moves" ]; do
        if move disk$seed --pause 1000; then
            moved=$((moved + 1))
        else
            # It may have finished just before it could move.
            log_of "$at" disk$seed | grep -q "^io_verify" || ok=0
            break
        fi
    done
    wait_log "$at" disk$seed "wrong blocks" || ok=0
    log_of "$at" disk$seed | grep -q " 0 errors, 0 wrong blocks" || ok=0
    seed=$((seed + 1))
done
if [ "$ok" -eq 1 ]; then
    pass "a disk under heavy load, moved $moves times, every block correct"
else
    fail "the disk after moving"
fi

mkdir "$work/files"
cat >"$work/files/work.sh" <<'X'
dmesg -c >/dev/null
i=0
while :; do
    i=$((i + 1))
    f=/disk/f$((i % 8))
    dd if=/dev/urandom of=/tmp/x bs=64k count=16 2>/dev/null
    cp /tmp/x $f && sync && echo 3 >/proc/sys/vm/drop_caches
    if cmp /tmp/x $f; then echo "round $i ok"; else echo "round $i BAD"; fi
    dmesg -c | grep -E 'BUG:|WARNING: CPU|Call Trace:|Oops|stall|I/O error'
done
X
truncate -s 64M "$work/linux.img"
mkfs.ext4 -q -F -d "$work/files" "$work/linux.img"
ok=1
at=A
on A run --name linux --no-net --disk "$work/linux.img" \
    --cmd "vmm.run=/disk/work.sh"
[ "$code" -eq 0 ] && wait_log A linux "round 1 ok" || ok=0
for i in $(seq "$moves"); do
    [ "$ok" -eq 1 ] && { move linux --pause 1000 || ok=0; }
done
rounds=$(log_of "$at" linux | grep -c "^round")
wait_log "$at" linux "round $((rounds + 2)) ok" || ok=0
log_of "$at" linux >"$work/log"
on "$at" stop linux
[ "$code" -eq 0 ] && ! grep -q "by force" "$work/out" || ok=0
grep -E 'BAD|BUG:|WARNING: CPU|Call Trace|Oops|stall|I/O error' "$work/log" && ok=0
e2fsck -fn "$work/linux.img" >"$work/out" 2>&1 || ok=0
if [ "$ok" -eq 1 ]; then
    pass "Linux with a file system, moved $moves times, healthy"
else
    fail "Linux after moving"
fi

# --- T3.6: memory that changes too fast ------------------------------------

# mb_checked HOST: so many megabytes has the program changed until now
mb_checked() {
    log_of "$1" fast | sed -n 's/^memcheck: .* s, \([0-9]*\) MB.*/\1/p' | tail -n 1
}
speed() {                                # in the last seconds, on host $1
    local a
    a=$(mb_checked "$1")
    sleep 4
    echo $((($(mb_checked "$1") - a) / 4))
}
ok=1
on A run --name fast --no-net --kernel $testos --mem 64M \
    --cmd "memcheck 32 100000 0"
wait_log A fast "memcheck: 2 s" || ok=0
before=$(speed A)
on A migrate fast --to B --speed "${SLOW_SPEED:-60}"
if [ "$code" -eq 0 ]; then
    text="was slowed down until it could move"
    where=B
else
    text="could not move, and stayed"
    where=A
    grep -q "faster than it can be sent" "$work/out" || ok=0
fi
[ "$(state_on $where fast)" = running ] || ok=0
sleep 1
after=$(speed $where)
[ "$after" -gt $((before / 2)) ] || ok=0
if [ $where = A ]; then
    on A migrate fast --to B --speed "${SLOW_SPEED:-60}" --pause 5000
    [ "$code" -eq 0 ] || ok=0
    text="$text. With a longer pause, it moved"
fi
sleep 1
log_of B fast | grep -q WRONG && ok=0
if [ "$ok" -eq 1 ]; then
    pass "a VM that changes $before MB/s $text. Afterwards: $after MB/s"
else
    fail "memory that changes too fast ($before MB/s before, $after after)"
fi
on B stop fast --force

# This one needs only a small part of the processor to change its memory faster
# than the network is. So it is slow only if it is slower than itself.
ok=1
on A run --name steady --no-net --kernel $testos --mem 64M --cmd "memcheck 20 10 0"
[ "$code" -eq 0 ] && wait_log A steady "memcheck: 3 s" || ok=0
start=$SECONDS
on A migrate steady --to B --speed 7
[ "$code" -eq 0 ] || ok=0
took=$((SECONDS - start))
sleep 2
log_of B steady | grep -q WRONG && ok=0
[ "$(state_on B steady)" = running ] || ok=0
if [ "$ok" -eq 1 ]; then
    pass "a VM that is not busy, but changes memory faster than the network, moved in $took s"
else
    fail "a VM that is not busy, but changes memory faster than the network ($took s)"
fi
on B stop steady --force
on A stop steady --force

# --- Commands --------------------------------------------------------------

ok=1
at=A
on A run --name idle --no-net --kernel $testos --mem 512M --cmd "memcheck 400 50 0"
wait_log A idle "memcheck: 1 s"
A migrate idle --to B --speed 20 >"$work/first" 2>&1 &
first=$!
sleep 2
[ "$(state_on A idle)" = migrating ] || ok=0
[ "$(state_on B idle)" = arriving ] || ok=0
for command in "pause idle" "stop idle" "snapshot idle $work/x.snap" \
    "migrate idle --to B"; do
    on A $command
    [ "$code" -eq 1 ] || { ok=0; echo "      not refused: $command"; }
done
on B resume idle
[ "$code" -eq 1 ] || ok=0
on A migrate idle --cancel
[ "$code" -eq 0 ] || ok=0
wait "$first" && ok=0
grep -q "cancelled on request" "$work/first" || ok=0
[ "$(state_on A idle)" = running ] || ok=0
if [ "$ok" -eq 1 ]; then
    pass "a migration can be watched and cancelled"
else
    fail "watching and cancelling a migration"
fi
on A pause idle
at=A
ok=1
move idle || ok=0
[ "$(state_on B idle)" = paused ] || ok=0
on B resume idle
lines=$(log_of B idle | wc -l)
sleep 3
[ "$(log_of B idle | wc -l)" -gt "$lines" ] || ok=0
if [ "$ok" -eq 1 ]; then
    pass "a paused VM moves, and stays paused"
else
    fail "moving a paused VM"
fi

# --- T3.5: hosts that do not fit -------------------------------------------

. tests/migrate-refuse.sh

# --- T3.5: something fails at the worst moment -----------------------------

. tests/migrate-faults.sh

# --- The network -----------------------------------------------------------

bash tests/own-network.sh bash tests/migrate-net.sh || failed=1

[ "$failed" -eq 0 ] && echo "All milestone 7 tests passed."
exit "$failed"
