# Changes

## Not released yet

**New**

- `vmm snapshot` saves a running VM to a file, and `vmm restore` continues it.
- `vmm migrate` moves a running VM to another host. A controller makes sure
  that it never runs twice. New commands: `controller`, `host` and `hosts`.

**Fixed**

- `vmm network down` could refuse for up to a second after the last VM had
  ended.

## v0.2: disk, network and commands (27 December 2026)

VMs are now useful for real work. A complete Debian with Redis, Nginx and
PostgreSQL runs in one.

**New**

- Virtual disks (virtio-blk) with direct access and `io_uring`. Saved data
  survives when the VM is killed.
- A virtual network card (virtio-net). VMs reach each other, the host and the
  internet. Other computers cannot connect to them.
- The `vmm` command: VMs run in the background and can be listed, paused,
  resumed, stopped, started again and deleted.
- `vmm stop` saves the disks and turns Linux off, even if its programs hang.
- A limit for the CPU time of a VM.
- `make debian` builds a disk image with Debian 12 or Ubuntu 24.04.
- The test OS has its own drivers for disk and network, and programs that
  attack both devices.

**Measured** on a laptop with an Intel Core i7-13620H, against QEMU 8.2.2
without vhost:

- Disk: 84% to 100% of QEMU's speed
- Network: 97% from the VM to the host, 119% in the other direction
- Extra memory per VM: 4.2 MB, compared with 41 to 43 MB

With vhost, QEMU has a faster network than we do. The details, and what was
not tested, are in [the release tests](doc/v0.2-release-tests.md).

**Known limits**

- One virtual CPU per VM, and at most 3 GB of memory
- Raw disk images only, IPv4 only, one network card
- After each start of the computer, run `sudo vmm network up` again
- Tested on Intel. AMD was tested only on an emulated processor.

## v0.1: boot Linux (26 December 2026)

- Boots an unmodified Linux kernel in about 100 ms, with a text console
- A small 64-bit test OS, written from scratch
