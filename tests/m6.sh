#!/bin/bash
# Milestone 6 tests: snapshots. Run with: make test
#   CYCLES=10      how often each kind of VM is saved and restored (default 50)
#   VERIFY_MB=200  data for each run of the disk test (default 4000)
#   DAMAGED=100    damaged files (default 500)
#   HOSTILE=100    files from an attacker, with correct checksums (default 500)
cd "$(dirname "$0")/.." || exit 1
PATH=$PATH:/usr/sbin:/sbin

[ -f guest/out/bzImage ] || { echo "FAIL  run 'make guest' first"; exit 1; }
mkdir -p build
work=$(mktemp -d "$PWD/build/m6.XXXXXX") || exit 1
export VMM_HOME=$work/vms
. tests/snapshot-lib.sh
trap cleanup EXIT
cycles=${CYCLES:-50}
damaged=${DAMAGED:-500}
hostile=${HOSTILE:-500}

# --- T3.1: save and restore, again and again -------------------------------

ok=1
v run --name count --no-net --kernel build/testos.bin --mem 32M \
    --cmd "counter 0 10"
[ "$code" -eq 0 ] || ok=0
for _ in $(seq "$cycles"); do
    [ "$ok" -eq 1 ] && { cycle count || ok=0; }
done
sleep 0.5
./vmostafa stop count --force >/dev/null
./vmostafa log count | sed -n 's/^count //p' >"$work/got"
total=$(wc -l <"$work/got")
if [ "$ok" -eq 1 ] && [ "$total" -gt "$cycles" ] &&
    seq "$total" | cmp -s - "$work/got"; then
    pass "a counter, saved and restored $cycles times: 1 to $total, nothing missing or repeated"
else
    fail "a counter does not continue where it was"
fi

reports() { ./vmostafa log memory | grep -c "^memcheck: .* checked"; }
ok=1
v run --name memory --no-net --kernel build/testos.bin --mem 128M \
    --cmd "memcheck 64 ${MEMORY_RATE:-400} 0"
[ "$code" -eq 0 ] && wait_for memory "memcheck: 1 s" || ok=0
for _ in $(seq "$cycles"); do
    [ "$ok" -eq 1 ] && { cycle memory || ok=0; }
done
last=$(reports)
for _ in $(seq 600); do                  # it still works after the last one
    [ "$ok" -eq 1 ] && [ "$(reports)" -le $((last + 1)) ] && sleep 0.1
done
[ "$(reports)" -gt $((last + 1)) ] || ok=0
./vmostafa stop memory --force >/dev/null
./vmostafa log memory >"$work/log"
if [ "$ok" -eq 1 ] && ! grep -q "WRONG" "$work/log"; then
    pass "memory, saved and restored $cycles times: $(tail -n 1 "$work/log" | sed 's/.* s, //')"
else
    fail "the memory after a restore"
fi

ok=1
saved=0
seed=1
truncate -s 64M "$work/verify.img"
while [ "$ok" -eq 1 ] && [ "$saved" -lt "$cycles" ]; do
    v run --name disk --no-net --kernel build/testos.bin \
        --disk "$work/verify.img" --cmd "io_verify 32 ${VERIFY_MB:-4000} $seed"
    [ "$code" -eq 0 ] || ok=0
    while [ "$ok" -eq 1 ] && [ "$saved" -lt "$cycles" ]; do
        if cycle disk; then
            saved=$((saved + 1))
        else
            # It may have finished just before we wanted to save it.
            ./vmostafa log disk | grep -q "^io_verify" || ok=0
            break
        fi
    done
    wait_for disk "wrong blocks" || ok=0
    ./vmostafa log disk | grep -q " 0 errors, 0 wrong blocks" || ok=0
    ./vmostafa stop disk --force >/dev/null 2>&1
    [ "$ok" -eq 1 ] && ./vmostafa delete disk --yes >/dev/null
    seed=$((seed + 1))
done
if [ "$ok" -eq 1 ]; then
    pass "a disk under heavy load, saved and restored $cycles times, every block correct"
else
    fail "the disk after a restore"
fi

