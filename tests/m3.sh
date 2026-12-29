#!/bin/bash
# Milestone 3 tests: booting Linux. Run with: make test
#   BOOTS=20      number of timed boots (default 100)
#   LIMIT_MS=5000 slowest allowed boot, for slow machines (default 1000)
#   STARTS=100    number of VMs to start and stop (default 1000)
cd "$(dirname "$0")/.." || exit 1

kernel=guest/out/bzImage
initrd=guest/out/initramfs.cpio.gz
testos=build/testos.bin
boots=${BOOTS:-100}
limit=${LIMIT_MS:-1000}
starts=${STARTS:-1000}

if [ ! -f "$kernel" ] || [ ! -f "$initrd" ]; then
    echo "FAIL  there is no Linux kernel for the VM: run 'make guest' first"
    exit 1
fi
work=$(mktemp -d) || exit 1
trap 'exec 9>&-; rm -rf "$work"' EXIT
failed=0

pass() { echo "PASS  $1"; }
fail() {
    echo "FAIL  $1"
    [ -s "$work/out" ] && tail -n 30 "$work/out" | sed 's/^/      /'
    failed=1
}

# linux COMMAND [OPTIONS...]: boot Linux without input, set $code
linux() {
    local cmd=$1
    shift
    ./vmostafa-run --kernel "$kernel" --initrd "$initrd" --timeout 120 \
        --cmd "$cmd" "$@" </dev/null >"$work/out" 2>&1
    code=$?
}

# --- T1.2: Linux boots and works -----------------------------------------

for mb in 64 256 1024 3072; do
    linux "quiet vmm.mem=$mb vmm.check" --mem "${mb}M"
    if [ "$code" -eq 0 ] && grep -q "all checks passed" "$work/out"; then
        pass "Linux runs its checks with $mb MB"
    else
        fail "Linux with $mb MB (exit code $code)"
    fi
done

# Wait until the output contains a text. Gives up after 60 seconds.
wait_for() {
    for _ in $(seq 600); do
        grep -qF -- "$1" "$work/out" && return 0
        sleep 0.1
    done
    return 1
}

mkfifo "$work/keys"
./vmostafa-run --kernel "$kernel" --initrd "$initrd" --timeout 180 --cmd quiet \
    <"$work/keys" >"$work/out" 2>&1 &
vm=$!
exec 9>"$work/keys"
console=no
if wait_for "to stop the VM"; then
    sleep 1
    # The guest calculates the answer, so an echo of our input cannot pass.
    printf 'echo answer=$((6 * 7))\n' >&9
    if wait_for "answer=42"; then
        # Far more than the serial port can hold: nothing may get lost.
        { printf 'wc -c <<X\n'
          for _ in $(seq 100); do printf '%049d\n' 0; done
          printf 'X\n'; } >&9
        wait_for "5000" && printf 'exit\n' >&9 && console=yes
    fi
fi
[ "$console" = yes ] || kill "$vm" 2>/dev/null
wait "$vm"
code=$?
exec 9>&-
if [ "$console" = yes ] && [ "$code" -eq 0 ]; then
    pass "typing works, and 'exit' stops the VM"
else
    fail "the console does not work both ways (exit code $code)"
fi

# --- T1.2: boot time ------------------------------------------------------

