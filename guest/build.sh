#!/bin/bash
# Builds the Linux kernel and the tiny root system that run inside the VM.
# Result: guest/out/bzImage and guest/out/initramfs.cpio.gz
#
# Needs these packages on Ubuntu, Debian or Linux Mint:
#   sudo apt install build-essential flex bison bc libelf-dev libssl-dev \
#                    busybox-static
#
# The kernel source comes from the Ubuntu package linux-source-6.8.0. To use
# another source, unpack it and run:  LINUX=/path/to/linux bash guest/build.sh
set -euo pipefail
cd "$(dirname "$0")"
guest=$PWD
out=$guest/out
work=$guest/work
package=linux-source-6.8.0

for tool in flex bison bc gcc make tar file; do
    command -v "$tool" >/dev/null || { echo "missing program: $tool"; exit 1; }
done
busybox=${BUSYBOX:-$(command -v busybox || true)}
if [ -z "$busybox" ] || ! file -L "$busybox" | grep -q "statically linked"; then
    echo "missing a static busybox: sudo apt install busybox-static"
    exit 1
fi
mkdir -p "$out" "$work"

# --- Source --------------------------------------------------------------
if [ -z "${LINUX:-}" ]; then
    LINUX=$work/$package
    if [ ! -f "$LINUX/Makefile" ]; then
        echo "Downloading the kernel source..."
        (cd "$work" && apt-get download "$package")
        rm -rf "$work/deb"
        dpkg-deb -x "$work/$package"_*.deb "$work/deb"
        tar -C "$work" -xf "$(find "$work/deb" -name "$package.tar.*" -type f)"
        rm -rf "$work/deb"
    fi
fi

# --- Kernel --------------------------------------------------------------
echo "Configuring..."
make -s -C "$LINUX" O="$work/build" tinyconfig
"$LINUX/scripts/kconfig/merge_config.sh" -m -O "$work/build" \
    "$work/build/.config" "$guest/linux.config" >/dev/null
make -s -C "$LINUX" O="$work/build" olddefconfig

# Every option we asked for must really be on.
while read -r line; do
    # An option that depends on another one that is off may be left out.
    case $line in
    "# "*) name=${line#\# } name=${name%% *}
           ! grep -q "^$name=" "$work/build/.config" ;;
    *)     grep -qxF "$line" "$work/build/.config" ;;
    esac ||
        { echo "option was not accepted: $line"; exit 1; }
done < <(grep -E '^(# )?CONFIG_' "$guest/linux.config" | grep -E '=|is not set')

echo "Building the kernel (a few minutes)..."
make -s -C "$LINUX" O="$work/build" -j"$(nproc)" bzImage \
    KBUILD_BUILD_USER=vmm KBUILD_BUILD_HOST=vmm
cp "$work/build/arch/x86/boot/bzImage" "$out/bzImage"

# --- Root system ---------------------------------------------------------
# The kernel's own tool writes the archive, so no root rights are needed to
# create the console device.
gcc -O2 -o "$work/gen_init_cpio" "$LINUX/usr/gen_init_cpio.c"
cat >"$work/files" <<X
dir /bin 0755 0 0
dir /dev 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /init $guest/init 0755 0 0
file /bin/busybox $busybox 0755 0 0
slink /bin/sh busybox 0777 0 0
X
"$work/gen_init_cpio" "$work/files" | gzip -9n >"$out/initramfs.cpio.gz"

ls -l "$out"
