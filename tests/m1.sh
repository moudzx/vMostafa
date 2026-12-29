#!/bin/bash
# Milestone 1 tests. Run with: make test
cd "$(dirname "$0")/.." || exit 1

out=$(mktemp) && err=$(mktemp) || exit 1
trap 'rm -f "$out" "$err"' EXIT
failed=0

# check NAME EXPECTED_CODE EXPECTED_STDOUT TEXT_IN_STDERR ARGUMENTS...
check() {
    local name=$1 code=$2 text=$3 message=$4 got
    shift 4
    ./vmostafa-run "$@" >"$out" 2>"$err"
    got=$?
    if [ "$got" -eq "$code" ] && [ "$(cat "$out")" = "$text" ] &&
       grep -qF -- "$message" "$err"; then
        echo "PASS  $name"
    else
        echo "FAIL  $name (exit code $got, expected $code)"
        sed 's/^/      /' "$out" "$err"
        failed=1
    fi
}

check "prints A and stops"            0 "A" "guest finished after 3 VM exits" hello
check "invalid instruction is caught" 1 ""  "CPU exception at 0000:1000"      invalid
check "outside memory is caught"      1 ""  "address 0x100000"                outside
check "endless loop is stopped"       1 ""  "did not finish"                  hang
check "wrong usage is refused"        2 ""  "usage:"                          nonsense

good=0
for _ in $(seq 100); do
    [ "$(./vmostafa-run hello 2>/dev/null)" = "A" ] && good=$((good + 1))
done
if [ "$good" -eq 100 ]; then
    echo "PASS  100 runs in a row"
else
    echo "FAIL  only $good of 100 runs worked"
    failed=1
fi

[ "$failed" -eq 0 ] && echo "All milestone 1 tests passed."
exit "$failed"
