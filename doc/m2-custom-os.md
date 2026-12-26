# Milestone 2: Custom OS

**Goal:** boot an operating system of our own, in 64-bit mode, and use it to
check that the virtual machine behaves like a real PC.

The OS contains no Linux code and no C library. It is small on purpose: when
a test fails, there is little code to search. It is called the *test OS*,
because its job is to test the hypervisor.

## What changed since milestone 1

| | Milestone 1 | Milestone 2 |
|---|---|---|
| Guest | 10 bytes of machine code | A 16 KB operating system |
| CPU mode | 16-bit | 64-bit, with page tables |
| Memory | 1 MB | 16 MB to 3 GB |
| Interrupts | None | Interrupt chips and a timer, provided by KVM |
| Talking to the host | One output port | Serial port, result port and hypercalls |

The hypervisor moved from one file into five. The milestone 1 programs still
work and are still tested.

## How the OS starts

A normal PC starts in 16-bit mode, and a bootloader switches it to 64-bit
mode step by step. The hypervisor can set the CPU's registers directly, so we
skip all of that.

| Step | Where | What happens |
|---|---|---|
| 1 | `core/boot.c` | Checks the image: its size, version and checksum |
| 2 | `core/boot.c` | Copies it to 1 MB in guest memory |
| 3 | `core/boot.c` | Writes the command line, segment table and page tables |
| 4 | `core/boot.c` | Sets the registers for 64-bit mode |
| 5 | `testos/boot.S` | Sets up a stack, clears memory and calls C code |
| 6 | `testos/main.c` | Prepares exceptions, memory and the timer |
| 7 | `testos/main.c` | Runs the program named on the command line |

## Guest memory at startup

| Address | Content |
|---|---|
| `0x00000500` | Segment table |
| `0x00007000` | Boot information: memory size and command line address |
| `0x00008FF0` | Stack for the first instructions, growing down |
| `0x00009000` – `0x0000BFFF` | First page tables, covering 1 GB |
| `0x00020000` | Command line |
| `0x00100000` | The OS image. It must end below 4 MB. |

The OS then builds its own, stricter page tables and stops using the first
ones.

## Memory protection

| Memory | Read | Write | Run as code |
|---|---|---|---|
| Code | Yes | No | Yes |
| Constants | Yes | No | No |
| Data, stack and free memory | Yes | Yes | No |
| Page 0 | No | No | No |
| Page below the stack | No | No | No |

Page 0 is left unmapped so that using a NULL pointer causes a fault. The page
below the stack does the same for a stack overflow.

## Exceptions and interrupts

An **exception** comes from the running code, such as a division by zero. An
**interrupt** comes from a device, here the timer, 100 times a second.

Both work the same way. The CPU looks up a table with 256 entries, and jumps
to a small stub in `boot.S`. The stub saves all registers, calls
`interrupt_dispatch` in `interrupts.c`, then restores them.

A stack overflow needs special care. The CPU cannot save anything on a full
stack, so it raises a *double fault*. That exception has its own emergency
stack, which is why the OS can still print a report.

## Talking to the hypervisor

| Port | Use |
|---|---|
| `0x3F8` | Serial port: text output |
| `0x600` | Result: 0 passed, anything else failed |
| `0x604` | Hypercall: the address of a request in guest memory |

| Hypercall | Answer |
|---|---|
| `HC_VERSION` | Version of the interface |
| `HC_TIME_NS` | The host's clock, in nanoseconds |
| `HC_PRINT` | Prints a block of text in one VM exit |

Hypercalls use an I/O port because KVM handles the CPU's own `vmcall`
instruction itself.

**The host never trusts the guest.** It checks that every address lies inside
guest memory, with arithmetic that cannot overflow. It also copies a request
once and uses only the copy, so the guest cannot change it after the check.

## Tests

Run them with `make test`. The numbers refer to the design document.

| Test | What it checks |
|---|---|
| T1.1 | The self-test passes with 16 MB, 64 MB and 3 GB, and 100 times in a row |
| T1.4 | Five kinds of crash are reported, while another VM counts without a gap |
| T1.5 | 50 damaged or wrong kernel files are refused |
| Programs | `memcheck` and `cpu_burn` finish, and unknown programs are refused |
| Options | Wrong command line options are refused |

All tests passed on:

| Machine | CPU | Virtualization | Date |
|---|---|---|---|
| Laptop | 13th Gen Intel Core i7-13620H | VT-x | 26 December 2026 |
| Emulated machine (QEMU) | AMD EPYC model | AMD-V | 26 December 2026 |

On the emulated machine, the 64-bit tests passed with KVM's nested paging
both on and off. It has not been tested on a physical AMD CPU.

## Problems found on the way

**A test that never ended.** The timer test measures how long a calculation
takes. The compiler moved the calculation out of the measured section, so the
measured time was always zero and the loop never stopped. Compiler barriers
in `mix` now keep the work in place.

**A frozen emulator.** During that endless loop, the whole emulated machine
froze once, including a clock running beside it. A shorter run of the same
loop was stopped correctly by the timeout, so the emulator is the likely
cause.

## Limits

- One virtual CPU and at most 3 GB of memory
- No disk, no network and no keyboard input
- Only our own OS can boot. Linux comes in milestone 3.
- Not safe for running hostile code

## Next

Milestone 3 boots an unmodified Linux kernel to a text shell. See
[all milestones](milestones.md).
