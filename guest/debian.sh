#!/bin/bash
# Builds a disk image with a complete Debian system for a VM.
# Result: guest/out/debian.img
#
# Run it with: make debian      (it asks for your password)
# Needs:       sudo apt install debootstrap debian-archive-keyring e2fsprogs
#
#   SIZE=8G          size of the disk (default 4G). Only used space is taken.
#   PACKAGES=a,b     more packages to install
#   SSH_KEY=FILE     public key that may log in as root over the network
#   DISTRO=ubuntu    Ubuntu 24.04 instead of Debian 12
#   MIRROR=URL       another server to download from
#
# On the console, you are logged in as root without a password. Over the
# network, only the key above can log in.
set -euo pipefail
cd "$(dirname "$0")"
PATH=$PATH:/usr/sbin:/sbin

if [ "$(id -u)" -ne 0 ]; then
    echo "This needs root rights. Run: make debian"
    exit 1
fi
# In a mount space of our own, nothing can stay mounted after an error.
if [ "${VMM_OWN_MOUNTS:-}" != 1 ]; then
    VMM_OWN_MOUNTS=1 exec unshare -m bash "$PWD/debian.sh" "$@"
fi

size=${SIZE:-4G}
distro=${DISTRO:-debian}
packages=systemd-sysv,udev,dbus,iproute2,iputils-ping,ca-certificates,curl
packages+=,less,nano,procps,openssh-server
packages+=,redis-server,redis-tools,nginx,apache2-utils,postgresql
packages+=,postgresql-contrib${PACKAGES:+,$PACKAGES}
case $distro in
debian)
    suite=bookworm
    mirror=${MIRROR:-http://deb.debian.org/debian}
    keys=/usr/share/keyrings/debian-archive-keyring.gpg
    parts=main ;;
ubuntu)
    suite=noble
    mirror=${MIRROR:-http://archive.ubuntu.com/ubuntu}
    keys=/usr/share/keyrings/ubuntu-archive-keyring.gpg
    parts=main,universe ;;
*)
    echo "DISTRO must be debian or ubuntu"
    exit 1 ;;
esac
for tool in debootstrap mkfs.ext4; do
    command -v "$tool" >/dev/null || {
        echo "missing program: $tool"
        echo "Run: sudo apt install debootstrap e2fsprogs"
        exit 1
    }
done
# The signature of every package list is checked with these keys.
[ -f "$keys" ] || {
    echo "The keys of $distro are missing. Run:"
    echo "  sudo apt install $distro-archive-keyring || sudo apt install $distro-keyring"
    exit 1
}
if [ -n "${SSH_KEY:-}" ] && ! ssh-keygen -l -f "$SSH_KEY" >/dev/null 2>&1; then
    echo "This is not a public SSH key: $SSH_KEY"
    exit 1
fi

# Downloaded packages are kept, so a second try does not start from zero.
cache=$PWD/work/$distro-packages
mkdir -p out work "$cache"
# Without this, one stuck download would block everything for 15 minutes.
printf 'timeout = 20\ntries = 10\nwaitretry = 3\n' >"$cache/wgetrc"
export WGETRC=$cache/wgetrc
root=$(mktemp -d "$PWD/work/$distro.XXXXXX")
chmod 755 "$root"                          # it becomes "/" of the system
image=$PWD/out/$distro.img
trap 'umount "$root/proc" 2>/dev/null || true; rm -rf --one-file-system "$root" "$root.log" "$image.tmp"' EXIT

echo "Downloading and installing $distro $suite (some minutes)..."
debootstrap --variant=minbase --keyring="$keys" --components="$parts" \
    --cache-dir="$cache" --include="$packages" "$suite" "$root" "$mirror" \
    2>&1 | tee "$root.log" | awk '
        /^I: Retrieving / { n++; printf "\r  downloaded %d packages ", n }
        /^I: Installing core/ { printf "\n  installing...\n" }
        { fflush() }' || {
    echo
    tail -n 20 "$root.log" "$root/debootstrap/debootstrap.log" 2>/dev/null
    echo "The installation failed."
    exit 1
}
rm -f "$root.log"

echo "Preparing the system..."
# The database is not always created during this kind of installation.
version=$(ls "$root/usr/lib/postgresql")
if [ ! -d "$root/etc/postgresql/$version/main" ]; then
    mount -t proc proc "$root/proc"
    chroot "$root" pg_createcluster --locale C.UTF-8 "$version" main \
        >"$root/tmp/cluster" 2>&1 || { cat "$root/tmp/cluster"; exit 1; }
    umount "$root/proc"
    rm -f "$root/tmp/cluster"
