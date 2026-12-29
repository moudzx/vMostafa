#!/bin/bash
# The network part of the milestone 5 tests. tests/m5.sh starts it in a
# separate network, where we are root. Do not run it directly.
cd "$(dirname "$0")/.." || exit 1
if [ -e /sys/class/net/vmm0 ] && ip link show vmm0 >/dev/null 2>&1; then
    echo "FAIL  start this with: bash tests/m5.sh"
    exit 1
fi
mount -t tmpfs none /run || exit 1       # settings and locks of our own
ip link set lo up

work=$(mktemp -d /tmp/vmm-net.XXXXXX) || exit 1
export VMM_HOME=$work/vms
outside=
server=
cleanup() {
    for vm in "$VMM_HOME"/*/; do
        ./vmostafa stop "$(basename "$vm")" --force >/dev/null 2>&1
    done
    [ -n "$server" ] && kill "$server" 2>/dev/null
    [ -n "$outside" ] && kill "$outside" 2>/dev/null
    rm -rf "$work"
}
trap cleanup EXIT
failed=0

pass() { echo "PASS  $1"; }
fail() {
    echo "FAIL  $1"
    [ -s "$work/out" ] && tail -n 30 "$work/out" | sed 's/^/      /'
    # What are the VMs doing right now? The signal ALRM makes the hypervisor
    # print the registers of the guest, and ends it.
    for vm in "$VMM_HOME"/*/; do
        vm=$(basename "$vm")
        pid=$(./vmostafa show "$vm" --json 2>/dev/null | tr ',' '\n' |
              sed -n 's/.*"pid": //p')
        echo "      --- $vm"
        ./vmostafa show "$vm" 2>&1 | sed 's/^/      /'
        [ -n "$pid" ] && kill -ALRM "$pid" && sleep 1
        sed 's/^/      /' "$VMM_HOME/$vm/messages.log" 2>/dev/null
        ./vmostafa log "$vm" 2>/dev/null | tail -n 5 | sed 's/^/      /'
    done
    failed=1
}
v() { ./vmostafa "$@" >"$work/out" 2>&1 </dev/null; code=$?; }
wait_for() {
    for _ in $(seq 600); do
        ./vmostafa log "$1" 2>/dev/null | grep -qF -- "$2" && return 0
        sleep 0.1
    done
    return 1
}
check() { timeout 1000 build/netcheck "$@" >>"$work/out" 2>&1; }

v network up
up=$code
v network up
again=$code
v network status
if [ "$up" -eq 0 ] && [ "$again" -eq 0 ] && grep -q "is up" "$work/out" &&
    ip addr show vmm0 | grep -q "10.77.0.1/24"; then
    pass "the network can be started"
else
    ./vmostafa network up
    fail "vmostafa network up"
    exit 1
fi

# --- Our own driver, and a hostile one -------------------------------------

mac=02:76:6d:00:00:0b
timeout 300 ./vmostafa-run --kernel build/testos.bin --net "vmm-tap1,$mac" \
    --cmd "net_check 3000" >"$work/out" 2>&1
if [ $? -eq 0 ]; then
    pass "3,000 packets of all sizes, none lost or wrong"
else
    fail "packets between the test OS and the host"
fi
good=0
for seed in $(seq "$SEEDS"); do
    ./vmostafa-run --kernel build/testos.bin --timeout 600 --net "vmm-tap1,$mac" \
        --cmd "net_abuse $seed 200" >"$work/out" 2>&1 || break
    good=$((good + 1))
done
if [ "$good" -eq "$SEEDS" ]; then
    pass "survived $((SEEDS * 200)) attacks by a hostile network driver"
else
    fail "a hostile network driver, seed $((good + 1))"
fi

# --- T2.3: Linux VMs -------------------------------------------------------

mkdir "$work/files"
cp build/netcheck "$work/files/"
echo "/disk/netcheck server 5000" >"$work/files/server.sh"
cat >"$work/files/client.sh" <<X
set -x
/disk/netcheck tcp 10.77.0.11 5000 $PEER_MB && /disk/netcheck udp 10.77.0.11 5000 1000 &&
    /disk/netcheck tcp 198.51.100.2 5000 20 && ping -c 2 10.77.0.1 && echo "client is happy"
