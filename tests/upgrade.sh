#!/bin/bash
# T6.9: VMs saved with an older version go on with this one.
#   bash tests/upgrade.sh [VERSION...]       (default: v0.3 v0.3.1 v0.4)
# It takes the older versions from git and builds them in build/old.
# OLD=FOLDER: ready programs are in FOLDER/VERSION/{vmm,vmm-run,testos.bin}
cd "$(dirname "$0")/.." || exit 1
PATH=$PATH:/usr/sbin:/sbin
[ $# -gt 0 ] || set -- v0.3 v0.3.1 v0.4
mkdir -p build
work=$(mktemp -d "$PWD/build/upgrade.XXXXXX") || exit 1
export VMM_HOME=$work/vms
trap './vmostafa stop moved --force >/dev/null 2>&1; rm -rf "${work:?}"' EXIT
failed=0
fail() {
    echo "FAIL  $1"
    tail -n 8 "$work/out" 2>/dev/null | sed 's/^/      /'
    failed=1
}

for version in "$@"; do
    old=${OLD:-$PWD/build/old}/$version
    if [ -z "${OLD:-}" ] && [ ! -x "$old/vmm-run" ]; then
        rm -rf "$old"
        mkdir -p "$old"
        if ! git archive "$version" 2>"$work/out" | tar -x -C "$old" ||
            ! make -C "$old" all >"$work/out" 2>&1; then
            fail "cannot build $version"
            continue
        fi
        cp "$old/build/testos.bin" "$old/testos.bin"
    fi
    rm -rf "$VMM_HOME" "$work/saved.snap"
    truncate -s 16M "$work/disk"
    ok=1
    "$old/vmm" run --name moved --no-net --kernel "$old/testos.bin" --mem 32M \
        --disk "$work/disk" --cmd "counter 0 10" >"$work/out" 2>&1 || ok=0
    sleep 3
    "$old/vmm" snapshot moved "$work/saved.snap" --stop >>"$work/out" 2>&1 || ok=0
    before=$("$old/vmm" log moved 2>/dev/null | grep -oE '[0-9]+' | tail -n 1)
    "$old/vmm" delete moved --yes >/dev/null 2>&1
    if [ $ok -eq 0 ]; then
        fail "$version cannot save a VM"
        continue
    fi
    if ./vmostafa restore "$work/saved.snap" --name moved >"$work/out" 2>&1; then
        sleep 3
        first=$(./vmostafa log moved | grep -oE '[0-9]+' | head -n 1)
        # Not the last line: it may be only half written.
        last=$(./vmostafa log moved | sed '$d' | grep -oE '[0-9]+' | tail -n 1)
        ./vmostafa log moved >>"$work/out" 2>&1
        if [ "${last:-0}" -gt "${before:-0}" ] &&
            [ "${first:-0}" -le $((before + 1)) ] &&
            ! ./vmostafa log moved | grep -qiE "wrong|error"; then
            echo "PASS  a VM saved with $version at $before went on, and is at $last"
        else
            fail "a VM from $version: saved at $before, then $first to $last"
        fi
    elif grep -qi "version" "$work/out"; then
        echo "PASS  a VM from $version is refused: $(tail -n 1 "$work/out")"
    else
        fail "a VM from $version was refused without a clear reason"
    fi
    ./vmostafa stop moved --force >/dev/null 2>&1
    ./vmostafa delete moved --yes >/dev/null 2>&1
done
[ $failed -eq 0 ] && echo "All upgrade tests passed."
exit $failed
