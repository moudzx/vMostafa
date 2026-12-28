#!/bin/bash
# Milestone 10 tests: the model that estimates how slow a VM is. They need no
# lab, no root rights and no scikit-learn. Run with: make test
#   SITUATIONS=1000  how often each kind of situation is tried (default 100)
cd "$(dirname "$0")/.." || exit 1
model=ml/forest.model
failed=0
out=$(mktemp build/m10.XXXXXX) || exit 1
trap 'rm -f "$out"' EXIT
pass() { echo "PASS  $1"; }
fail() { echo "FAIL  $1"; tail -n 20 "$out" | sed 's/^/      /'; failed=1; }

# The answers that scikit-learn gave for the same inputs, when it was trained
if cut -d' ' -f2- tests/model-cases.txt | ./build/modeltest "$model" >"$out" &&
   result=$(paste -d' ' <(cut -d' ' -f1 tests/model-cases.txt) "$out" | awk '
       NF == 2 { d = $1 - $2; d = d < 0 ? -d : d; d /= $1; n++
                 if (d > most) most = d }
       NF == 1 { us = $1 }
       END { printf "%d %g %.1f", n, most, us
             exit !(n >= 1000 && most < 1e-6 && us < 100) }'); then
    read -r n most us <<<"$result"
    pass "$n estimates are the same as in scikit-learn (within $most), $us us each"
else
    fail "the estimates are not the same as in scikit-learn: $result"
fi
if ./build/modeltest "$model" --damage >"$out" 2>&1; then
    pass "damaged models are refused: $(cat "$out")"
else
    fail "a damaged model"
fi
if MODEL=$model ./build/ruletest "${SEED:-$RANDOM}" "${SITUATIONS:-100}" \
        >"$out" 2>&1; then
    pass "with the model, the rules still decide correctly in invented situations"
else
    fail "the rules with the model, in invented situations"
fi
[ "$failed" -eq 0 ] && echo "All milestone 10 tests passed."
exit "$failed"
