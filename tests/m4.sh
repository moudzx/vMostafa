#!/bin/bash
# Milestone 4 tests: the virtual disk. Run with: make test
#   VERIFY_MB=100000  data for the integrity test (default 4000)
#   KILLS=20          times the hypervisor is killed while writing (default 200)
#   CRASHES=5         the same with Linux and a file system (default 20)
#   SEEDS=5           runs of the hostile driver (default 40)
cd "$(dirname "$0")/.." || exit 1
PATH=$PATH:/usr/sbin:/sbin

testos=build/testos.bin
kernel=guest/out/bzImage
initrd=guest/out/initramfs.cpio.gz
verify_mb=${VERIFY_MB:-4000}
kills=${KILLS:-200}
crashes=${CRASHES:-20}
seeds=${SEEDS:-40}

for tool in mkfs.ext4 e2fsck debugfs flock; do
    command -v "$tool" >/dev/null || { echo "FAIL  $tool is missing"; exit 1; }
done
[ -f "$kernel" ] || { echo "FAIL  run 'make guest' first"; exit 1; }
# Next to the project, because /tmp may be in memory instead of on a disk.
mkdir -p build
work=$(mktemp -d build/m4.XXXXXX) || exit 1
trap 'rm -rf "$work"' EXIT
failed=0

pass() { echo "PASS  $1"; }
fail() {
    echo "FAIL  $1"
    [ -s "$work/out" ] && tail -n 30 "$work/out" | sed 's/^/      /'
    failed=1
}

# os COMMAND DISK [OPTIONS...]: run a program of the test OS, set $code
os() {
    local cmd=$1 disk=$2
    shift 2
    ./vmostafa-run --kernel "$testos" --timeout 600 --cmd "$cmd" --disk "$disk" \
        "$@" >"$work/out" 2>&1
    code=$?
}

# linux COMMAND DISK [OPTIONS...]: the same for Linux
linux() {
    local cmd=$1 disk=$2
    shift 2
    ./vmostafa-run --kernel "$kernel" --initrd "$initrd" --mem 256M --timeout 120 \
        --cmd "quiet $cmd" --disk "$disk" "$@" </dev/null >"$work/out" 2>&1
    code=$?
}

# result NAME TEXT: pass if the last run ended well and printed TEXT
result() {
    if [ "$code" -eq 0 ] && grep -qF -- "$2" "$work/out"; then
        pass "$1"
    else
        fail "$1 (exit code $code)"
    fi
}

# --- T2.1: correct data ----------------------------------------------------

truncate -s 64M "$work/a.img"
truncate -s 64M "$work/b.img"
os io_basic "$work/a.img"
result "every kind of disk request works" "a reset works at any time"
os "io_verify 32 $verify_mb" "$work/a.img" --timeout 14400
result "$verify_mb MB of mixed requests, no wrong block" "0 errors, 0 wrong"
os "io_verify 32 1000 2" "$work/a.img"
result "the same with the older way of signaling" "0 errors, 0 wrong"
VMM_NO_URING=1 os "io_verify 16 200" "$work/a.img"
result "the same without io_uring" "0 errors, 0 wrong"
os io_basic "$work/a.img,ro"
result "a read-only disk cannot be changed" "writing is refused"

# --- T2.2: nothing that was saved may be lost ------------------------------

lost=0
total=0
for run in $(seq "$kills"); do
    ./vmostafa-run --kernel "$testos" --disk "$work/b.img" --cmd "io_log $run" \
        >"$work/log" 2>/dev/null &
    vm=$!
    sleep "0.$((RANDOM % 25 + 10))"
    kill -KILL "$vm"
    wait "$vm" 2>/dev/null
    saved=$(grep -c '^saved [0-9]*$' "$work/log")
    # The last line may be cut off in the middle of its number.
    [ -n "$(tail -c 1 "$work/log")" ] && saved=$((saved > 0 ? saved - 1 : 0))
    [ "$saved" -gt 0 ] || continue
    total=$((total + saved))
    # The lock is released when the last write of the killed VM is over.
    flock "$work/b.img" true
    os "io_replay $run $saved" "$work/b.img"
    [ "$code" -eq 0 ] || { lost=$((lost + 1)); cp "$work/out" "$work/bad"; }
done
[ -f "$work/bad" ] && cp "$work/bad" "$work/out"
if [ "$lost" -eq 0 ] && [ "$total" -ge "$kills" ]; then
    pass "killed $kills times while writing: all $total saved blocks are there"
else
    fail "killed $kills times: $lost runs lost data ($total blocks saved)"
fi

# --- T2.6: a hostile driver ------------------------------------------------

good=0
for seed in $(seq "$seeds"); do
    os "ring_abuse $seed 200" "$work/b.img"
    [ "$code" -eq 0 ] && good=$((good + 1)) || cp "$work/out" "$work/bad2"
done
[ -f "$work/bad2" ] && cp "$work/bad2" "$work/out"
if [ "$good" -eq "$seeds" ]; then
    pass "survived $((seeds * 200)) attacks by a hostile driver"
else
    fail "only $good of $seeds attack runs were survived"
fi

# --- Linux: files survive --------------------------------------------------

mkdir "$work/files"
cat >"$work/files/write.sh" <<'X'
cd /disk || exit 1
head -c 40000000 /dev/urandom >big && md5sum big >sum
mkdir many && for i in $(seq 500); do echo "file $i" >many/$i; done
rm many/250
X
cat >"$work/files/read.sh" <<'X'
cd /disk || exit 1
md5sum -c sum || exit 1
[ "$(ls many | wc -l)" = 499 ] && [ "$(cat many/499)" = "file 499" ]
X
cat >"$work/files/save.sh" <<'X'
# Save numbered files until the VM is killed.
i=0
while :; do
    i=$((i + 1))
    head -c 20000 /dev/urandom >/disk/save.$i
    md5sum /disk/save.$i >/disk/save.$i.sum
    sync
    echo "saved $i"
