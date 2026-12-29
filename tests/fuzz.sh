#!/bin/bash
# Attack the virtual disk and the virtual network card with hostile drivers,
# and "restore" with hostile files, all at the same time. Usage: fuzz.sh MINUTES [SEED]
# Run it with: make fuzz MINUTES=60
cd "$(dirname "$0")/.." || exit 1
PATH=$PATH:/usr/sbin:/sbin

minutes=${1:-60}
seed=${2:-$RANDOM}
run="./build/vmostafa-run-checked --kernel build/testos.bin --timeout 120"

# attack NAME COMMAND [OPTIONS...]: until the time is over
attack() {
    local name=$1 command=$2 runs=0 end=$((SECONDS + minutes * 60)) out
    shift 2
    out=$(mktemp) || return 1
    while [ $SECONDS -lt $end ]; do
        if ! $run "$@" --cmd "$command $seed 500" >"$out" 2>&1; then
            echo "FAIL  $name: the hypervisor or the device failed with seed $seed"
            echo "      repeat it with: bash tests/fuzz.sh 1 $seed"
            tail -n 40 "$out"
            rm -f "$out"
            return 1
        fi
        runs=$((runs + 1))
        seed=$((seed + 1))
    done
    rm -f "$out"
    echo "PASS  $name: $((runs * 500)) attacks in $minutes minutes, no memory error"
}

# Save a small VM, then restore it from thousands of manipulated files.
attack_restore() {
    local work out
    work=$(mktemp -d "$PWD/build/fuzz.XXXXXX") || return 1
    truncate -s 8M "$work/disk"
    export VMM_HOME=$work/vms
    if ./vmostafa run --name fuzz --no-net --kernel build/testos.bin --mem 16M \
        --disk "$work/disk" --cmd "counter 0 20" >/dev/null &&
        sleep 1 && ./vmostafa snapshot fuzz "$work/good.snap" --stop >/dev/null &&
        out=$(HOSTILE_SECONDS=$((minutes * 60)) bash tests/hostile.sh \
            "$work/good.snap" "$work/disk" "$seed" 2>&1); then
        echo "PASS  restore: $(echo "$out" | tail -n 1)"
        rm -rf "${work:?}"
        return 0
    fi
    echo "FAIL  restore: a hostile file (kept in $work)"
    echo "$out"
    return 1
}

# This script starts itself again in a separate network, see below.
if [ "${VMM_FUZZ_NET:-}" = 1 ]; then
    mount -t tmpfs none /run && ip link set lo up &&
        ./vmostafa network up >/dev/null || exit 1
    attack network net_abuse --net vmm-tap1,02:76:6d:00:00:0b
    exit
fi

if unshare -rnm sh -c 'ip link add x type bridge' 2>/dev/null; then
    own="unshare -rnm"
elif [ "$(id -u)" -eq 0 ]; then
    own="unshare -nm"
else
    echo "Attacking the network card needs root rights on this system."
    sudo -v || exit 1
    own="sudo unshare -nm"
fi
disk=$(mktemp) || exit 1
trap 'rm -f "$disk"' EXIT
truncate -s 8M "$disk"
failed=0
$own env VMM_FUZZ_NET=1 "PATH=$PATH" bash "$0" "$minutes" "$seed" &
network=$!
attack_restore &
files=$!
attack disk ring_abuse --disk "$disk" || failed=1
wait "$network" || failed=1
wait "$files" || failed=1
exit "$failed"