fi
put() { mkdir -p "$(dirname "$root/$1")"; cat >"$root/$1"; }

echo "/dev/vda / ext4 defaults,noatime 0 1" | put etc/fstab
echo "127.0.0.1 localhost" | put etc/hosts
# The name, address and name server come from the kernel's command line.
rm -f "$root/etc/hostname" "$root/etc/resolv.conf"
ln -s /proc/net/pnp "$root/etc/resolv.conf"
ln -sf /dev/null "$root/etc/systemd/network/99-default.link"   # keep "eth0"
echo "kernel.sysrq = 1" | put etc/sysctl.d/99-vmm.conf        # for vmm stop

put etc/systemd/system/vmm-name.service <<'X'
[Unit]
Description=Take the name of the VM from the kernel command line
DefaultDependencies=no
Before=sysinit.target
ConditionKernelCommandLine=vmm.name
[Service]
Type=oneshot
ExecStart=/bin/sh -c 'sed -n "s/.*vmm\\.name=\\([^ ]*\\).*/\\1/p" /proc/cmdline >/proc/sys/kernel/hostname'
[Install]
WantedBy=sysinit.target
X

# Our VM has no power button and cannot turn itself off. It ends when the
# guest restarts, so "poweroff" has to do that at the very end.
for unit in poweroff halt; do
    put "etc/systemd/system/systemd-$unit.service.d/vmm.conf" <<'X'
[Unit]
SuccessAction=
SuccessAction=reboot-force
X
done

put etc/systemd/system/serial-getty@ttyS0.service.d/vmm.conf <<'X'
[Service]
ExecStart=
ExecStart=-/sbin/agetty --autologin root --keep-baud 115200 - $TERM
X

# "vmm run --cmd vmm.run=FILE" runs a program and then stops the VM, as in
# our tiny system.
put usr/local/sbin/vmm-run-program <<'X'
#!/bin/sh
for word in $(cat /proc/cmdline); do
    case $word in vmm.run=*) program=${word#vmm.run=} ;; esac
done
echo "vmm guest: running $program"
sh "$program"
echo "vmm guest: finished with code $?"
systemctl --no-block poweroff
X
chmod 755 "$root/usr/local/sbin/vmm-run-program"
put etc/systemd/system/vmm-run-program.service <<'X'
[Unit]
Description=Run the program named on the kernel command line
ConditionKernelCommandLine=vmm.run
After=network.target redis-server.service nginx.service postgresql.service
After=postgresql@15-main.service postgresql@16-main.service
[Service]
Type=oneshot
TimeoutStartSec=infinity
StandardOutput=tty
StandardError=tty
TTYPath=/dev/console
ExecStart=/usr/local/sbin/vmm-run-program
[Install]
WantedBy=multi-user.target
X
for unit in vmm-name vmm-run-program; do
    chroot "$root" systemctl enable "$unit.service" >/dev/null 2>&1
done
chroot "$root" systemctl enable serial-getty@ttyS0.service >/dev/null 2>&1

chroot "$root" passwd -l root >/dev/null
echo "PasswordAuthentication no" | put etc/ssh/sshd_config.d/vmm.conf
# Every VM must make keys of its own at its first start.
rm -f "$root"/etc/ssh/ssh_host_*
put etc/systemd/system/vmm-ssh-keys.service <<'X'
[Unit]
Description=Create the SSH keys of this VM
Before=ssh.service
ConditionPathExists=!/etc/ssh/ssh_host_ed25519_key
[Service]
Type=oneshot
ExecStart=/usr/bin/ssh-keygen -A
[Install]
WantedBy=multi-user.target
X
chroot "$root" systemctl enable vmm-ssh-keys.service >/dev/null 2>&1
if [ -n "${SSH_KEY:-}" ]; then
    install -d -m 700 "$root/root/.ssh"
    install -m 600 "$SSH_KEY" "$root/root/.ssh/authorized_keys"
fi
: >"$root/etc/machine-id"                 # also different for every VM
install -m 755 debian-apptest.sh "$root/root/apptest.sh"
rm -rf "$root"/var/cache/apt/archives/*.deb "$root"/var/lib/apt/lists/*

echo "Writing the disk image..."
rm -f "$image.tmp"
truncate -s "$size" "$image.tmp"
mkfs.ext4 -q -F -L "$distro" -d "$root" "$image.tmp"
[ -n "${SUDO_UID:-}" ] && chown "$SUDO_UID:${SUDO_GID:-$SUDO_UID}" "$image.tmp"
mv "$image.tmp" "$image"
echo "Finished: guest/out/$distro.img, $(du -h "$image" | cut -f1) used of $size"
