# Used by the tests of milestone 6. "work" must be a folder.
failed=0
all_refused=1
# Never leave a VM behind, whatever happens. ":?" stops the script if the
# name of the folder is empty, so nothing else can ever be deleted.
cleanup() {
    for vm in "$VMM_HOME"/*/; do
        ./vmostafa stop "$(basename "$vm")" --force >/dev/null 2>&1
    done
    rm -rf "${work:?}"
}
pass() { echo "PASS  $1"; }
fail() {
    echo "FAIL  $1"
    [ -s "$work/out" ] && tail -n 30 "$work/out" | sed 's/^/      /'
    for vm in "$VMM_HOME"/*/; do
        echo "      --- $(basename "$vm")"
        tail -n 5 "$vm/messages.log" "$vm/console.log" 2>/dev/null |
            sed 's/^/      /'
    done
    failed=1
}
# v ARGUMENTS...: run vmm, keep its output and exit code
v() { ./vmostafa "$@" >"$work/out" 2>&1 </dev/null; code=$?; }
# wrong CODE ARGUMENTS...: vmm must refuse this with the given exit code
wrong() {
    local want=$1
    shift
    v "$@"
    [ "$code" -eq "$want" ] && [ -s "$work/out" ] && return
    all_refused=0
    echo "      exit code $code instead of $want: vmostafa $*"
}
state() { ./vmostafa show "$1" --json 2>/dev/null | sed -n 's/.*"state": "\([a-z]*\)".*/\1/p'; }
# wait_for NAME TEXT: until the console shows it, at most 60 seconds
wait_for() {
    for _ in $(seq 600); do
        ./vmostafa log "$1" 2>/dev/null | grep -qF -- "$2" && return 0
        sleep 0.1
    done
    return 1
}
# cycle NAME: save the VM, end it, and continue it from the file
cycle() {
    sleep "0.0$((RANDOM % 10))"
    v snapshot "$1" "$work/cycle.snap" --stop
    [ "$code" -eq 0 ] || return 1
    v restore "$work/cycle.snap"
    [ "$code" -eq 0 ] || return 1
    rm -f "${work:?}/cycle.snap"
}
