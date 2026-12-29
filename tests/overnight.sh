#!/bin/bash
# Runs the long release tests one after another, while you sleep.
#
#   HOURS=8 bash tests/overnight.sh
#
# All times follow from HOURS (default 8). The last long test, with the whole
# system, gets all the time that is left. To choose yourself:
#   MINUTES=60       the network and the eight VMs. The attacks take twice as long
#   DISK_MB=100000   data for the disk test (default 20000)
#   MOVES=1000       how often each kind of VM moves
#   BREAKS=25        how often each failure is tried at each point of a move
#   EPISODES=30      how often each kind of sick host is tried
#   HEALTHY=86400    seconds without a fault, in which nothing may move
#   LAB_MINUTES=240  the whole system
#   REPEATS=30       the comparison with QEMU
#
# A failed test does not stop the others, and one that hangs is ended. The summary is in
# build/overnight.txt, and the whole output of each test in build/long-*.txt.
cd "$(dirname "$0")/.." || exit 1
PATH=$PATH:/usr/sbin:/sbin
stop() { echo "$1"; exit 1; }
hours=${HOURS:-8}
case $hours in
''|*[!0-9]*|0) stop "HOURS must be a whole number" ;;
esac
minutes=${MINUTES:-$((hours * 4))}
disk_mb=${DISK_MB:-20000}
moves=${MOVES:-$((hours * 25))}
breaks=${BREAKS:-$((1 + hours / 2))}
episodes=${EPISODES:-$((hours + 1))}
healthy=${HEALTHY:-$((hours * 450))}
lab_minutes=${LAB_MINUTES:-}
repeats=${REPEATS:-30}
case $minutes$disk_mb$moves$breaks$episodes$healthy$lab_minutes$repeats in
*[!0-9]*) stop "All settings must be whole numbers" ;;
esac

# --- Everything that could go wrong is checked before you leave ------------

for new in makefile-*.txt; do
    [ -e "$new" ] && stop "The Makefile is old. Run: mv $new Makefile"
done
[ -e /sys/fs/cgroup/vmm-lab ] && stop "A lab is running. First: ./vmostafa lab down"
[ -f /usr/include/openssl/ssl.h ] ||
    stop "OpenSSL is missing. Run: sudo apt install libssl-dev"
[ -f guest/out/bzImage ] || stop "The Linux kernel is missing. Run: make guest"
[ -r /dev/kvm ] && [ -w /dev/kvm ] || stop "You may not use /dev/kvm"
for tool in mkfs.ext4 e2fsck debugfs flock curl python3 qemu-system-x86_64; do
    command -v "$tool" >/dev/null || stop "missing program: $tool. Run:
  sudo apt install e2fsprogs util-linux curl python3 qemu-system-x86"
