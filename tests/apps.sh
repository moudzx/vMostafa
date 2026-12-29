#!/bin/bash
# T2.4: a complete Debian with Redis, Nginx and PostgreSQL in a VM.
# Run it with: make test-apps     (after: make debian)
#   IMAGE=FILE   another image, such as guest/out/ubuntu.img
#   QUICK=1      shorter benchmarks, for slow machines
cd "$(dirname "$0")/.." || exit 1
image=${IMAGE:-guest/out/debian.img}
[ -f "$image" ] || { echo "FAIL  $image is missing. Run: make debian"; exit 1; }

mkdir -p build
work=$(mktemp -d "$PWD/build/apps.XXXXXX") || exit 1
export VMM_HOME=$work/vms
cleanup() {
    ./vmostafa stop apps --force >/dev/null 2>&1
    rm -rf "$work"
}
trap cleanup EXIT
failed=0
pass() { echo "PASS  $1"; }
fail() {
    echo "FAIL  $1"
    ./vmostafa log apps 2>/dev/null | tail -n 40 | sed 's/^/      /'
    sed 's/^/      /' "$VMM_HOME/apps/messages.log" 2>/dev/null
    failed=1
}
# wait_for TEXT SECONDS: until the console shows it, or the VM stops
wait_for() {
    for _ in $(seq "$2"); do
        ./vmostafa log apps | grep -qF -- "$1" && return 0
        ./vmostafa list | grep -q running || break
        sleep 1
    done
    ./vmostafa log apps | grep -qF -- "$1"
}
# Tell the VM what to do at its next start
task() { echo "$1" >"$work/task"
    debugfs -w -R "rm /root/apptest" "$work/disk.img" >/dev/null 2>&1
    debugfs -w -R "write $work/task /root/apptest" "$work/disk.img" >/dev/null 2>&1; }

cp --sparse=always "$image" "$work/disk.img" || exit 1

# --- A complete system starts, and is reachable ----------------------------

if ! ./vmostafa run --name apps --image "$work/disk.img" --mem 1G; then
    fail "starting the VM"
    exit 1
fi
if wait_for "login" 300 && [ "$(./vmostafa log apps | grep -c 'Failed to start')" = 0 ]; then
    pass "a complete system starts"
else
    fail "a complete system starts"
fi
if curl -s -m 20 --noproxy '*' http://10.77.0.11/ | grep -qi nginx; then
    pass "its website can be opened from this computer"
else
    fail "the website in the VM"
fi
./vmostafa stop apps >"$work/out"
# First replay the journal, as every Linux does at its next start.
e2fsck -fp "$work/disk.img" >>"$work/out" 2>&1
repaired=$?
if grep -q "is stopped" "$work/out" && ! grep -q "by force" "$work/out" &&
    [ "$repaired" -le 1 ] && e2fsck -fn "$work/disk.img" >>"$work/out" 2>&1; then
    pass "it can be stopped from outside, and its disk is correct"
else
    cat "$work/out"
    fail "turning it off"
fi
./vmostafa delete apps --yes >/dev/null

# --- The benchmarks --------------------------------------------------------

task "test ${QUICK:+quick}"
./vmostafa run --name apps --image "$work/disk.img" --mem 1G \
    --cmd "vmm.run=/root/apptest.sh" >/dev/null || fail "starting the VM"
wait_for "vmm guest: finished" 3600
./vmostafa log apps | tr -d '\r' | sed -n 's/^apptest: \(redis\|nginx\|postgres\) /INFO  \1: /p'
for app in Redis Nginx PostgreSQL; do
    if ./vmostafa log apps | grep -q "apptest: ok   $app"; then
        pass "$app and its benchmark, without errors"
    else
        fail "$app"
    fi
done
for _ in $(seq 60); do                   # "poweroff" inside ends the VM
    ./vmostafa list | grep -q stopped && break
    sleep 1
done
if ./vmostafa list | grep -q stopped; then
    pass "the system can turn itself off"
else
    fail "the system can turn itself off"
fi

# --- A crash while the database works --------------------------------------

task crash
./vmostafa start apps >/dev/null
if wait_for "changing the database" 300; then
    sleep 15
    ./vmostafa stop apps --force >/dev/null
    flock "$work/disk.img" true
    e2fsck -fp "$work/disk.img" >"$work/out" 2>&1
    task check
    ./vmostafa start apps >/dev/null
    wait_for "vmm guest: finished" 600
    if ./vmostafa log apps | grep -q "apptest: ok   PostgreSQL after a crash"; then
        pass "PostgreSQL is correct after the VM was killed ($(./vmostafa log apps |
            tr -d '\r' | sed -n 's/^apptest: \(.*\) were saved/\1 kept/p'))"
    else
        fail "PostgreSQL after the VM was killed"
    fi
else
    fail "starting the VM for the crash"
fi
[ "$failed" -eq 0 ] && echo "All application tests passed."
exit "$failed"
