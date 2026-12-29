#!/bin/bash
# Run a test in a network of its own, where "vmostafa network up" is already done.
# So it never touches the real network. Usage: own-network.sh COMMAND...
# Some systems allow this only for root. Then sudo asks for the password.
cd "$(dirname "$0")/.." || exit 1
PATH=$PATH:/usr/sbin:/sbin

if [ "${1:-}" = --inside ]; then
    shift
    mount -t tmpfs none /run && ip link set lo up &&
        ./vmostafa network up >/dev/null || exit 1
    "$@"
    code=$?
    # Files that root created here should belong to the user.
    [ -n "${SUDO_UID:-}" ] &&
        find build -user root -exec chown -h "$SUDO_UID:$SUDO_GID" {} +
    exit "$code"
fi
if unshare -rnm sh -c 'ip link add x type bridge' 2>/dev/null; then
    own="unshare -rnm"
elif [ "$(id -u)" -eq 0 ]; then
    own="unshare -nm"
else
    echo "This test needs root rights on this system, to create a network."
    own="sudo --preserve-env=MINUTES,NET_MB,NET_MOVES,SPEED,MOST_PAUSE,MOST_APART,LOAD,SHOW,VMS,REPEATS,KINDS,IMAGE,QUICK unshare -nm"
fi
exec $own env "PATH=$PATH" bash "$0" --inside "$@"
