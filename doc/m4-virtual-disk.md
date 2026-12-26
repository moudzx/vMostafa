# Milestone 4: Virtual disk

**Goal:** give the VM a disk, so that files survive after it stops.

This is the first device that is fast, works in parallel with the guest, and
lets the guest tell the hypervisor which memory to use. That makes it the
first device a hostile guest could attack.

## Try it

```bash
make linux
echo hello > /disk/note     # inside the VM
poweroff                    # stop the VM
make linux                  # start it again
cat /disk/note              # hello
```

The files are in `disk.img`, a normal file on your computer. Delete it to
start with an empty disk.

## What changed since milestone 3

| | Milestone 3 | Milestone 4 |
|---|---|---|
| Files in the guest | Lost when the VM stops | Kept in an image file |
| Devices | Serial port | Serial port and up to 4 virtio disks |
| Threads | CPU and keyboard | One more for each disk |
| Linux can start from | An initramfs | An initramfs or a disk |

## How virtio works

A real disk controller is slow to imitate, because its driver uses many
registers, and each access stops the virtual CPU. **virtio** is a standard for
devices that know they are virtual. Linux already has the drivers.

The guest and the device share a **queue** in guest memory. It has three parts:

| Part | Written by | Content |
|---|---|---|
| Descriptors | Guest | Pieces of memory: address, length, direction |
| Available ring | Guest | Requests that wait for the device |
| Used ring | Device | Requests that are finished |

One request, from start to finish:

```text
guest writes a request into the queue, and notifies the device
     |  KVM passes this on without stopping the CPU for our code
disk thread reads the queue, and checks every address
     |  io_uring
host kernel reads or writes the image file, directly to guest memory
     |
disk thread writes the result into the queue, and interrupts the guest
```

The data is never copied by the hypervisor. The guest keeps running while the
disk works.

## When is data safe?

Two different things can go wrong:

- **The hypervisor is killed.** Data that Linux on the host already accepted
  is not affected.
- **The host loses power.** Data that is only in the host's memory is lost.

A guest protects itself by sending a **flush**. The hypervisor answers it only
after `fdatasync` has finished, so the data has then left the host's memory.
A guest that does not support flush gets that guarantee for every write.

## Never trust the guest

Everything in the queue comes from the guest, and it may be wrong on purpose.

- Every address and length is checked against guest memory before use.
- Each value is copied once, and then checked. Otherwise the guest could
  change it between the check and the use.
- Loops of descriptors, indexes that jump and requests sent twice put the
  device into an error state. The guest can only reset it.
- 1 MB on both sides of guest memory is blocked, so a mistake in our own code
  would crash instead of reading something secret.

## Code

| File | Content |
|---|---|
| `core/virtio.c` | Registers and queues, shared by all virtio devices |
| `core/disk.c` | The disk: requests, the thread, and the image file |
| `core/uring.c` | `io_uring` without a library |
| `testos/disk.c` | A driver, written from the standard and not from our device |
| `testos/disktest.c` | Test programs, including the hostile driver |

An image file is locked while a VM uses it. Two VMs can share it only if both
use it read-only (`--disk FILE,ro`).

## Tests

Run them with `make test`. The numbers refer to the design document.

| Test | What it checks |
|---|---|
| T2.1 | 4 GB of mixed reads and writes, every block compared |
| T2.2 | The VM is killed 200 times while writing, and no saved block is lost |
| T2.6 | A hostile driver breaks the rules 8,000 times, and the disk still works |
| Linux | Files survive a restart, and `e2fsck` finds no error |
| Linux | Killed 20 times while saving files, and all saved files are intact |
| Linux | Starts from a disk without an initramfs |
| Wrong use | Shared disks and 6 wrong images are refused |

The design document asks for more in two tests. They take long, so run them
once before a release:

```bash
VERIFY_MB=100000 bash tests/m4.sh    # T2.1 with 100 GB
make fuzz MINUTES=60                 # T2.6 for one hour
```

The first one writes about 50 GB to your SSD. `make fuzz` uses a build that
stops at the first memory error.

### Results

| Machine | CPU | Result | Date |
|---|---|---|---|
| Laptop | 13th Gen Intel Core i7-13620H | All tests passed | 26 December 2026 |
| Emulated machine (QEMU) | AMD EPYC model | Passed, with fewer repeats | 26 December 2026 |

**Power cut.** Killing the VM does not show what happens when the host loses
power. So the whole emulated machine was killed 4 times while a VM was
writing, and started again. All 2,719 saved blocks were there. As a check of
the test itself, a changed hypervisor that answered flushes without saving
lost every block. This test is not part of `make test`, and it was not done
with a real power cut.

**Killed while writing.** On the laptop, all 28,567 saved blocks were there
after 200 kills, and all 618 saved files after 20 kills of Linux.

**Attacks.** On the laptop, 693,500 attacks in 5 minutes on the build with
memory checks found no error. The full hour has not been run yet, and neither
has the 100 GB test. Both are planned for the release of v0.2.

**Speed on the laptop.** With 16 requests at a time, the test OS did 137,170
random 4 KB reads and 184,265 random 4 KB writes per second. This is one short
run on a 64 MB image, so it says little about large disks. It is not compared
with QEMU yet.

**Boot time on the laptop.** 95 of 100 boots of Linux finished within 110 ms.
It was 100 ms in milestone 3, before the kernel had disk drivers.

## Problems found on the way

**A wrong length.** The device reports how many bytes it wrote. For the
request that asks for the disk's name, it forgot to count the name. Linux
ignores this number, but our own driver checks it.

**A memory check with the wrong shape.** The kernel grew by 0.5 MB with the
disk drivers, and the check "at least 80% of the memory is there" then failed
with 64 MB. The kernel needs a fixed amount, not a percentage. The check now
allows 16 MB and 3%, which is also stricter for large VMs.

## Limits

- Raw images only, up to 4 disks, one queue for each
- Discarding unused blocks is not supported, so an image never shrinks
- Virtual disks cannot be added while the VM runs
- No network

## Next

Milestone 5 adds a network card and the `vmm` command. See
[all milestones](milestones.md).