X
truncate -s 32M "$work/tools.img"
mkfs.ext4 -q -F -d "$work/files" "$work/tools.img"

v run --name server --disk "$work/tools.img,ro" --cmd "vmm.run=/disk/server.sh"
if [ "$code" -eq 0 ] && grep -q "10.77.0.11" "$work/out" &&
    wait_for server "netcheck: ready"; then
    : >"$work/out"
    end=$((SECONDS + NET_SECONDS))
    rounds=0
    good=1
    while :; do
        check tcp 10.77.0.11 5000 "$NET_MB" && check udp 10.77.0.11 5000 5000 ||
            { good=0; break; }
        rounds=$((rounds + 1))
        [ $SECONDS -lt $end ] || break
    done
    # Several at once, for both directions of both queues
    pids=
    for _ in 1 2 3 4; do
        check tcp 10.77.0.11 5000 "$((NET_MB / 4 + 1))" &
        pids="$pids $!"
    done
    for p in $pids; do
        wait "$p" || good=0
    done
    if [ "$good" -eq 1 ]; then
        pass "$((rounds * NET_MB * 2)) MB of TCP and $((rounds * 5000)) UDP packets between VM and host, all correct"
        grep "MB per second" "$work/out" | head -n 1 |
            sed 's/.*direction, /INFO  VM and host: /'
    else
        fail "transfers between VM and host"
    fi
else
    ./vmostafa log server | tail -n 20
    fail "a Linux VM with a network"
fi

# A pretend internet: another network behind this one
unshare -n sleep 100000 &
outside=$!
sleep 0.5
ip link add wan type veth peer name eth0 netns "$outside"
ip addr add 198.51.100.1/24 dev wan
ip link set wan up
there() { nsenter -t "$outside" -n "$@"; }
there ip link set lo up
there ip addr add 198.51.100.2/24 dev eth0
there ip link set eth0 up
there ip route add 10.77.0.0/24 via 198.51.100.1
there build/netcheck server 5000 >"$work/internet" 2>&1 &
server=$!
v run --name client --disk "$work/tools.img,ro" --cmd "vmm.run=/disk/client.sh"
if wait_for client "client is happy"; then
    pass "a VM reaches another VM, the host and the internet"
else
    ./vmostafa log client >"$work/out"
    fail "a VM reaches another VM, the host and the internet"
fi
if grep -q "connection from 198.51.100.1" "$work/internet" &&
    ! there timeout 10 build/netcheck tcp 10.77.0.11 5000 1 >"$work/out" 2>&1; then
    pass "the internet sees only the host, and cannot connect to a VM"
else
    fail "hiding VMs from the internet"
fi

# --- Pause, crash, and taking the network down -----------------------------

: >"$work/out"
./vmostafa pause server >/dev/null
check udp 10.77.0.11 5000 3 && paused=answered || paused=silent
./vmostafa resume server >/dev/null
sleep 1
if [ "$paused" = silent ] && check udp 10.77.0.11 5000 1000; then
    pass "the network of a paused VM continues after it is resumed"
else
    fail "the network of a paused VM ($paused)"
fi

v network status
grep -q "2 of 32\|1 of 32" "$work/out" && counted=1 || counted=0
v network down
refused=$code
v stop server
v stop client
v network down
if [ "$counted" -eq 1 ] && [ "$refused" -eq 4 ] && [ "$code" -eq 0 ] && ! ip link show vmm0 2>/dev/null &&
    ! ip link show vmm-tap32 2>/dev/null &&
    ! iptables -S | grep -q vmm0 && ! iptables -t nat -S | grep -q vmm0; then
    pass "taking the network down leaves nothing behind"
else
    fail "vmostafa network down (exit codes $refused, $code)"
fi
v start server
if [ "$code" -eq 0 ] && grep -q "network is not ready" "$work/out"; then
    pass "without the network, a VM still starts"
else
    fail "starting a VM without the network"
fi
exit "$failed"
