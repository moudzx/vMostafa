# Milestone 3: Boot Linux

**Goal:** boot an unmodified Linux kernel to a shell that you can type in.

Until now, the hypervisor ran only code we wrote ourselves. If the hypervisor
and the test OS shared a wrong idea about how a PC works, both would agree and
no test would notice. Linux knows nothing about us, so it is an independent
check.

This completes version 0.1 of the design document.

## What changed since milestone 2

| | Milestone 2 | Milestone 3 |
|---|---|---|
| Guests | Our test OS | Our test OS and Linux |
| Serial port | Output only | A complete 16550A chip with input and interrupts |
| CPU description | Copied from the host | Corrected to describe one CPU |
| Missing devices | An error | Linux sees an empty address, as on a real PC |

## How Linux starts

A normal PC runs firmware, then a bootloader, then a small 16-bit part of the
kernel. The kernel also has a documented 64-bit entry point, so the hypervisor
skips all of those steps.

| Step | Where | What happens |
|---|---|---|
| 1 | `core/linux.c` | Checks the kernel's header: version, 64-bit, size |
| 2 | `core/linux.c` | Copies the kernel to the address it prefers |
| 3 | `core/linux.c` | Puts the initramfs near the top of memory |
| 4 | `core/linux.c` | Writes the command line, memory map and MP table |
| 5 | `core/boot.c` | Sets the CPU to 64-bit mode, as for the test OS |
| 6 | Linux | Unpacks itself and starts its drivers |
| 7 | `guest/init` | Prepares a tiny system and opens a shell |

### What Linux needs to be told

- **The memory map (E820)** lists which addresses are RAM.
- **The MP table** says that there is one CPU, and which interrupt line belongs
  to which device. Modern PCs use ACPI for this. The MP table is older, and
  much simpler to write.
- **The command line** says to use the serial port as the console.

## The serial port

Linux already has a driver for the 16550A, the chip behind COM1 in every PC.
Our version keeps the same registers, so Linux cannot tell the difference.

**Output** is easy: each character causes a VM exit, and we print it.

**Input** needs a second thread, because the virtual CPU may be asleep when a
key is pressed:

```text
keyboard  ->  input thread  ->  1,024-byte buffer  ->  interrupt line 4
                                                             |
guest reads the character  <-  Linux driver  <-  CPU wakes up
```

If the guest does not collect its input, the thread waits. No characters are
lost.

While Linux runs in a terminal, every key goes to the guest. That is why
Ctrl-C stops a program *inside* the VM. Ctrl-A followed by X stops the VM
itself. The terminal settings are always restored at the end.

## Describing the CPU

KVM reports what the host's CPU can do. Part of that answer describes a chip
with many cores, and even which core we happen to run on. For a VM with one
CPU, that is wrong, so `fix_cpuid` in `core/vm.c` corrects it. It also hides
the difference between performance and efficiency cores, which laptop CPUs
often have.

## Turning the VM off

Our VM has no power button. When Linux restarts the computer, it sends a
command to the keyboard controller. The hypervisor sees that command and ends
the VM. A kernel panic does the same after one second, so a crashed guest does
not hang forever.

## The guest system

| File | Size | Content |
|---|---|---|
| `guest/out/bzImage` | 2.0 MB | Linux 6.8.12, with only the options in `guest/linux.config` |
| `guest/out/initramfs.cpio.gz` | 1.1 MB | BusyBox, which provides `sh`, `ls`, `cat` and many other commands, plus our `init` |

`make guest` builds both. The script starts from the smallest configuration
Linux offers, adds our options, and stops if one of them was not accepted.

## Tests

Run them with `make test`. The numbers refer to the design document.

| Test | What it checks |
|---|---|
| T1.2 | Linux runs its own checks with 64 MB, 256 MB, 1 GB and 3 GB |
| T1.2 | Typing works, 5,000 characters arrive complete, and `exit` stops the VM |
| T1.2 | 95 of 100 boots reach the first program and stop within 1 second |
| T1.3 | 1,000 VMs start and stop, and nothing is left behind |
| T1.5 | 30 damaged or wrong files are refused |
| Stopping | A VM can be stopped from outside, and a kernel panic ends it |

The boot time includes starting the hypervisor and shutting Linux down, so the
real time to the first program is shorter.

| Machine | CPU | Result | Date |
|---|---|---|---|
| Laptop | 13th Gen Intel Core i7-13620H | All tests passed | 26 December 2026 |
| Emulated machine (QEMU) | AMD EPYC model | Passed, with fewer repeats and without the boot time limit | 26 December 2026 |

**Boot time on the laptop:** half of 100 boots finished within 90 ms, and 95
of them within 100 ms. The target was 1,000 ms. The emulated machine is far
too slow to judge this.

An unmodified Ubuntu kernel (7.0.0-56-generic) also booted there with our
initramfs, and passed the same checks.

## Problems found on the way

**A kernel that could not move.** The loader first put every kernel at 1 MB.
Our small kernel is built to run at one fixed address, so that failed. The
loader now uses the address the kernel asks for, which works for both kinds.

**One second of silence.** Linux spent about a second looking for a keyboard
controller. Our VM does not have one, so the driver is now left out.

**A false alarm.** The guest searched its own log for the word "BUG", and
found "AMD Zen1 DIV0 bug detected". That is a normal note about the CPU. The
check now looks for real kernel error messages only.

**A test that was too strict.** On the laptop, one check failed: it wanted
Linux to use the KVM clock. That CPU has a built-in counter that never changes
speed, and Linux then prefers the counter on purpose, because it is faster to
read. The VM was right and the test was wrong. The check now accepts both
clocks. Snapshots and migration (milestones 6 and 7) must therefore save the
counter too, not only the KVM clock.

## Limits

- One virtual CPU and at most 3 GB of memory
- No disk and no network, so nothing in the guest is saved
- Not safe for running hostile code

## Next

Milestone 4 adds a virtual disk. See [all milestones](milestones.md).