# Linux writes files, checks them, and has to stay healthy.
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
v run --name linux --no-net --disk "$work/linux.img" \
    --cmd "vmm.run=/disk/work.sh"
[ "$code" -eq 0 ] && wait_for linux "round 1 ok" || ok=0
for i in $(seq "$cycles"); do
    [ "$ok" -eq 1 ] && { cycle linux || ok=0; }
    # Let it do something now and then, or it only gets saved.
    [ $((i % 5)) -eq 0 ] && sleep 1
done
rounds=$(./vmostafa log linux | grep -c "^round")
wait_for linux "round $((rounds + 2)) ok" || ok=0
v stop linux
[ "$code" -eq 0 ] && ! grep -q "by force" "$work/out" || ok=0
./vmostafa log linux >"$work/log"
grep -E 'BAD|BUG:|WARNING: CPU|Call Trace|Oops|stall|I/O error' "$work/log" && ok=0
e2fsck -fn "$work/linux.img" >"$work/out" 2>&1 || ok=0
if [ "$ok" -eq 1 ]; then
    pass "Linux with a file system, saved and restored $cycles times, healthy"
else
    fail "Linux after a restore"
fi

# --- Snapshots with copies of the disks ------------------------------------

cat >"$work/files/work.sh" <<'X'
i=0
while :; do
    i=$((i + 1))
    echo $i >>/disk/list
    sync
    echo "line $i"
    sleep 0.2
done
X
truncate -s 64M "$work/web.img"
mkfs.ext4 -q -F -d "$work/files" "$work/web.img"
ok=1
v run --name web --no-net --disk "$work/web.img" --cmd "vmm.run=/disk/work.sh"
wait_for web "line 5" || ok=0
v snapshot web "$work/web.snap"
[ "$code" -eq 0 ] && [ -s "$work/web.snap" ] &&
    [ -s "$work/web.snap.disk1" ] || ok=0
at=$(./vmostafa log web | grep -c "^line")
wait_for web "line $((at + 3))" || ok=0          # it goes on
v restore "$work/web.snap" --name copy
[ "$code" -eq 0 ] || ok=0
wait_for copy "line $((at + 2))" || ok=0
v stop web
v stop copy
for disk in web.img copy-disk1.img; do
    e2fsck -fn "$work/$disk" >>"$work/out" 2>&1 || ok=0
    debugfs -R "cat /list" "$work/$disk" 2>/dev/null >"$work/list"
    seq "$(wc -l <"$work/list")" | cmp - "$work/list" >>"$work/out" 2>&1 || ok=0
    [ "$(wc -l <"$work/list")" -gt "$at" ] || ok=0
done
if [ "$ok" -eq 1 ]; then
    pass "a VM and its restored copy go on separately, both disks are correct"
else
    fail "a snapshot with copies of the disks"
fi