done
free_mb=$(df -Pm . | awk 'NR == 2 { print $4 }')
[ "$free_mb" -ge 5000 ] || stop "Only $free_mb MB are free here. 5000 are needed."
for power in /sys/class/power_supply/*/online; do
    [ "$(cat "$power" 2>/dev/null)" = 1 ] && plugged=1
done
[ -n "${plugged:-}" ] || echo "WARNING: the laptop does not seem to be plugged in."

# Keep the computer awake: start this script again under systemd-inhibit.
if [ "${VMM_AWAKE:-}" != 1 ]; then
    if systemd-inhibit --what=sleep:idle true 2>/dev/null; then
        VMM_AWAKE=1 exec systemd-inhibit --what=sleep:idle --who=vmm \
            --why="long tests are running" bash "$0"
    fi
    echo "WARNING: cannot keep the computer awake. Turn off sleep yourself."
fi

mkdir -p build
echo "Building..."
make all build/netcheck build/bench build/damage build/vmostafa-run-checked \
    build/vmostafa-checked build/faults/vmostafa-run build/faults/vmostafa build/labprobe \
    >build/overnight-build.txt 2>&1 ||
    { tail -n 20 build/overnight-build.txt; stop "The build failed."; }

# Ask for the password now, and keep it valid until the end.
if [ "$(id -u)" -ne 0 ]; then
    echo "The tests need your password, only this once."
    sudo -v || exit 1
    (while kill -0 $$ 2>/dev/null; do sudo -n -v 2>/dev/null; sleep 50; done) &
    keeper=$!
fi
trap '[ -n "${keeper:-}" ] && kill "$keeper" 2>/dev/null' EXIT
trap 'echo; echo "Stopped by you."; exit 130' INT TERM

# --- The tests -------------------------------------------------------------

summary=build/overnight.txt
say() { echo "$1" | tee -a "$summary"; }
: >"$summary"
say "Started $(date '+%d %B %Y, %H:%M'), for about $hours hours"
say "Code: $(git describe --always --dirty 2>/dev/null || echo unknown)"
failed=0

# All processes that this one has started, and those that they have started
family() {
    local child
    for child in $(pgrep -P "$1"); do
        family "$child"
    done
    echo "$1"
}

# In the background: end a test that takes too long. watch FILE MINUTES
watch() {
    sleep "$(($2 * 60))"
    local pid members
    pid=$(cat build/overnight.pid) || return
    members=$(family "$pid")
    echo "FAIL  it did not end within $2 minutes" >>"$1.late"
    # All at once, so that no script goes on with its next step. They clean up.
    # shellcheck disable=SC2086
    sudo -n kill -TERM $members 2>/dev/null
    sleep 60
    # shellcheck disable=SC2086
    sudo -n kill -KILL $members 2>/dev/null
}

# run LIMIT NAME FILE COMMAND...      LIMIT is in minutes
run() {
    local limit=$1 name=$2 file=build/$3 start=$SECONDS code watcher
    shift 3
    echo
    echo "=== $name, started at $(date +%H:%M)"
    rm -f "$file.late" build/overnight.pid
    watch "$file" "$limit" >/dev/null 2>&1 &
    watcher=$!
    { echo "$BASHPID" >build/overnight.pid; exec "$@"; } 2>&1 </dev/null |
        tee "$file"
    code=${PIPESTATUS[0]}
    # shellcheck disable=SC2046
    [ -e "$file.late" ] || kill $(family $watcher) 2>/dev/null
    wait $watcher 2>/dev/null
    if [ -e "$file.late" ]; then
        tee -a "$file" <"$file.late"
        rm -f "$file.late"
    fi
    if [ -e /sys/fs/cgroup/vmm-lab ]; then
        echo "FAIL  it left a lab behind" | tee -a "$file"
        sudo -n ./vmostafa lab down --force
    fi
    local took=$(((SECONDS - start) / 60))
    # A test that ends without any PASS did not really run.
    if [ "$code" -eq 0 ] && grep -q '^PASS' "$file" && ! grep -q '^FAIL' "$file"; then
        say "PASS  $name ($took minutes)"
    else
        say "FAIL  $name ($took minutes, exit code $code), see $file"
        grep '^FAIL' "$file" | sed 's/^/      /' >>"$summary"
        failed=1
    fi
}

run 60 "Disk, $disk_mb MB" long-disk.txt \
    env "VERIFY_MB=$disk_mb" bash tests/m4.sh
run 20 "Snapshots of older versions" long-upgrade.txt bash tests/upgrade.sh
run $((minutes + 20)) "Network, $minutes minutes" long-network.txt \
    env "NET_SECONDS=$((minutes * 60))" bash tests/m5.sh
run $((minutes * 2 + 20)) "Attacks, $((minutes * 2)) minutes" long-fuzz.txt \
    make fuzz "MINUTES=$((minutes * 2))"
run $((minutes + 20)) "Eight VMs, $minutes minutes" long-soak.txt \
    make soak "MINUTES=$minutes"
run $((20 + hours * 10)) "Snapshots, $moves times" long-snapshots.txt \
    env "CYCLES=$moves" "DAMAGED=$((moves * 10))" "HOSTILE=$((moves * 10))" \
    bash tests/m6.sh
run $((30 + hours * 15)) "Moving VMs, $moves times" long-moves.txt \
    env "MOVES=$moves" "FAULTS=$breaks" bash tests/m7.sh
run $((30 + healthy / 60 + episodes * 15)) \
    "Sick hosts, $episodes times each" long-lab.txt \
    sudo env "EPISODES=$episodes" "HEALTHY=$healthy" bash tests/m9.sh
# What is left, without the comparison after it
if [ -z "$lab_minutes" ]; then
    lab_minutes=$((hours * 60 - SECONDS / 60 - repeats * 3 / 2))
    [ "$lab_minutes" -ge 20 ] || lab_minutes=20
fi
if [ "$lab_minutes" -gt 0 ]; then
    run $((lab_minutes + 45)) "The whole system, $lab_minutes minutes" \
        long-endurance.txt sudo python3 tests/endurance.py "$lab_minutes"
fi
# Last, because by now nobody is using the computer.
run $((repeats * 3 + 20)) "Comparison with QEMU" compare-log.txt \
    env "REPEATS=$repeats" make compare

say "Finished $(date '+%d %B %Y, %H:%M')"
echo
echo "=== Summary"
cat "$summary"
rm -f build/overnight.pid
exit "$failed"
