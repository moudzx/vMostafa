#!/bin/bash
# Milestone 9 tests without a lab: the rules with invented hosts in invented
# time, and the real controller with invented hosts. Run with: make test
#   SITUATIONS=1000  how often each kind of situation is tried (default 200)
cd "$(dirname "$0")/.." || exit 1
mkdir -p build
failed=0
out=$(mktemp build/m9.XXXXXX) || exit 1
trap 'rm -f "$out"' EXIT
if ./build/ruletest "${SEED:-$RANDOM}" "${SITUATIONS:-200}" >"$out" 2>&1; then
    cat "$out"
    echo "PASS  rules and policy in invented situations"
else
    tail -n 40 "$out"
    echo "FAIL  rules and policy in invented situations"
    failed=1
fi
if command -v python3 >/dev/null; then
    python3 tests/policy.py || failed=1
else
    echo "INFO  no python3, so the controller was not tested with invented hosts"
fi
[ "$failed" -eq 0 ] && echo "All milestone 9 tests without the lab passed."
exit "$failed"
