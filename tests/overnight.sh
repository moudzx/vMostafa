#!/bin/bash
# Runs the long release tests one after another, while you sleep.
#
#   bash tests/overnight.sh
#
#   MINUTES=60    how long the network, the attacks and the eight VMs run
#                 (default 30 minutes each)
#   DISK_MB=100000   data for the disk test (default 20000)
#
# A failed test does not stop the others. The summary is in
# build/overnight.txt, and the whole output of each test in build/long-*.txt.
cd "$(dirname "$0")/.." || exit 1
PATH=$PATH:/usr/sbin:/sbin
minutes=${MINUTES:-30}
disk_mb=${DISK_MB:-20000}

stop() { echo "$1"; exit 1; }
case $minutes$disk_mb in
*[!0-9]*) stop "MINUTES and DISK_MB must be whole numbers" ;;
esac

# --- Everything that could go wrong is checked before you leave ------------

grep -q '^soak:' Makefile ||
    stop "The Makefile is old. Run: mv makefile-v02.txt Makefile"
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
make all build/netcheck build/bench build/vmm-run-checked \
    >build/overnight-build.txt 2>&1 ||
    { tail -n 20 build/overnight-build.txt; stop "The build failed."; }

# Some systems allow test networks only for root. Then ask for the password
# now, and keep it valid until the end.
if [ "$(id -u)" -ne 0 ] &&
    ! unshare -rnm sh -c 'ip link add x type bridge' 2>/dev/null; then
    echo "The network tests need your password, only this once."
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
say "Started $(date '+%d %B %Y, %H:%M'), $minutes minutes each, disk $disk_mb MB"
say "Code: $(git describe --always --dirty 2>/dev/null || echo unknown)"
failed=0

# run NAME FILE COMMAND...
run() {
    local name=$1 file=build/$2 start=$SECONDS code
    shift 2
    echo
    echo "=== $name, started at $(date +%H:%M)"
    "$@" 2>&1 | tee "$file"
    code=${PIPESTATUS[0]}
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

run "Disk, $disk_mb MB" long-disk.txt \
    env "VERIFY_MB=$disk_mb" bash tests/m4.sh
run "Network" long-network.txt \
    env "NET_SECONDS=$((minutes * 60))" bash tests/m5.sh
run "Attacks" long-fuzz.txt make fuzz "MINUTES=$minutes"
run "Eight VMs" long-soak.txt make soak "MINUTES=$minutes"
# Last, because by now nobody is using the computer.
run "Comparison with QEMU" compare-log.txt make compare

say "Finished $(date '+%d %B %Y, %H:%M')"
echo
echo "=== Summary"
cat "$summary"
exit "$failed"
