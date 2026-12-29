# Used by the tests of milestone 7, after snapshot-lib.sh. It creates a
# cluster with the hosts A and B, each with a folder of its own.
export VMM_CONTROLLER_HOME=$work/controller
port=$((20000 + RANDOM % 10000))
vmm=${VMM:-./vmostafa}
A() { VMM_HOME=$work/A $vmm "$@"; }
B() { VMM_HOME=$work/B $vmm "$@"; }
# on HOST ARGUMENTS...: run vmm there, keep its output and exit code
on() {
    local host=$1
    shift
    VMM_HOME=$work/$host $vmm "$@" >"$work/out" 2>&1 </dev/null
    code=$?
}
cluster_up() {
    $vmm controller start --listen 127.0.0.1:$port >"$work/out" 2>&1 &&
        A host start --name A --controller 127.0.0.1:$port >"$work/out" 2>&1 &&
        B host start --name B --controller 127.0.0.1:$port >"$work/out" 2>&1
}
cleanup() {
    for host in A B C; do
        for vm in "$work/$host"/*/; do
            VMM_HOME=$work/$host ./vmostafa stop "$(basename "$vm")" --force \
                >/dev/null 2>&1
        done
        VMM_HOME=$work/$host ./vmostafa host stop >/dev/null 2>&1
    done
    ./vmostafa controller stop >/dev/null 2>&1
    rm -rf "${work:?}"
}
fail() {
    echo "FAIL  $1"
    [ -s "$work/out" ] && tail -n 20 "$work/out" | sed 's/^/      /'
    for file in "$work"/[ABC]/*/messages.log "$work"/[ABC]/*/console.log \
        "$work"/[ABC]/host.log "$work/controller/log"; do
        [ -s "$file" ] || continue
        echo "      --- ${file#"$work"/}"
        tail -n 6 "$file" | sed 's/^/      /'
    done
    failed=1
}
state_on() {
    VMM_HOME=$work/$1 $vmm show "$2" --json 2>/dev/null |
        sed -n 's/.*"state": "\([a-z]*\)".*/\1/p'
}
log_of() { VMM_HOME=$work/$1 $vmm log "$2" 2>/dev/null; }
# wait_log HOST NAME TEXT: until the console shows it, at most 60 seconds
wait_log() {
    for _ in $(seq 600); do
        log_of "$1" "$2" | grep -qF -- "$3" && return 0
        sleep 0.1
    done
    return 1
}
other() { [ "$1" = A ] && echo B || echo A; }
# move NAME [OPTIONS]: from the host in "at" to the other one. The reported
# pauses are collected.
at=A
move() {
    local to
    to=$(other "$at")
    on "$at" migrate "$1" --to "$to" "${@:2}"
    [ "$code" -eq 0 ] || return 1
    sed -n 's/.*paused for \([0-9.]*\) ms.*/\1/p' "$work/out" >>"$work/pauses"
    at=$to
}
# percentile P FILE
percentile() {
    sort -n "$2" | awk -v p="$1" '{ v[NR] = $1 }
        END { i = int((NR * p + 99) / 100); print v[i < 1 ? 1 : i] }'
}
