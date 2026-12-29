#!/bin/bash
# Give the hypervisor saved VMs from an attacker: every checksum is correct,
# but the content is not. Usage: hostile.sh FILE DISK [SEED]
#   HOSTILE_RUNS=500       so many files, or
#   HOSTILE_SECONDS=600    for so long
# The hypervisor may refuse a file or run it, but it must not use memory in a
# wrong way or crash. Files are also given to the vmm command.
cd "$(dirname "$0")/.." || exit 1
file=$1
disk=$2
seed=${3:-1}
work=$(mktemp -d "$PWD/build/hostile.XXXXXX") || exit 1
export VMM_HOME=$work/vms ASAN_OPTIONS=detect_leaks=0
trap './vmostafa stop bad --force >/dev/null 2>&1; rm -rf "${work:?}"' EXIT
mkdir "$work/bin"
cp build/vmostafa-checked "$work/bin/vmostafa"
cp build/vmostafa-run-checked "$work/bin/vmostafa-run"
runs=0
refused=0
end=$((SECONDS + ${HOSTILE_SECONDS:-0}))
wanted=${HOSTILE_RUNS:-500}
[ -n "${HOSTILE_SECONDS:-}" ] && wanted=0

stop_with() {
    echo "seed $seed: $1: $(cat "$work/what")"
    cat "$work/out" "$VMM_HOME/bad/messages.log" 2>/dev/null | tail -n 40
    exit 1
}
while [ "$runs" -lt "$wanted" ] || [ $SECONDS -lt $end ]; do
    build/damage "$file" "$work/bad.snap" "$seed" hostile >"$work/what" || exit 1
    # The same disk as when it was saved, with the same time
    cp --preserve=all "$disk" "$work/disk"
    timeout -s KILL 60 "$work/bin/vmostafa-run" --restore "$work/bad.snap" \
        --timeout 1 --disk "$work/disk" >"$work/out" 2>&1 </dev/null
    code=$?
    [ "$code" -le 1 ] || stop_with "exit code $code"
    grep -qE "Sanitizer|runtime error" "$work/out" && stop_with "memory error"
    grep -q "cannot restore" "$work/out" && refused=$((refused + 1))
    if [ $((runs % 10)) -eq 0 ]; then
        timeout -s KILL 60 "$work/bin/vmostafa" restore "$work/bad.snap" \
            --name bad --no-net >"$work/out" 2>&1 </dev/null
        code=$?
        [ "$code" -le 4 ] || stop_with "vmostafa: exit code $code"
        grep -qE "Sanitizer|runtime error" "$work/out" \
            "$VMM_HOME/bad/messages.log" 2>/dev/null &&
            stop_with "memory error in vmm"
        if [ "$code" -eq 0 ]; then
            "$work/bin/vmostafa" stop bad --force >/dev/null 2>&1
            "$work/bin/vmostafa" delete bad --yes >/dev/null 2>&1
        fi
    fi
    runs=$((runs + 1))
    seed=$((seed + 1))
done
echo "$runs hostile files with correct checksums: $refused refused, no memory error"