wrong 1 snapshot web "$work/x.snap"              # it is not running
v start web
wrong 4 snapshot web "$work/web.snap"            # never replace a file
wrong 1 snapshot web /nowhere/web.snap
wrong 2 snapshot web
wrong 2 snapshot web a b
wrong 2 snapshot web a --what
wrong 3 snapshot nobody "$work/x.snap"
wrong 4 restore "$work/web.snap"                 # web is running
wrong 4 restore "$work/web.snap" --name copy     # copy exists
v delete copy --yes
wrong 4 restore "$work/web.snap" --name copy     # its disk still exists
wrong 2 restore
wrong 2 restore "$work/web.snap" --name "a b"
wrong 1 restore "$work/none.snap"
wrong 1 restore "$work/web.img"
wrong 1 restore "$work"
[ -e "$work/x.snap" ] && all_refused=0
ls "$work"/*.new >/dev/null 2>&1 && all_refused=0
if [ "$all_refused" -eq 1 ]; then
    pass "wrong requests are refused, and existing files are never replaced"
else
    fail "requests that must be refused"
fi
v stop web

# A changed copy, and a changed original
ok=1
cp "$work/web.snap.disk1" "$work/keep"
printf X | dd of="$work/web.snap.disk1" bs=1 seek=5000000 conv=notrunc \
    2>/dev/null
v restore "$work/web.snap" --name other
[ "$code" -eq 1 ] && grep -q "damaged or was changed" "$work/out" &&
    [ ! -e "$work/other-disk1.img" ] && [ ! -e "$VMM_HOME/other" ] || ok=0
cp "$work/keep" "$work/web.snap.disk1"
v start web
sleep 1
v snapshot web "$work/stopped.snap" --stop
[ "$code" -eq 0 ] && [ "$(state web)" = stopped ] &&
    [ ! -e "$work/stopped.snap.disk1" ] || ok=0
cp --preserve=all "$work/web.img" "$work/keep"
printf X | dd of="$work/web.img" bs=1 seek=5000000 conv=notrunc 2>/dev/null
v restore "$work/stopped.snap"
[ "$code" -eq 1 ] && grep -q "was changed" "$work/out" &&
    [ -d "$VMM_HOME/web" ] || ok=0
cp --preserve=all "$work/keep" "$work/web.img"
v restore "$work/stopped.snap"
[ "$code" -eq 0 ] && [ "$(state web)" = running ] || ok=0
if [ "$ok" -eq 1 ]; then
    pass "a restore is refused when a disk was changed"
else
    fail "disks that were changed"
fi
./vmostafa stop web --force >/dev/null

# A paused VM stays paused, and goes on afterwards.
ok=1
v run --name rest --no-net --kernel build/testos.bin --cmd "counter 0 20"
wait_for rest "count 5" || ok=0
v pause rest
v snapshot rest "$work/rest.snap"
[ "$code" -eq 0 ] && [ "$(state rest)" = paused ] || ok=0
before=$(./vmostafa log rest | grep -c '^count')
v resume rest
wait_for rest "count $((before + 5))" || ok=0
v restore "$work/rest.snap" --name again
wait_for again "count $((before + 5))" || ok=0
./vmostafa log again | sed -n 's/^count //p' >"$work/got"
[ "$(head -n 1 "$work/got")" = $((before + 1)) ] || ok=0
if [ "$ok" -eq 1 ]; then
    pass "a paused VM can be saved, and stays paused"
else
    fail "a snapshot of a paused VM"
fi
./vmostafa stop rest --force >/dev/null
./vmostafa stop again --force >/dev/null

# --- T3.2: damaged and hostile files ---------------------------------------

truncate -s 8M "$work/small.img"
v run --name small --no-net --kernel build/testos.bin --mem 16M \
    --disk "$work/small.img" --cmd "counter 0 20"
wait_for small "count 3"
v snapshot small "$work/small.snap" --stop
ok=1
for seed in $(seq "$damaged"); do
    build/damage "$work/small.snap" "$work/bad.snap" "$seed" >"$work/what"
    timeout 20 ./vmostafa-run --restore "$work/bad.snap" --disk "$work/small.img" \
        >"$work/out" 2>&1 </dev/null
    if [ $? -ne 1 ] || ! grep -q "cannot restore" "$work/out" ||
        grep -qE "^count|guest (stopped|finished)" "$work/out"; then
        echo "      seed $seed: $(cat "$work/what")"
        ok=0
        break
    fi
done
# The same command has to work with the good file, or this proves nothing.
timeout 2 ./vmostafa-run --restore "$work/small.snap" --disk "$work/small.img" \
    >"$work/good" 2>&1 </dev/null
grep -q "^count" "$work/good" || ok=0
if [ "$ok" -eq 1 ]; then
    pass "$damaged damaged files, all refused before the guest runs"
else
    fail "a damaged file was not refused"
fi

if HOSTILE_RUNS=$hostile bash tests/hostile.sh "$work/small.snap" \
    "$work/small.img" >"$work/out" 2>&1; then
    pass "$(tail -n 1 "$work/out")"
else
    fail "a hostile file"
fi

# --- The network -----------------------------------------------------------

bash tests/own-network.sh bash tests/snapshot-net.sh || failed=1

[ "$failed" -eq 0 ] && echo "All milestone 6 tests passed."
exit "$failed"
