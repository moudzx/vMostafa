#!/bin/bash
# Collects the data for the model: first a short trial, and if its data makes
# sense, all the rest. It takes about 2.5 hours, and needs the computer for
# itself. Stop it with Ctrl+C at any time. Started again, it goes on.
#   RUNS=165      how many runs of about 45 seconds
# Results: build/ml/
cd "$(dirname "$0")/.." || exit 1
PATH=$PATH:/usr/sbin:/sbin
if [ "$(id -u)" -ne 0 ]; then
    exec sudo --preserve-env=RUNS,SPEED,MEMORY,IMAGE bash "$0"
fi
image=${IMAGE:-guest/out/debian.img}
if [ ! -f "$image" ]; then
    echo "FAIL  $image is missing. First: make debian"
    exit 1
fi
if [ -e /sys/fs/cgroup/vmm-lab ]; then
    echo "FAIL  a lab is running. First: ./vmostafa lab down"
    exit 1
fi
data=$PWD/build/ml
mkdir -p "$data"
if [ ! -f "$data/postgres2.img" ] &&
   [ "$(df --output=avail -m "$data" | tail -n 1)" -lt 12000 ]; then
    echo "FAIL  this needs 12 GB of free space"
    exit 1
fi
export VMM_LAB_HOME=$data/lab
finish() {
    ./vmostafa lab down --force >/dev/null 2>&1
    rm -rf "${data:?}/lab"
    [ -n "${SUDO_UID:-}" ] && chown -R "$SUDO_UID:${SUDO_GID:-$SUDO_UID}" "$data"
}
trap finish EXIT
trap 'echo; echo "Stopped. The same command goes on from here."; exit 130' INT TERM

# With a new lab: collect ARGUMENTS
collect() {
    finish
    mkdir -p "$VMM_LAB_HOME/controller"
    echo '{"record": 1}' >"$VMM_LAB_HOME/controller/limits.json"
    chown -R "${SUDO_UID:-0}:${SUDO_GID:-0}" "$data"
    ./vmostafa lab up >"$data/lab.txt" 2>&1 || { cat "$data/lab.txt"; return 1; }
    # Without this, the computer goes to sleep after a while.
    local awake=()
    if systemd-inhibit --what=idle:sleep:handle-lid-switch true 2>/dev/null; then
        awake=(systemd-inhibit --what=idle:sleep:handle-lid-switch --who=vmm
               "--why=collecting data")
    fi
    # Not as root: the VMs should run as they always do.
    "${awake[@]}" setpriv --reuid "${SUDO_UID:-0}" --regid "${SUDO_GID:-0}" \
        --init-groups env "HOME=$(getent passwd "${SUDO_UID:-0}" | cut -d: -f6)" \
        PYTHONDONTWRITEBYTECODE=1 VMM_LAB_HOME="$VMM_LAB_HOME" \
        python3 -u ml/collect.py "$data" --image "$image" "$@"
}

{
    if [ ! -f "$data/trial-passed" ]; then
        echo "A short trial first, about 7 minutes."
        collect --trial || { echo "FAIL  Stopped, because the data is not good."; exit 1; }
        touch "$data/trial-passed"
    fi
    echo "Now all runs."
    for try in 1 2 3 4; do
        collect --runs "${RUNS:-165}" && { echo "ALL DONE"; exit 0; }
        echo "      a problem. Trying again with a new lab ($try of 4)"
    done
    echo "FAIL  too many problems"
    exit 1
} 2>&1 | tee -a "$data/output.txt"
exit "${PIPESTATUS[0]}"