# Milliseconds since the computer started, in steps of 10.
now() { read -r up _ </proc/uptime; echo $(( 10#${up/./} * 10 )); }

good=0
for _ in $(seq "$boots"); do
    begin=$(now)
    linux "quiet vmm.exit" --mem 256M
    end=$(now)
    if [ "$code" -eq 0 ] && grep -q "is running" "$work/out"; then
        good=$((good + 1))
        echo $((end - begin)) >>"$work/times"
    fi
done
if [ "$good" -ne "$boots" ]; then
    fail "only $good of $boots boots worked"
else
    sort -n "$work/times" >"$work/sorted"
    half=$(sed -n "$(( (boots + 1) / 2 ))p" "$work/sorted")
    slow=$(sed -n "$(( (boots * 95 + 99) / 100 ))p" "$work/sorted")
    text="$boots boots: half within $half ms, 95% within $slow ms"
    if [ "$slow" -le "$limit" ]; then
        pass "$text"
    else
        fail "$text, but the limit is $limit ms"
    fi
fi

# --- Stopping -------------------------------------------------------------

./vmostafa-run --kernel "$kernel" --initrd "$initrd" --cmd quiet \
    </dev/null >"$work/out" 2>&1 &
vm=$!
wait_for "is running"
kill -TERM "$vm"
wait "$vm"
code=$?
if [ "$code" -eq 1 ] && grep -q "stopped on request" "$work/out"; then
    pass "a running VM can be stopped from outside"
else
    fail "stopping a VM from outside (exit code $code)"
fi

echo "this is not an initramfs" >"$work/text"
./vmostafa-run --kernel "$kernel" --initrd "$work/text" --timeout 60 \
    </dev/null >"$work/out" 2>&1
code=$?
if grep -q "Kernel panic" "$work/out" && ! grep -q "did not finish" "$work/out"
then
    pass "a kernel panic ends the VM instead of hanging"
else
    fail "a kernel panic was not handled (exit code $code)"
fi

# --- T1.5: damaged or wrong files -----------------------------------------

bad=0 refused=0

# must_refuse OPTIONS...: exit code 1 and a message, before the guest runs
must_refuse() {
    bad=$((bad + 1))
    ./vmostafa-run --timeout 10 "$@" </dev/null >"$work/out" 2>&1
    if [ $? -eq 1 ] && [ -s "$work/out" ] && ! grep -q "VM exits" "$work/out"
    then
        refused=$((refused + 1))
    else
        echo "      not refused correctly: $*"
        tail -n 5 "$work/out" | sed 's/^/      /'
    fi
}

size=$(stat -c %s "$kernel")
for i in $(seq 0 19); do                       # cut off at different places
    head -c $(( i < 5 ? 400 + i * 100 : size * (i - 4) / 16 )) \
        "$kernel" >"$work/cut"
    must_refuse --kernel "$work/cut" --initrd "$initrd"
done
for offset in 510 514 518 566; do              # important header fields
    cp "$kernel" "$work/flipped"
    printf '\0\0' | dd of="$work/flipped" bs=1 seek="$offset" conv=notrunc \
        2>/dev/null
    must_refuse --kernel "$work/flipped" --initrd "$initrd"
done
: >"$work/empty"
must_refuse --kernel "$kernel" --initrd "$work/missing"
must_refuse --kernel "$kernel" --initrd "$work/empty"
must_refuse --kernel "$kernel" --initrd "$work"
must_refuse --kernel "$kernel" --initrd "$initrd" --mem 16M
must_refuse --kernel "$kernel" --cmd "$(head -c 5000 /dev/zero | tr '\0' x)"
must_refuse --kernel "$testos" --initrd "$initrd"
if [ "$refused" -eq "$bad" ]; then
    pass "$bad damaged or wrong Linux files refused"
else
    fail "only $refused of $bad bad files were refused"
fi

# --- T1.3: many VMs -------------------------------------------------------

free_memory() { awk '/MemAvailable/ { print int($2 / 1024) }' /proc/meminfo; }

before=$(free_memory)
good=0
for _ in $(seq "$starts"); do
    [ "$(./vmostafa-run --kernel "$testos" --timeout 30 --cmd "counter 1 10" \
        2>/dev/null | tail -n 1)" = "count 1" ] && good=$((good + 1))
done
sleep 1
lost=$((before - $(free_memory)))
left=$(ps | grep -c '[v]mm-run')
: >"$work/out"
if [ "$good" -eq "$starts" ] && [ "$left" -eq 0 ] && [ "$lost" -lt 200 ]; then
    pass "$starts VMs started and stopped, nothing left behind"
else
    fail "$good of $starts VMs worked, $left still running, $lost MB lost"
fi

[ "$failed" -eq 0 ] && echo "All milestone 3 tests passed."
exit "$failed"
