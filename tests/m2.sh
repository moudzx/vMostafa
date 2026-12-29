#!/bin/bash
# Milestone 2 tests. Run with: make test
# RUNS=1000 bash tests/m2.sh repeats the self-test more often.
cd "$(dirname "$0")/.." || exit 1

kernel=build/testos.bin
runs=${RUNS:-100}
work=$(mktemp -d) || exit 1
trap 'rm -rf "$work"' EXIT
failed=0

pass() { echo "PASS  $1"; }
fail() {
    echo "FAIL  $1"
    [ -f "$work/out" ] && tail -n 40 "$work/out" | sed 's/^/      /'
    failed=1
}

# boot COMMAND [OPTIONS...]: run the test OS, keep all output, set $code
boot() {
    local cmd=$1
    shift
    ./vmostafa-run --kernel "$kernel" --timeout 120 --cmd "$cmd" "$@" \
        >"$work/out" 2>&1
    code=$?
}

# expect NAME CODE TEXT COMMAND [OPTIONS...]
expect() {
    local name=$1 want=$2 text=$3
    shift 3
    boot "$@"
    if [ "$code" -eq "$want" ] && grep -qF -- "$text" "$work/out"; then
        pass "$name"
    else
        fail "$name (exit code $code, expected $want and \"$text\")"
    fi
}

# --- T1.1: every check of the test OS, many times ------------------------

expect "self-test with 64 MB"  0 " 0 failed" selftest
expect "self-test with 16 MB"  0 " 0 failed" selftest --mem 16M
expect "self-test with 3 GB"   0 " 0 failed" selftest --mem 3G
good=0
for _ in $(seq "$runs"); do
    boot selftest
    [ "$code" -eq 0 ] && good=$((good + 1)) || cp "$work/out" "$work/bad"
done
if [ "$good" -eq "$runs" ]; then
    pass "self-test $runs times in a row"
else
    cp "$work/bad" "$work/out"
    fail "self-test: only $good of $runs runs passed"
fi

# --- The other programs --------------------------------------------------

expect "memory stays correct while changing" 0 " 0 wrong pages" "memcheck 16 50 2"
expect "busy loop finishes"                  0 "cpu_burn:"      "cpu_burn 1"
expect "unknown program is refused"          1 "unknown program" "nonsense"

# --- T1.4: crashes are reported, and other VMs do not notice -------------

./vmostafa-run --kernel "$kernel" --timeout 300 --cmd "counter 100 50" \
    >"$work/counter" 2>&1 &
counter=$!
expect "invalid instruction is reported" 1 "CRASH: invalid instruction" crash_opcode
expect "bad address is reported"         1 "write to address 0x4000123000" crash_page
expect "stack overflow is reported"      1 "CRASH: double fault"        crash_stack
expect "reading past RAM is stopped"     1 "outside its memory"         crash_outside
expect "triple fault is contained"       1 "triple fault"               crash_triple
if kill -0 "$counter" 2>/dev/null; then
    still_running=yes
else
    still_running=no
fi
wait "$counter"
code=$?
grep '^count ' "$work/counter" >"$work/got"
seq 100 | sed 's|^|count |' >"$work/want"
cp "$work/counter" "$work/out"
if [ "$code" -eq 0 ] && [ "$still_running" = yes ] &&
   cmp -s "$work/got" "$work/want"; then
    pass "a VM next to them counted to 100 without a gap"
else
    fail "the VM next to them was disturbed (code $code, running: $still_running)"
fi

# --- T1.5: 50 damaged or wrong kernel files ------------------------------

size=$(stat -c %s "$kernel")
bad=0 refused=0

# must_refuse FILE: exit code 1, a message about the kernel, nothing started
must_refuse() {
    bad=$((bad + 1))
    ./vmostafa-run --kernel "$1" --timeout 10 >"$work/out" 2>&1
    if [ $? -eq 1 ] && grep -q "kernel" "$work/out" &&
       ! grep -q "VM exits" "$work/out"; then
        refused=$((refused + 1))
    else
        echo "      not refused correctly: $1"
        sed 's/^/      /' "$work/out"
    fi
}

: >"$work/empty"
echo "this is not a kernel, only some text in a file" >"$work/text"
head -c 5000000 /dev/zero >"$work/huge"
{ cat "$kernel"; echo extra; } >"$work/longer"
must_refuse "$work/missing"
must_refuse "$work"
must_refuse "$work/empty"
must_refuse "$work/text"
must_refuse "$work/huge"
must_refuse "$work/longer"
must_refuse /dev/null
must_refuse ./vmostafa-run
for i in $(seq 12); do                         # cut off at different places
    head -c $((size * i / 13)) "$kernel" >"$work/cut"
    must_refuse "$work/cut"
done
for i in $(seq 0 29); do                       # one byte changed
    offset=$(( i < 10 ? 8 + i * 2 : size * (i - 9) / 21 ))
    byte=$(od -An -tu1 -j "$offset" -N 1 "$kernel")
    cp "$kernel" "$work/flipped"
    printf "\\x$(printf %02x $((byte ^ 255)))" |
        dd of="$work/flipped" bs=1 seek="$offset" conv=notrunc 2>/dev/null
    must_refuse "$work/flipped"
done
if [ "$refused" -eq "$bad" ]; then
    pass "$bad damaged or wrong kernels refused"
else
    fail "only $refused of $bad bad kernels were refused"
fi

# --- Wrong usage ---------------------------------------------------------

usage_ok=yes
for args in "--mem 64" "--mem 0M" "--mem 63M" "--mem 9999G" "--mem -64M" \
            "--timeout x" "--cmd x" "--what" "extra"; do
    # shellcheck disable=SC2086
    ./vmostafa-run $args >"$work/out" 2>&1
    [ $? -eq 2 ] || { usage_ok=no; echo "      accepted: $args"; }
done
[ "$usage_ok" = yes ] && pass "wrong options are refused" \
                      || fail "some wrong options were accepted"

[ "$failed" -eq 0 ] && echo "All milestone 2 tests passed."
exit "$failed"
