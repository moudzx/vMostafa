#!/bin/bash
# The lab in the window: the form, its limits, and real labs that are started
# and stopped through it. Your own lab, in ~/.local/share/vmm-lab, is not
# touched. It asks for your password once.
#   LOOSE=1   for slow machines: wait longer
cd "$(dirname "$0")/.." || exit 1
if [ -e /sys/fs/cgroup/vmm-lab ]; then
    echo "FAIL  a lab is running. First: ./vmostafa lab down"
    exit 1
fi
failed=0
if [ "$(id -u)" -ne 0 ]; then
    python3 tests/labsetup.py || failed=1
    [ -x build/ask ] && [ build/ask -nt tests/ask.c ] ||
        cc -std=gnu11 -Wall -Wextra -O2 -o build/ask tests/ask.c || exit 1
    sudo --preserve-env=LOOSE,SHOTS bash "$0" || failed=1
    [ "$failed" -eq 0 ] && echo "The lab in the window passed all tests."
    exit "$failed"
fi
# Only this process and its children see the program that does not ask.
if [ -z "$INSIDE" ]; then
    INSIDE=1 exec unshare -m --propagation private bash "$0"
fi
[ -e /usr/bin/pkexec ] || { echo "FAIL  there is no pkexec"; exit 1; }
hidden=$(mktemp -d /var/tmp/vmm-ask.XXXXXX) || exit 1        # only for root
install -m 4755 build/ask "$hidden/ask" &&
    mount --bind "$hidden/ask" /usr/bin/pkexec || exit 1
rm -f "$hidden/ask" && rmdir "$hidden"
user=${SUDO_UID:?run this without sudo}
group=${SUDO_GID:-$user}
work=$(mktemp -d "$PWD/build/labreal.XXXXXX") || exit 1
chown "$user:$group" "$work"
export VMM_LAB_HOME=$work/lab
trap './vmostafa lab down --force >/dev/null 2>&1; rm -rf "${work:?}"' EXIT
name=$(getent passwd "$user" | cut -d: -f1)
env -u SUDO_UID -u SUDO_GID -u SUDO_USER HOME="$(getent passwd "$user" |
    cut -d: -f6)" setpriv --reuid "$user" --regid "$group" --init-groups \
    python3 tests/labsetup.py --lab || failed=1
if [ -n "$(ls -d /sys/fs/cgroup/vmm-lab /run/vmm-lab/socket 2>/dev/null)" ]; then
    echo "FAIL  something of a lab of $name is left"
    failed=1
fi
exit "$failed"
