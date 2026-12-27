#!/bin/bash
# The network part of the milestone 7 tests. tests/m7.sh starts it through
# tests/own-network.sh. Do not run it directly.
#   NET_MOVES=10    how often the VM moves while clients use it (default 30)
#   SPEED=125       megabytes per second between the hosts (1 Gbit/s)
#   MOST_PAUSE=300  most milliseconds without an answer, in 95% of all moves
#   LOAD="300 50"   the guest changes 300 MB, 50 MB per second
cd "$(dirname "$0")/.." || exit 1
work=$(mktemp -d /tmp/vmm-move.XXXXXX) || exit 1
. tests/snapshot-lib.sh
. tests/migrate-lib.sh
trap cleanup EXIT
moves=${NET_MOVES:-30}

if ! cluster_up; then
    fail "starting a controller and two hosts"
    exit 1
fi
mkdir "$work/files"
cp build/netcheck "$work/files/"
echo "/disk/netcheck dirty ${LOAD:-300 50} & /disk/netcheck server 5000" \
    >"$work/files/server.sh"
truncate -s 32M "$work/tools.img"
mkfs.ext4 -q -F -d "$work/files" "$work/tools.img"
on A run --name server --mem 512M --disk "$work/tools.img,ro" \
    --cmd "vmm.run=/disk/server.sh"
address=$(sed -n 's/.*\(10\.77\.0\.[0-9]*\).*/\1/p' "$work/out")
if [ "$code" -ne 0 ] || ! wait_log A server "netcheck: ready" ||
    ! wait_log A server "netcheck: dirty"; then
    fail "a Linux VM in a cluster"
    exit 1
fi

ok=1
at=A
: >"$work/pauses"
: >"$work/gaps"
for _ in $(seq "$moves"); do
    [ "$ok" -eq 1 ] || break
    build/netcheck gap "$address" 5000 >"$work/gap" 2>&1 &
    client=$!
    sleep 0.3
    move server --speed "${SPEED:-125}" || ok=0
    sleep 0.3
    kill "$client"
    wait "$client" || { ok=0; cat "$work/gap" >>"$work/out"; }
    sed -n 's/^gap \([0-9.]*\) ms.*/\1/p' "$work/gap" >>"$work/gaps"
done
if [ "$ok" -eq 1 ]; then
    gap=$(percentile 95 "$work/gaps")
    middle=$(percentile 50 "$work/gaps")
    reported=$(percentile 95 "$work/pauses")
    # How far apart are what we say and what a client sees?
    paste "$work/gaps" "$work/pauses" |
        awk '{ d = $1 - $2; print d < 0 ? -d : d }' >"$work/apart"
    apart=$(percentile 95 "$work/apart")
    [ -n "${SHOW:-}" ] && paste "$work/gaps" "$work/pauses"
    text="$moves moves with 512 MB at ${SPEED:-125} MB/s: without an answer for $middle ms, in 95% at most $gap ms"
    if awk -v g="$gap" -v m="${MOST_PAUSE:-300}" 'BEGIN { exit !(g <= m) }'; then
        pass "$text"
    else
        fail "$text, the target is ${MOST_PAUSE:-300}"
    fi
    if awk -v a="$apart" -v m="${MOST_APART:-20}" 'BEGIN { exit !(a <= m) }'; then
        pass "the reported pause is right (95%: $reported ms, at most $apart ms away)"
    else
        fail "the reported pause is $apart ms away from what a client sees"
    fi
else
    fail "a VM that moves while a client talks to it"
fi

ok=1
build/netcheck tcp "$address" 5000 "${NET_MB:-2000}" >"$work/net" 2>&1 &
transfer=$!
times=0
while [ "$ok" -eq 1 ] && kill -0 "$transfer" 2>/dev/null && [ "$times" -lt 10 ]; do
    move server --pause 2000 || ok=0
    times=$((times + 1))
done
wait "$transfer" || { cat "$work/net" >>"$work/out"; ok=0; }
if [ "$ok" -eq 1 ] && [ "$times" -ge 1 ]; then
    pass "a TCP connection survives $times moves, all data correct"
else
    fail "a TCP connection while the VM moves"
fi

on "$at" run --name second --no-net --kernel build/testos.bin --cmd "counter 0 100"
if A hosts | grep -q "second" && [ "$code" -eq 0 ]; then
    on "$at" show second
fi
used=$( (A list; B list) 2>/dev/null | grep -o '10\.77\.0\.[0-9]*' | sort | uniq -d)
if [ -z "$used" ]; then
    pass "VMs on different hosts never have the same address"
else
    fail "two VMs have the address $used"
fi
exit "$failed"
