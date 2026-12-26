#!/bin/bash
# Attack the virtual disk with a hostile driver. Usage: fuzz.sh MINUTES [SEED]
# Run it with: make fuzz MINUTES=60
cd "$(dirname "$0")/.." || exit 1

minutes=${1:-60}
seed=${2:-$RANDOM}
disk=$(mktemp) || exit 1
trap 'rm -f "$disk" "$disk.out"' EXIT
truncate -s 8M "$disk"

end=$((SECONDS + minutes * 60))
runs=0
while [ $SECONDS -lt $end ]; do
    if ! ./build/vmm-run-checked --kernel build/testos.bin --timeout 120 \
        --disk "$disk" --cmd "ring_abuse $seed 500" >"$disk.out" 2>&1; then
        echo "FAIL  the hypervisor or the disk failed with seed $seed"
        echo "      repeat it with: bash tests/fuzz.sh 1 $seed"
        tail -n 40 "$disk.out"
        exit 1
    fi
    runs=$((runs + 1))
    seed=$((seed + 1))
done
echo "PASS  $((runs * 500)) attacks in $minutes minutes, no memory error"
