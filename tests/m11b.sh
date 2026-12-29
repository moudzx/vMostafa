#!/bin/bash
# Milestone 11b tests: managing VMs in the dashboard, and the window. Without
# root. If a lab is running and empty, its hosts are used too.
cd "$(dirname "$0")/.." || exit 1
failed=0
command -v python3 >/dev/null || { echo "INFO  no python3"; exit 0; }

python3 tests/gui.py || failed=1
if [ -w /run/vmm-lab/socket ]; then
    python3 tests/gui.py --lab || failed=1
else
    echo "INFO  no lab is running, so it was not tested in the window"
fi

if [ ! -x vmostafa-gui ]; then
    echo "INFO  vmostafa-gui was not built, so the window was not tested"
elif [ -z "$DISPLAY$WAYLAND_DISPLAY" ]; then
    echo "INFO  no screen, so the window was not tested"
else
    home=$(mktemp -d "$PWD/build/m11b.XXXXXX") || exit 1
    title=$(VMM_HOME=$home/vms timeout 40 ./vmostafa-gui --check 2>"$home/log")
    code=$?
    sleep 0.5
    if [ "$code" -eq 0 ] && [ -n "$title" ] &&
           ! grep -qs "$home" /proc/[0-9]*/environ; then
        echo "PASS  the window shows the page, and leaves nothing behind"
    else
        echo "FAIL  the window: $code, '$title'"
        cat "$home/log"
        failed=1
    fi
    rm -rf "${home:?}"
fi
[ "$failed" -eq 0 ] && echo "All milestone 11b tests passed."
exit "$failed"