done
X
cat >"$work/files/check.sh" <<'X'
for sum in $(seq $(cat /disk/count)); do
    md5sum -c /disk/save.$sum.sum >/dev/null || exit 1
done
X
new_disk() {
    rm -f "$work/fs.img"
    truncate -s 200M "$work/fs.img"
    mkfs.ext4 -q -F -d "$work/files" "$work/fs.img"
}
new_disk

linux "vmm.run=/disk/write.sh" "$work/fs.img"
if [ "$code" -eq 0 ] && grep -q "finished with code 0" "$work/out"; then
    linux "vmm.run=/disk/read.sh" "$work/fs.img"
fi
result "Linux finds its files again after a restart" "finished with code 0"
if e2fsck -fn "$work/fs.img" >"$work/out" 2>&1; then
    pass "the file system on the disk is clean"
else
    fail "e2fsck found errors on the disk"
fi

bad=0
total=0
for _ in $(seq "$crashes"); do
    new_disk
    ./vmostafa-run --kernel "$kernel" --initrd "$initrd" --mem 256M \
        --disk "$work/fs.img" --cmd "quiet vmm.run=/disk/save.sh" \
        </dev/null >"$work/log" 2>&1 &
    vm=$!
    for _ in $(seq 300); do
        grep -q "^saved 2" "$work/log" && break
        sleep 0.1
    done
    sleep "0.$((RANDOM % 50 + 10))"
    kill -KILL "$vm"
    wait "$vm" 2>/dev/null
    saved=$(grep '^saved [0-9]*' "$work/log" | tail -n 2 | head -n 1 |
            tr -dc 0-9)
    total=$((total + saved))
    flock "$work/fs.img" true
    # Repair by replaying the journal, as every Linux does after a crash.
    e2fsck -fp "$work/fs.img" >"$work/out" 2>&1
    [ $? -le 1 ] || { bad=$((bad + 1)); cp "$work/out" "$work/bad3"; continue; }
    echo "$saved" >"$work/count"
    debugfs -w -R "write $work/count count" "$work/fs.img" >/dev/null 2>&1
    linux "vmm.run=/disk/check.sh" "$work/fs.img"
    grep -q "finished with code 0" "$work/out" ||
        { bad=$((bad + 1)); cp "$work/out" "$work/bad3"; }
done
[ -f "$work/bad3" ] && cp "$work/bad3" "$work/out"
if [ "$bad" -eq 0 ] && [ "$total" -ge "$crashes" ]; then
    pass "Linux killed $crashes times: all $total saved files are intact"
else
    fail "Linux killed $crashes times: $bad disks lost data"
fi

# Linux with its root file system on the disk, and no initramfs
mkdir -p "$work/root/bin" "$work/root/dev"
(cd "$work" && gzip -dc "../../$initrd" >cpio)
if command -v cpio >/dev/null; then
    (cd "$work/root" && cpio -idu --quiet <../cpio 2>/dev/null)
fi
if [ -f "$work/root/init" ]; then
    mv "$work/root/init" "$work/root/start"
    truncate -s 32M "$work/root.img"
    mkfs.ext4 -q -F -d "$work/root" "$work/root.img"
    ./vmostafa-run --kernel "$kernel" --mem 256M --timeout 120 \
        --disk "$work/root.img" --cmd "quiet root=/dev/vda rw init=/start vmm.check" \
        </dev/null >"$work/out" 2>&1
    code=$?
    result "Linux starts from the disk alone" "all checks passed"
else
    echo "SKIP  Linux starts from the disk alone (cpio is not installed)"
fi

# --- Wrong use -------------------------------------------------------------

./vmostafa-run --kernel "$testos" --disk "$work/a.img" --cmd "counter 20 100" \
    >/dev/null 2>&1 &
vm=$!
sleep 1
os io_basic "$work/a.img"
second=$code
grep -q "in use by another VM" "$work/out" || second=wrong
wait "$vm"
first=$?
./vmostafa-run --kernel "$testos" --disk "$work/a.img,ro" --cmd "counter 20 100" \
    >/dev/null 2>&1 &
vm=$!
sleep 1
os io_basic "$work/a.img,ro"
if [ "$first" -eq 0 ] && [ "$second" = 1 ] && [ "$code" -eq 0 ]; then
    pass "two VMs can share a disk only for reading"
else
    fail "sharing a disk (codes $first, $second, $code)"
fi
wait "$vm"

bad=0 refused=0
must_refuse() {
    bad=$((bad + 1))
    os "counter 1 10" "$1"
    if [ "$code" -eq 1 ] && ! grep -q "VM exits" "$work/out"; then
        refused=$((refused + 1))
    else
        echo "      not refused: $1"
    fi
}
: >"$work/empty"
echo "not a disk" >"$work/text"
truncate -s 1000 "$work/uneven"
must_refuse "$work/missing"
must_refuse "$work/empty"
must_refuse "$work/text"
must_refuse "$work/uneven"
must_refuse "$work"
must_refuse /dev/null
if [ "$refused" -eq "$bad" ]; then
    pass "$bad wrong disks refused"
else
    fail "only $refused of $bad wrong disks were refused"
fi

# --- Speed, for information ------------------------------------------------

os "io_speed 2" "$work/a.img"
grep "^io_speed" "$work/out" | sed 's/^io_speed:/INFO /'

[ "$failed" -eq 0 ] && echo "All milestone 4 tests passed."
exit "$failed"
