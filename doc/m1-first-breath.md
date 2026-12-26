# Milestone 1: First breath

**Goal:** create a virtual machine, run a few instructions in it, and print
one character.

This is the smallest program that contains the central idea of every
hypervisor: let the guest run on the real CPU, and take over when it needs
something from the outside.

## The idea: VM exits

The guest runs directly on the CPU in a special guest mode. It has no
screen, so when it tries to print, the CPU pauses it and gives control back
to our program. That pause is called a **VM exit**.

```text
guest                            vmm-run
-----                            -------
write 'A' to port 0x3F8   --->   print 'A'
                          <---   continue
write newline to 0x3F8    --->   print a newline
                          <---   continue
halt                      --->   stop the VM
```

That makes 3 VM exits, which is the number shown at the end of the output.
The count covers exits that reach our program. KVM also handles some exits
inside the Linux kernel, and those are not included.

## What happens, step by step

All code is in [`core/main.c`](../core/main.c).

| Step | Function | What it does |
|---|---|---|
| 1 | `vm_create` | Opens `/dev/kvm` and checks the API version |
| 2 | `vm_create` | Creates the VM and gives it 1 MB of memory |
| 3 | `vm_create` | Creates one virtual CPU, and maps the page KVM uses to report exits |
| 4 | `vm_load` | Copies the guest program into guest memory |
| 5 | `vcpu_init` | Sets the registers, so the CPU starts at our program |
| 6 | `start_timeout` | Limits the guest to 3 seconds |
| 7 | `vm_run` | Runs the guest and handles each exit |

## Guest memory

| Address | Content |
|---|---|
| `0x0000` – `0x03FF` | Exception table: 256 entries of 4 bytes |
| `0x0500` | Handler that reports any CPU exception |
| `0x1000` | The guest program |
| `0x7000` | Top of the stack, which grows down |
| `0x100000` | End of memory (1 MB) |

## I/O ports

| Port | Use |
|---|---|
| `0x3F8` | Serial port: text from the guest |
| `0x600` | The guest reports that it crashed |

## Details worth knowing

**Why `cs.base` is changed.** A new x86 CPU starts near the top of its
address space, where a PC has its firmware. We have no firmware, so
`vcpu_init` sets the code segment to 0 and the instruction pointer to
`0x1000`.

**Why the guest is 16-bit.** That is the mode in which an x86 CPU starts. It
needs no page tables, so it is the shortest path to a running guest.

**Why there is an exception table.** Without one, an invalid instruction
would make the CPU jump to address 0 and run whatever is there, possibly
forever. Every entry points to a small handler that reports the crash.

**How the timeout works.** An alarm signal makes `KVM_RUN` return. The
handler also sets `immediate_exit`, which covers a signal that arrives just
before `KVM_RUN` is called.

**What isolation looks like.** The guest can only reach the memory we gave
it. When it reads address `0x100000`, just past the end, KVM stops it and
reports the address.

## Tests

Run them with `make test`.

| Check | Expected |
|---|---|
| Prints A and stops | Exit code 0 after 3 VM exits |
| Invalid instruction | Reported at `0000:1000` |
| Memory outside the VM | Reported at address `0x100000` |
| Endless loop | Stopped by the timeout |
| Wrong usage | Refused with exit code 2 |
| 100 runs in a row | All succeed |

All six checks passed on:

| Machine | CPU | Virtualization | Date |
|---|---|---|---|
| Laptop | 13th Gen Intel Core i7-13620H | VT-x | 26 December 2026 |
| Emulated machine (QEMU) | AMD EPYC model | AMD-V | 26 December 2026 |

It has not been tested on a physical AMD CPU.

## Limits

- One virtual CPU, 1 MB of memory and 16-bit guests only
- The only device is a serial port that the guest can write to
- Not safe for running hostile code

## Next

Milestone 2 replaces these few bytes with a small 64-bit operating system.
See [all milestones](milestones.md).
