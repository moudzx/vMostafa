#!/bin/bash
# The network part of the milestone 6 tests. tests/m6.sh starts it through
# tests/own-network.sh. Do not run it directly.
#   NET_MB=200      data that flows while the VM is saved (default 2000)
cd "$(dirname "$0")/.." || exit 1
work=$(mktemp -d /tmp/vmm-snap.XXXXXX) || exit 1
export VMM_HOME=$work/vms
. tests/snapshot-lib.sh
trap cleanup EXIT

mkdir "$work/files"
cp build/netcheck "$work/files/"
echo "/disk/netcheck server 5000" >"$work/files/server.sh"
truncate -s 32M "$work/tools.img"
mkfs.ext4 -q -F -d "$work/files" "$work/tools.img"

ok=1
v run --name server --disk "$work/tools.img,ro" --cmd "vmm.run=/disk/server.sh"
[ "$code" -eq 0 ] && wait_for server "netcheck: ready" || ok=0
timeout 1000 build/netcheck tcp 10.77.0.11 5000 "${NET_MB:-2000}" >"$work/net" 2>&1 &
transfer=$!
times=0
while [ "$ok" -eq 1 ] && kill -0 "$transfer" 2>/dev/null && [ "$times" -lt 10 ]; do
    cycle server || ok=0
    times=$((times + 1))
    sleep 0.5
done
wait "$transfer" || { cat "$work/net" >>"$work/out"; ok=0; }
timeout 60 build/netcheck udp 10.77.0.11 5000 1000 >>"$work/out" 2>&1 || ok=0
if [ "$ok" -eq 1 ] && [ "$times" -ge 1 ]; then
    pass "a TCP connection survives $times restores, all data correct"
else
    fail "a network connection across a restore ($times times)"
fi

v snapshot server "$work/s.snap"
wrong 4 restore "$work/s.snap" --name twin       # the address is in use
v restore "$work/s.snap" --name twin --no-net
[ "$code" -eq 0 ] && grep -q "without a network" "$work/out" || all_refused=0
sleep 1
[ "$(state twin)" = running ] || all_refused=0
timeout 60 build/netcheck udp 10.77.0.11 5000 100 >"$work/out" 2>&1 || all_refused=0
# When the twin starts from the beginning, it gets an address of its own.
v stop twin --force
v start twin
[ "$code" -eq 0 ] && grep -q "10.77.0.12" "$work/out" &&
    wait_for twin "netcheck: ready" &&
    timeout 60 build/netcheck udp 10.77.0.12 5000 100 >"$work/out" 2>&1 ||
    all_refused=0
if [ "$all_refused" -eq 1 ]; then
    pass "no two VMs ever have the same address"
else
    fail "the address of a restored copy"
fi

ok=1
v stop twin --force
v snapshot server "$work/s2.snap" --stop
v network down
v restore "$work/s2.snap"
[ "$code" -eq 0 ] && grep -q "network is not ready" "$work/out" || ok=0
sleep 1
v snapshot server "$work/s3.snap" --stop
[ "$code" -eq 0 ] || ok=0
v network up
v restore "$work/s3.snap"
[ "$code" -eq 0 ] && grep -q "10.77.0.11" "$work/out" || ok=0
sleep 1
timeout 60 build/netcheck udp 10.77.0.11 5000 1000 >>"$work/out" 2>&1 || ok=0
if [ "$ok" -eq 1 ]; then
    pass "a restore without a network works, and it can come back later"
else
    fail "a restore without a network"
fi
exit "$failed"
