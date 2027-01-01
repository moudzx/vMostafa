# How vMostafa was built

This is the technical history of the project, with all milestones in one file. Each
one says what it wanted, how it works, how it was tested, what went wrong on the way,
and what its limits are.

To use the project, read the [README](../README.md). All commands are in
[Commands](commands.md).

**How to read it:** the numbers and limits are from the day on which a milestone was
finished. The [final report](final-report.md) has the latest ones. Commands have the
names that they have today: until v0.5, `vmostafa` was called `vmm`. Test numbers such
as T3.5 come from the [design document](design-document.pdf).

## All milestones

| # | Milestone | What it's about | Size | Lines of code |
|---|---|---|---|---|
| | **v0.1: Tiny VMM** | | | |
| 1 | [First breath](#milestone-1-first-breath) | A VM runs a few instructions and prints one character | Small | 200 |
| 2 | [Custom OS](#milestone-2-custom-os) | 64-bit mode, exceptions, timer, memory, test programs | Large | 2,000 |
| 3 | [Boot Linux](#milestone-3-boot-linux) | Load a real kernel and reach a text shell | Medium | 1,000 |
| | **v0.2: Devices** | | | |
| 4 | [Virtual disk](#milestone-4-virtual-disk) | Virtio queue, safe reads and writes | Large | 1,500 |
| 5 | [Network and command line](#milestone-5-network-and-command-line) | Virtio network, several VMs, `vmostafa` commands | Large | 2,000 |
| | **v0.3: Migration** | | | |
| 6 | [Snapshots](#milestone-6-snapshots) | Save a running VM and restore it exactly | Medium | 1,200 |
| 7 | [Live migration](#milestone-7-live-migration) | Move a running VM, and survive any failure halfway | Very large | 3,000 |
| | **v0.4: Detection** | | | |
| 8 | [Fault lab](#milestone-8-fault-lab) | Three simulated hosts that you can make sick | Medium | 1,500 |
| 9 | [Rules and automatic moves](#milestone-9-rules-and-automatic-moves) | Measure, find the sick host, move its VMs | Large | 2,000 |
| | **v0.5: ML** | | | |
| 10 | [ML detector](#milestone-10-how-slow-is-a-vm) | Collect data, train, run in C, compare with rules | Large | 2,000 |
| | **v1.0: Product** | | | |
| 11 | [Dashboard and security](#milestone-11-dashboard-and-security) | Web dashboard, encryption, sandboxing | Large | 2,500 |
| 11b | [A window](#milestone-11b-a-window-for-vmostafa) | Manage VMs, the lab and sick hosts without the terminal | Medium | 2,000 |
| 12 | [Final proof](#milestone-12-final-proof) | Long tests, QEMU comparison, guide, [final report](final-report.md) | Medium | 1,000 |

*Line counts are rough estimates, including tests.*

Between milestones 5 and 6, v0.2 had [release tests](#release-tests-for-v02) of its own.

## Milestone 1: First breath

**Goal:** create a virtual machine, run a few instructions in it, and print
one character.

This is the smallest program that contains the central idea of every
hypervisor: let the guest run on the real CPU, and take over when it needs
something from the outside.

### The idea: VM exits

The guest runs directly on the CPU in a special guest mode. It has no
screen, so when it tries to print, the CPU pauses it and gives control back
to our program. That pause is called a **VM exit**.

```text
guest                            vmostafa-run
-----                            ------------
write 'A' to port 0x3F8   --->   print 'A'
                          <---   continue
write newline to 0x3F8    --->   print a newline
                          <---   continue
halt                      --->   stop the VM
```

That makes 3 VM exits, which is the number shown at the end of the output.
The count covers exits that reach our program. KVM also handles some exits
inside the Linux kernel, and those are not included.

### What happens, step by step

At that time, all code was in one file. Today, the programs are in `core/demo.c`,
and `core/vm.c` creates the VM.

| Step | Function | What it does |
|---|---|---|
| 1 | `vm_create` | Opens `/dev/kvm` and checks the API version |
| 2 | `vm_create` | Creates the VM and gives it 1 MB of memory |
| 3 | `vm_create` | Creates one virtual CPU, and maps the page KVM uses to report exits |
| 4 | `vm_load` | Copies the guest program into guest memory |
| 5 | `vcpu_init` | Sets the registers, so the CPU starts at our program |
| 6 | `start_timeout` | Limits the guest to 3 seconds |
| 7 | `vm_run` | Runs the guest and handles each exit |

### Guest memory

| Address | Content |
|---|---|
| `0x0000` – `0x03FF` | Exception table: 256 entries of 4 bytes |
| `0x0500` | Handler that reports any CPU exception |
| `0x1000` | The guest program |
| `0x7000` | Top of the stack, which grows down |
| `0x100000` | End of memory (1 MB) |

### I/O ports

| Port | Use |
|---|---|
| `0x3F8` | Serial port: text from the guest |
| `0x600` | The guest reports that it crashed |

### Details worth knowing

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

### Tests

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

### Limits

- One virtual CPU, 1 MB of memory and 16-bit guests only
- The only device is a serial port that the guest can write to
- Not safe for running hostile code

*This describes the version tagged `m1`. Later milestones removed some of its limits.*

## Milestone 2: Custom OS

**Goal:** boot an operating system of our own, in 64-bit mode, and use it to
check that the virtual machine behaves like a real PC.

The OS contains no Linux code and no C library. It is small on purpose: when
a test fails, there is little code to search. It is called the *test OS*,
because its job is to test the hypervisor.

### What changed since milestone 1

| | Milestone 1 | Milestone 2 |
|---|---|---|
| Guest | 10 bytes of machine code | A 16 KB operating system |
| CPU mode | 16-bit | 64-bit, with page tables |
| Memory | 1 MB | 16 MB to 3 GB |
| Interrupts | None | Interrupt chips and a timer, provided by KVM |
| Talking to the host | One output port | Serial port, result port and hypercalls |

The hypervisor moved from one file into five. The milestone 1 programs still
work and are still tested.

### How the OS starts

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

### Guest memory at startup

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

### Memory protection

| Memory | Read | Write | Run as code |
|---|---|---|---|
| Code | Yes | No | Yes |
| Constants | Yes | No | No |
| Data, stack and free memory | Yes | Yes | No |
| Page 0 | No | No | No |
| Page below the stack | No | No | No |

Page 0 is left unmapped so that using a NULL pointer causes a fault. The page
below the stack does the same for a stack overflow.

### Exceptions and interrupts

An **exception** comes from the running code, such as a division by zero. An
**interrupt** comes from a device, here the timer, 100 times a second.

Both work the same way. The CPU looks up a table with 256 entries, and jumps
to a small stub in `boot.S`. The stub saves all registers, calls
`interrupt_dispatch` in `interrupts.c`, then restores them.

A stack overflow needs special care. The CPU cannot save anything on a full
stack, so it raises a *double fault*. That exception has its own emergency
stack, which is why the OS can still print a report.

### Talking to the hypervisor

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

### Tests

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

### Problems found on the way

**A test that never ended.** The timer test measures how long a calculation
takes. The compiler moved the calculation out of the measured section, so the
measured time was always zero and the loop never stopped. Compiler barriers
in `mix` now keep the work in place.

**A frozen emulator.** During that endless loop, the whole emulated machine
froze once, including a clock running beside it. A shorter run of the same
loop was stopped correctly by the timeout, so the emulator is the likely
cause.

### Limits

- One virtual CPU and at most 3 GB of memory
- No disk, no network and no keyboard input
- Only our own OS can boot
- Not safe for running hostile code

*This describes the version tagged `m2`. Later milestones removed some of its limits.*

## Milestone 3: Boot Linux

**Goal:** boot an unmodified Linux kernel to a shell that you can type in.

Until now, the hypervisor ran only code we wrote ourselves. If the hypervisor
and the test OS shared a wrong idea about how a PC works, both would agree and
no test would notice. Linux knows nothing about us, so it is an independent
check.

This completes version 0.1 of the design document.

### What changed since milestone 2

| | Milestone 2 | Milestone 3 |
|---|---|---|
| Guests | Our test OS | Our test OS and Linux |
| Serial port | Output only | A complete 16550A chip with input and interrupts |
| CPU description | Copied from the host | Corrected to describe one CPU |
| Missing devices | An error | Linux sees an empty address, as on a real PC |

### How Linux starts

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

#### What Linux needs to be told

- **The memory map (E820)** lists which addresses are RAM.
- **The MP table** says that there is one CPU, and which interrupt line belongs
  to which device. Modern PCs use ACPI for this. The MP table is older, and
  much simpler to write.
- **The command line** says to use the serial port as the console.

### The serial port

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

### Describing the CPU

KVM reports what the host's CPU can do. Part of that answer describes a chip
with many cores, and even which core we happen to run on. For a VM with one
CPU, that is wrong, so `fix_cpuid` in `core/vm.c` corrects it. It also hides
the difference between performance and efficiency cores, which laptop CPUs
often have.

### Turning the VM off

Our VM has no power button. When Linux restarts the computer, it sends a
command to the keyboard controller. The hypervisor sees that command and ends
the VM. A kernel panic does the same after one second, so a crashed guest does
not hang forever.

### The guest system

| File | Size | Content |
|---|---|---|
| `guest/out/bzImage` | 2.0 MB | Linux 6.8.12, with only the options in `guest/linux.config` |
| `guest/out/initramfs.cpio.gz` | 1.1 MB | BusyBox, which provides `sh`, `ls`, `cat` and many other commands, plus our `init` |

`make guest` builds both. The script starts from the smallest configuration
Linux offers, adds our options, and stops if one of them was not accepted.

### Tests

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

### Problems found on the way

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

### Limits

- One virtual CPU and at most 3 GB of memory
- No disk and no network, so nothing in the guest is saved
- Not safe for running hostile code

*This describes the version tagged `m3`. Later milestones removed some of its limits.*

## Milestone 4: Virtual disk

**Goal:** give the VM a disk, so that files survive after it stops.

This is the first device that is fast, works in parallel with the guest, and
lets the guest tell the hypervisor which memory to use. That makes it the
first device a hostile guest could attack.

### Try it

```bash
make linux
echo hello > /disk/note     # inside the VM
poweroff                    # stop the VM
make linux                  # start it again
cat /disk/note              # hello
```

The files are in `disk.img`, a normal file on your computer. Delete it to
start with an empty disk.

### What changed since milestone 3

| | Milestone 3 | Milestone 4 |
|---|---|---|
| Files in the guest | Lost when the VM stops | Kept in an image file |
| Devices | Serial port | Serial port and up to 4 virtio disks |
| Threads | CPU and keyboard | One more for each disk |
| Linux can start from | An initramfs | An initramfs or a disk |

### How virtio works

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

### When is data safe?

Two different things can go wrong:

- **The hypervisor is killed.** Data that Linux on the host already accepted
  is not affected.
- **The host loses power.** Data that is only in the host's memory is lost.

A guest protects itself by sending a **flush**. The hypervisor answers it only
after `fdatasync` has finished, so the data has then left the host's memory.
A guest that does not support flush gets that guarantee for every write.

### Never trust the guest

Everything in the queue comes from the guest, and it may be wrong on purpose.

- Every address and length is checked against guest memory before use.
- Each value is copied once, and then checked. Otherwise the guest could
  change it between the check and the use.
- Loops of descriptors, indexes that jump and requests sent twice put the
  device into an error state. The guest can only reset it.
- 1 MB on both sides of guest memory is blocked, so a mistake in our own code
  would crash instead of reading something secret.

### Code

| File | Content |
|---|---|
| `core/virtio.c` | Registers and queues, shared by all virtio devices |
| `core/disk.c` | The disk: requests, the thread, and the image file |
| `core/uring.c` | `io_uring` without a library |
| `testos/disk.c` | A driver, written from the standard and not from our device |
| `testos/disktest.c` | Test programs, including the hostile driver |

An image file is locked while a VM uses it. Two VMs can share it only if both
use it read-only (`--disk FILE,ro`).

### Tests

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

#### Results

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
memory checks found no error. Longer tests came later, see
[the release tests](#release-tests-for-v02).

**Speed on the laptop.** With 16 requests at a time, the test OS did 137,170
random 4 KB reads and 184,265 random 4 KB writes per second. This is one short
run on a 64 MB image, so it says little about large disks. The comparison
with QEMU came later, too.

**Boot time on the laptop.** 95 of 100 boots of Linux finished within 110 ms.
It was 100 ms in milestone 3, before the kernel had disk drivers.

### Problems found on the way

**A wrong length.** The device reports how many bytes it wrote. For the
request that asks for the disk's name, it forgot to count the name. Linux
ignores this number, but our own driver checks it.

**A memory check with the wrong shape.** The kernel grew by 0.5 MB with the
disk drivers, and the check "at least 80% of the memory is there" then failed
with 64 MB. The kernel needs a fixed amount, not a percentage. The check now
allows 16 MB and 3%, which is also stricter for large VMs.

### Limits

- Raw images only, up to 4 disks, one queue for each
- Discarding unused blocks is not supported, so an image never shrinks
- Virtual disks cannot be added while the VM runs
- No network

*This describes the version tagged `m4`. Later milestones removed some of its limits.*

## Milestone 5: Network and command line

**Goal:** run several VMs in the background, connect them to a network, and
control them all with one command.

### Try it

```bash
sudo vmostafa network up            # once after each start of the computer
vmostafa run --name web             # prints the address of the VM
vmostafa list
ping -c 3 10.77.0.11
vmostafa console web                # leave it with Ctrl-A, then D
vmostafa stop web
vmostafa delete web
```

### What changed since milestone 4

| | Milestone 4 | Milestone 5 |
|---|---|---|
| Network | None | A virtio network card |
| Where a VM runs | In your terminal | In the background |
| Several VMs | One terminal for each | `vmostafa list`, `vmostafa stop NAME`, ... |
| Pause and resume | No | Yes |
| CPU limit | No | 1% to 100% of a core |
| Turning Linux off | From inside | Also from outside, with saved disks |

### How the network works

A **TAP** is a network card of the host whose cable ends in a program. For us,
that program is the hypervisor. A **bridge** connects several of them, like a
switch with cables.

```text
VM "web"  <-> vmm-tap1 --+
VM "db"   <-> vmm-tap2 --+-- bridge vmm0 --- your computer --- internet
                         |   10.77.0.1
```

VM number 1 has the address 10.77.0.11, number 2 has 10.77.0.12, and so on, up
to 32 VMs. A VM keeps its address as long as it exists. The hypervisor puts
the address on the kernel's command line, so no DHCP server is needed.

Only root may create network interfaces. `sudo vmostafa network up` does that once
and gives them to your user. The VMs then run **without root rights**.

| From | To | Allowed |
|---|---|---|
| VM | Other VMs, your computer, the internet | Yes |
| Your computer | VM | Yes |
| Other computers | VM | No, only answers to what the VM asked |

A VM can only send packets from its own hardware address, so it cannot
pretend to be another one.

#### Why packets are up to 64 KB

A normal network packet holds 1,500 bytes. Handling each one costs time, no
matter how small it is. So the guest passes on up to 64 KB at once, and the
work of splitting them is left to real hardware, if they ever reach it.
Between VMs, nobody has to split them at all.

### How a VM is controlled

There is no central service. Each VM is one `vmostafa-run` process with its own
folder in `~/.local/share/vmm`:

| File | Content |
|---|---|
| `config.json` | What you asked for, so the VM can be started again |
| `lock` | Locked while the VM runs |
| `control` | A socket. It accepts commands such as `{"command": "pause"}` |
| `console.log` | What the guest printed, at most the last 4 to 8 MB |
| `messages.log` | What the hypervisor printed |
| `result.json` | How the VM ended |

The kernel releases a lock when a process ends, even after a crash. That is
how `vmostafa list` always knows which VMs are really running.

#### Stopping a VM

Our VM has no power button. But Linux accepts commands to the kernel itself
over a serial console, after a special signal called a **break**.
`vmostafa stop` uses four of them:

1. Tell all programs to end.
2. Write everything to the disks.
3. Make the disks read-only.
4. Restart the computer, which ends the VM.

This works even if every program in the guest hangs. If the kernel itself does
not react, the VM is turned off by force after some seconds, and `vmostafa` says
so.

#### Limiting CPU time

Time is divided into periods of 50 ms. With a limit of 20%, the virtual CPU
runs for 10 ms and then waits for the next period. If it runs a little too
long, the next period gets less. The limit is for the virtual CPU. The threads
for disk and network are not limited.

### Code

| File | Content |
|---|---|
| `core/net.c` | The network card |
| `core/control.c` | The control socket, the console, and stopping the guest |
| `core/vcpu.c` | Now also pause, resume and the CPU limit |
| `cli/` | The `vmostafa` command |
| `common/json.c` | The small part of JSON that we need |
| `testos/net.c` | A network driver with ARP and ping, written from the standard |
| `testos/abuse.c` | The hostile drivers for disk and network |
| `tests/netcheck.c` | Sends data between computers and compares all of it |

### Tests

Run them with `make test`. The network tests use a separate network inside
your computer, so they never touch the real one. Some systems allow that only
for root. Then the tests ask for your password.

| Test | What it checks |
|---|---|
| T2.7 | Every command, 23 wrong uses, and the exit code each time |
| T2.5 | Limits of 20% and 60% are kept, within a tenth |
| T2.3 | TCP and UDP between VMs, host and a pretend internet, all compared |
| T2.6 | A hostile network driver breaks the rules 4,000 times |
| Stopping | A file that was not saved is still there after `vmostafa stop` |
| Safety | The outside cannot connect to a VM, and `network down` cleans up |

The design document asks for one hour in two of them. Run these once before a
release:

```bash
NET_SECONDS=3600 bash tests/m5.sh    # T2.3
make fuzz MINUTES=60                 # T2.6, disk and network
```

#### Results

| Machine | CPU | Result | Date |
|---|---|---|---|
| Laptop | 13th Gen Intel Core i7-13620H | All tests passed | 26 December 2026 |
| Emulated machine (QEMU) | AMD EPYC model | Passed, with fewer repeats and little data between two VMs | 26 December 2026 |

On the build with memory checks, one VM exchanged 3.1 GB of TCP and 78,000 UDP
packets with the host. Everything was correct, and nothing was dropped.

**On the laptop:**

- Two VMs exchanged 1,000 MB of TCP and 1,000 UDP packets. A VM and the host
  exchanged another 1,000 MB and 5,000 packets, and then four transfers at
  once. Everything was correct.
- VM and host reached 3,252 MB per second, counting both directions. This is
  one short run. The comparison with QEMU came later.
- VMs with limits of 20% and 60% used 19.9% and 60.0% of a CPU.
- 95 of 100 boots of Linux finished within 110 ms, as in milestone 4.

**What the emulated machine cannot test.** With two busy VMs, it breaks down:
guests crash, and once even the kernel of the emulated host crashed. This also
happens when no VM has a network card. The same traffic between two VMs works
on the laptop, so the emulator is the likely cause.

### Problems found on the way

**A question to the wrong place.** `vmostafa network down` must refuse while a VM
uses the network. It read that from files in `/sys`, which can belong to
another network than the one the program runs in. It now asks the kernel
directly.

**Mixed-up packets of one group.** A large packet needs several buffers of the
guest. All of them must become visible at the same time, or the guest could
see half a packet. The shared virtio code could only show one at a time, so it
got a new function for that.

### Limits

- One network card for each VM, IPv4 only
- The network has to be started again after each restart of the computer
- Settings of a VM cannot be changed. Delete it and create it again.
- No limit for disk and network speed

*This describes the version tagged `m5`. Later milestones removed some of its limits.*

## Release tests for v0.2

`make test` checks every change in a few minutes. Before a release, the design
document asks for more. This section says how to run those tests, and what they
showed.

### Preparation

```bash
sudo apt install debootstrap debian-archive-keyring qemu-system-x86 curl python3
make debian        # build a disk image with Debian, some minutes
```

Run everything on the final code. If the code changes, repeat the tests.

### The tests

| Test | Command | Target |
|---|---|---|
| T2.1 Disk | `VERIFY_MB=100000 bash tests/m4.sh` | 100 GB, no wrong byte |
| T2.2 Kill safety | (part of the same run) | 200 of 200 |
| T2.3 Network | `NET_SECONDS=3600 bash tests/m5.sh` | One hour, no wrong byte |
| T2.4 Real programs | `make test-apps` | Redis, Nginx and PostgreSQL without errors |
| T2.5 CPU limits | (part of `tests/m5.sh`) | Within a tenth |
| T2.6 Attacks | `make fuzz MINUTES=60` | One hour for each device, no error |
| T2.7 Commands | (part of `tests/m5.sh`) | Right output and exit code |
| T2.8 QEMU | `make compare` | Disk 70%, network 60%, 15 MB of memory |
| T2.9 Long run | `make soak MINUTES=60` | 8 VMs, no error, no growth |

`bash tests/overnight.sh` runs all of them except T2.4, one after another, and
writes a summary to `build/overnight.txt`.

**Changed from the design:** the design asked for one hour for T2.3 and T2.6,
for 24 hours for T2.9, and for 100 GB in T2.1. For v0.2, they run for 30
minutes each, with 20 GB. Growth of memory is measured after the first sixth
of the time. A slow leak that shows only after many hours would not be found.

### What each new test does

#### Real programs (T2.4)

`make debian` installs Debian 12 into a disk image. The VM starts from it, with
systemd, Redis, Nginx and PostgreSQL. Then:

1. This computer opens the website in the VM.
2. Each program is measured with its own benchmark tool, and every error
   counts.
3. The VM is killed while eight clients change the database. After a restart,
   four sums in the database must still be equal.

You can use the image yourself:

```bash
vmostafa run --name debian --image guest/out/debian.img --mem 1G --console
```

You are logged in as root on the console, without a password. To log in over
the network, build the image with your public key:
`SSH_KEY=~/.ssh/id_ed25519.pub make debian`.

**Stopping a complete system.** `vmostafa stop` ends all programs, saves the disk
and turns the VM off. systemd does not know about that and starts some of its
services again in the last second. So the file system may have to replay its
journal at the next start, which Linux does by itself. `poweroff` inside the
VM is the cleaner way.

#### Comparison with QEMU (T2.8)

Both hypervisors run the same kernel, the same tiny system, and the same
measuring program (`tests/bench.c`), with the same memory, disk image and CPU
cores. QEMU is measured as its standard machine and as its small `microvm`.
Both are tuned with direct I/O and `io_uring`. There are 30 rounds. Each round
measures every kind once, in random order. The result is the median.

QEMU can let the host's kernel handle its network (`vhost`). That is measured
too, but the target applies without it.

#### Long run (T2.9)

| VM | Work | Checked |
|---|---|---|
| `memory` | Changes 200 MB of memory per second | Every page |
| `disk` | Random reads and writes | Every block |
| `cpu` | Busy, limited to 30% | It keeps running |
| `server`, `client` | TCP and UDP between them | Every byte |
| `files` | Linux writes files | Checksums, read back from the disk |
| `web` | A website | Checksum of every download |
| `pausing` | Counts, and is paused again and again | It keeps counting |

Once a minute, each VM must have made progress. At the end, no hypervisor
process may need more memory than after the first 10 minutes (1%, but at least
64 KB, is allowed), or more open files.

### Results

#### First night, 27 December 2026

On a laptop with an Intel Core i7-13620H, 30 minutes for each test:

| Test | Result |
|---|---|
| Disk | 20 GB, no wrong block |
| Killed 200 times | All 34,618 saved blocks were there |
| Network | 3.8 TB of TCP and 19 million UDP packets, all correct |
| Attacks | 4,486,500 on the disk and 2,430,500 on the network card, no memory error |
| Eight VMs | No error, and no process grew by more than 4 KB |
| QEMU | **One target missed:** random writes reached 60% instead of 70% |

| Compared with the better QEMU without vhost | Reached | Target |
|---|---|---|
| Random reads, 4 KB | 91% | 70% |
| Random writes, 4 KB | **60%** | 70% |
| Reading in order | 138% | 70% |
| Writing in order | 101% | 70% |
| Network, VM to host | 98% | 60% |
| Network, host to VM | 103% | 60% |
| Extra memory per VM | 4.2 MB (QEMU: 41 to 44 MB) | At most 15 MB |

The computer became about half as fast during the last part, probably because
of heat. By chance, this hit 11 of our 30 runs, but only 6 of 30 for QEMU. The
order is now random only within a round, so it hits everyone the same. This
was not the reason for the missed target: before the slowdown, it was 61%.

#### What was changed because of it

- **No waiting for a lock.** For each interrupt, the virtual CPU asks the
  device for the reason. It had to wait while the thread of the disk was busy.
- **Fewer signals.** Guest and device now tell each other when they need a
  signal (the virtio feature "event index"). Before, the guest notified us
  about every single request.
- **Less sleeping.** After some work, the thread of the disk keeps looking for
  more for up to 32 microseconds, because falling asleep and waking up takes
  longer than a fast SSD needs. If that does not pay off, it stops doing so.

The code changed, so the tests that depend on it were repeated.

**One open question.** In the emulated test machine, one long network transfer
with the new code did not finish, and nothing was recorded about it. It did
not happen again in 50 more VMs with the same load. That machine sometimes
crashes VMs by itself, so it may not be our fault. It never happened on real
hardware, see below. If the network test gets stuck there, it now prints the
state of every VM.

#### Final code, 27 December 2026

On the same laptop:

| Test | Result |
|---|---|
| `make test` | All 62 tests passed. They include 4 GB of disk data, 200 kills, the CPU limits and every command. |
| Network, 15 minutes | 2.4 TB of TCP and 12 million UDP packets, all correct |
| Attacks, 10 minutes | 1,553,500 on the disk and 1,258,000 on the network card, no memory error |
| Debian | Redis, Nginx and PostgreSQL passed without an error |
| Killed during database work | All sums in PostgreSQL were correct, with 60,672 changes saved |
| QEMU, 10 rounds | All 7 targets met |

| Compared with the better QEMU without vhost | Reached | Target |
|---|---|---|
| Random reads, 4 KB | 100% | 70% |
| Random writes, 4 KB | 99% | 70% |
| Reading in order | 94% | 70% |
| Writing in order | 84% | 70% |
| Network, VM to host | 97% | 60% |
| Network, host to VM | 119% | 60% |
| Extra memory per VM | 4.2 MB (QEMU: 41 to 43 MB) | At most 15 MB |

With `vhost`, QEMU's network is faster than ours: 9,172 MB per second against
7,952 from the VM, and 9,771 against 8,336 to the VM.

**Only tested with the code before the change:** the disk with 20 GB, and the
eight VMs for 30 minutes. The last change does not allocate memory while a VM
runs, so these were not repeated.

Measurements of the disk vary a lot between runs, because the SSD has its own
cache. Differences of 10% mean little.

## Milestone 6: Snapshots

**Goal:** save a running VM to a file, and continue it later exactly where it
was. The programs inside do not notice.

Milestone 7 moves a running VM to another host. It sends the same data as a
snapshot, over the network instead of into a file.

### Try it

```bash
sudo vmostafa network up
truncate -s 256M web.img && /usr/sbin/mkfs.ext4 -q web.img
vmostafa run --name web --disk web.img
vmostafa console web                       # type: top    then Ctrl-A, D
vmostafa snapshot web web.snap --stop      # save it and turn it off
vmostafa list
vmostafa restore web.snap
vmostafa console web                       # top is still running
```

To save a VM and let it go on:

```bash
vmostafa snapshot web later.snap                   # copies the disk too
vmostafa restore later.snap --name copy --no-net   # a second VM from that moment
```

### The two kinds of snapshots

A guest remembers a lot about its disk. If it continues with a disk that was
changed in the meantime, it destroys its own file system. So the memory and
the disks always have to be from the same moment.

| | `vmostafa snapshot web FILE` | `vmostafa snapshot web FILE --stop` |
|---|---|---|
| Afterwards, the VM | goes on | is off |
| The disks | are copied to `FILE.disk1`, `FILE.disk2`, ... | stay where they are |
| Restore | with new disks, made from the copies | with the original disks |
| How often | as often as you want | until a disk changes |
| Good for | a backup, or a second VM | moving the computer, or restarting it |

Read-only disks are never copied. The VM is paused until everything is
written. With large disks, that can take many seconds.

`vmostafa restore` refuses when something does not fit:

- A disk was changed after the snapshot.
- The file is damaged, incomplete, or from a newer version.
- The CPU lacks features that the guest was using.
- Another VM has the address of this one. A guest keeps its address in its
  memory, so two copies cannot be in the network at the same time. Use
  `--no-net` for the second one: its network card has no cable then.

Files that exist are never replaced. A snapshot gets its final name only when
it is complete, so a crash never leaves half of one behind.

**A snapshot contains the whole memory of the guest, including passwords.**
Only your user can read the file. It is not encrypted.

### What has to be saved

| Part | Content |
|---|---|
| Memory | Every page that is not zero |
| CPU | Registers, vector registers, special registers, waiting interrupts |
| Interrupt chips and timer | What is waiting, and when the timer fires next |
| Clocks | The cycle counter and the clock of KVM |
| Serial port | Its settings, and typed characters that nobody has read yet |
| Disk and network card | Their settings, and the position in each queue |
| Features of the CPU | So the guest sees the same CPU afterwards |

#### The right moment

1. The virtual CPU is paused. KVM first finishes an instruction that is
   talking to a device.
2. The devices finish the requests that they have started, and take no new
   ones. From now on, nothing changes the memory of the guest.
3. The disks are saved, and copied if needed.
4. The state is written.

Requests that the guest has made but the device has not taken are simply part
of the guest's memory. After a restore, the device looks at its queues and
finds them there.

#### Time

A computer has several clocks, and they have to agree after a restore. If the
cycle counter jumps but the timer does not, the guest waits too long or not at
all.

Setting the cycle counter directly is not exact. KVM may assume that somebody
wants to synchronize several CPUs, and ignore the new value. So we change the
difference between the counters of the host and the guest instead.

For the guest, no time passes while it is saved. The time of day is therefore
wrong after a restore, until a program such as `chrony` or `ntpd` corrects it.

### The file

```text
header | section | section | ... | end
```

Each section has a type, a length, and two checksums: one over these fields
and one over the content. The end contains the number of sections and a
checksum over all of them. So a missing or repeated section is noticed too.
The checksum is CRC32C, which the CPU can calculate itself.

The hypervisor reads and checks the complete file before the guest runs.

Checksums find accidents, not attackers, because an attacker can calculate
them too. So every value is checked again before it is used. The positions in
the queues, for example, go through the same checks as those from a guest.

### Code

| File | Content |
|---|---|
| `common/saved.c` | The file format: sections and checksums |
| `core/state.c` | Saves and restores memory, CPU, clocks and interrupt chips |
| `core/virtio.c`, `core/serial.c`, `core/net.c` | Now also save their own state |
| `core/vm.c` | Now also checks if this CPU can run the saved guest |
| `core/control.c` | Now also the command `snapshot` |
| `cli/commands.c` | `vmostafa snapshot` and `vmostafa restore` |
| `tests/damage.c` | Damages saved files, and builds hostile ones |
| `tests/hostile.sh` | Gives hostile files to a build with memory checks |

### Tests

| Test | What it checks |
|---|---|
| T3.1 | 200 times: save a VM, end it, restore it. 50 times each with a counter, a memory check, a disk under heavy load, and Linux with a file system |
| T3.2 | 500 damaged files. All must be refused before the guest runs |
| Hostile files | 500 files with wrong content but correct checksums, on a build that notices every memory error |
| Copies | A VM and its copy go on separately, and both disks are correct |
| Safety | Changed disks and 15 wrong requests are refused |
| Network | A TCP connection survives restores, and no address is used twice |

Run them with `make test`, or only these with `bash tests/m6.sh`. `make fuzz`
now also attacks `restore`.

#### Results

| Machine | CPU | Result | Date |
|---|---|---|---|
| Laptop | 13th Gen Intel Core i7-13620H | All tests passed | 27 December 2026 |
| Emulated machine (QEMU) | AMD EPYC model | Passed, with 80 instead of 200 restores and 150 instead of 500 files of each kind | 27 December 2026 |

All tests of milestones 1 to 5 also passed again on both machines, in the
emulated one with fewer repeats.

**On the laptop:**

- 200 restores: the counter went from 1 to 293 without a gap, 2,800 MB of
  memory had no wrong page, every disk block was correct, and Linux stayed
  healthy.
- All 500 damaged files were refused before the guest ran. Of the 500 hostile
  ones, 190 were refused. The others ran without a memory error.
- One TCP connection survived three restores. Then all its data had arrived.
- `make fuzz` for 5 minutes, with three VMs at once: 494,500 attacks on the
  disk, 396,000 on the network card and 454 hostile files, no memory error.

Linux started more slowly than before: 95 of 100 boots finished within 190 ms,
compared with 110 ms in milestone 5. The target is one second. Another VM was
probably running at the time, but the cause was not examined.

**What the emulated machine cannot test.** `make fuzz` now runs three VMs at
once, and there the guests of the disk and network attacks crashed. One at a
time, the same attacks all passed. The unchanged v0.2 fails there in the same
way with three VMs, and even the kernel of the emulated host crashed. On the
laptop, all three passed at once.

### Problems found on the way

**One second late.** `vmostafa network down` refuses while a VM uses the network.
It could also refuse right after the last VM had ended, because Linux updates
that information up to a second later. It now waits for a moment first. This
problem was already in v0.2.

### Limits

- The VM is paused while it is saved. Milestone 7 avoids that for the memory.
- Restoring needs a CPU of the same manufacturer with at least the same
  features.
- The time of day in the guest has to be corrected after a restore.
- A snapshot is not encrypted.
- Snapshots do not build on each other. Each one is complete.

## Milestone 7: Live migration

**Goal:** move a running VM to another host while its programs keep working,
and never have two copies of it running, whatever fails.

### Try it

One computer can play two hosts. Each host has its own folder for its VMs.

```bash
sudo vmostafa network up
vmostafa controller start
vmostafa host start --name A
VMM_HOME=~/hostB vmostafa host start --name B

truncate -s 256M web.img && /usr/sbin/mkfs.ext4 -q web.img
vmostafa run --name web --disk web.img
ping 10.77.0.11                       # in another terminal. Let it run

vmostafa migrate web --to B
vmostafa hosts
VMM_HOME=~/hostB vmostafa list           # web is here now
VMM_HOME=~/hostB vmostafa migrate web --to A
```

Use the address that `vmostafa run` prints. The ping goes on during both moves.

### What changed since milestone 6

| | Milestone 6 | Milestone 7 |
|---|---|---|
| Moving a VM | Save, copy the file, restore | One command |
| The VM stands still | While everything is written | Only for the last step |
| Hosts | One | Several, with one controller |
| Console history | Stays on the host | Moves with the VM |

| New command | Purpose |
|---|---|
| `vmostafa controller start` | Start the service that remembers where each VM is |
| `vmostafa host start --name NAME` | Let this host send and receive VMs |
| `vmostafa hosts` | Show all hosts, and which VMs they have |
| `vmostafa migrate NAME --to HOST` | Move a running VM |
| `vmostafa migrate NAME --cancel` | Stop a migration that is going on |

`migrate` has three options. `--pause MS` is the longest pause that is fine
(default 200). `--at-most MS` accepts a longer one, but only if the VM is so busy
that it does not get shorter. `--speed MB` limits the speed, so that a migration does not fill
the network.

After each start of the computer, start the controller and the hosts again.
Once a host has a cluster, `vmostafa run`, `vmostafa start` and `vmostafa delete` ask the
controller too, so they need it. VMs that already run do not. To try this
without changing your own VMs, set `VMM_HOME` to another folder for host A as
well.

**The hosts need the same disks.** Only memory is sent, not the disk image. On
one computer, that is always so. Several computers need a shared file system
that supports locks and direct access. This was not tested yet.

### How it works

A VM with 1 GB of memory cannot stand still until 1 GB is sent. So the memory
is sent while the VM runs:

1. **Round 0:** send all memory. Meanwhile, the VM changes some of it.
2. **Next rounds:** send what changed during the round before. Each one is
   shorter, so less can change.
3. **Pause:** when the rest takes less than 200 ms, stop the VM. Send the
   last pages, the CPU and the devices.
4. **Go:** the new host continues the VM, and tells the network where its
   address is now.

If the VM changes memory faster than it can be sent, this never ends. Then the
VM is slowed down, first by 20%, and at most by 90% of the processor time that
it used until then. If that does not help
within 30 rounds, the migration is given up, and the VM stays where it is.

#### Finding changed memory

KVM remembers which pages the **guest** changes. It does not see what our own
programs write into the memory of the guest: data from the disk, packets, and
answers in the queues. They have to be noted separately. If one of them were
forgotten, the new host would have an old page, and nobody would notice until
much later.

#### Never two copies

The hard part is the moment when the VM changes its owner. Imagine that the
connection breaks just after everything was sent:

- If the old host continues the VM, the new one may be running it too. Both
  would write to the same disk and destroy it.
- If neither continues it, the VM is lost.

Neither host can find out alone what the other one did. So a third program
decides: the **controller**. For each migration, it says either "moved" or
"cancelled", exactly once, and it writes that to its disk before it answers.

| Rule | |
|---|---|
| New host | Runs the VM only after the answer "moved" |
| Old host | Continues a VM that was sent completely only after "cancelled" |
| No answer | Ask again, and never guess |

Asking twice gives the same answer. Starting a stopped VM follows the same
rule: `vmostafa start` works only on the host that the VM belongs to.

| What fails | Before the decision | After it |
|---|---|---|
| New host | The VM continues on the old one | Lost, as when any host dies. It can be started again. |
| Old host | Lost, as when any host dies | No effect |
| Connection | Continues on the old host, or on the new one if it has everything | Continues on the new host |
| Controller | The VM waits, paused, until it is back | No effect |

The last line is the weak point: if the controller stops in the few
milliseconds of the change, the VM stands still until it is started again. So
the old host asks if the controller is there just before the pause.

#### Disk and network

The right to use a disk is a lock on its file, and a network card is a cable
that only one program can hold. The old host lets go of both before the last
message, and the new one takes them. If the migration fails, the old host takes
them back. First it checks that nobody else has changed the disk.

### Safety

- Each cluster has a secret key, in the folder of the controller. Without it,
  nobody can ask the controller or send a VM.
- By default, everything listens on this computer only.
- All connections are encrypted since [milestone 11](#milestone-11-dashboard-and-security).
  Before, the memory of a VM and the key could be read on the way.

### Code

| File | Content |
|---|---|
| `core/migrate.c` | Both sides of a migration |
| `core/stream.c` | Messages with a number and a checksum |
| `core/fault.c` | Breaks something on purpose. Not in the normal program |
| `cli/controller.c` | The controller and its journal |
| `cli/host.c` | The service of each host, `vmostafa hosts` and `vmostafa migrate` |
| `cli/daemon.c` | Running a service in the background |
| `common/cluster.c` | Asking the controller |

### Tests

| Test | What it checks |
|---|---|
| T3.3 | A counter, changing memory, a busy disk and Linux, 50 moves each |
| T3.4 | A client sends a packet each millisecond while a VM with 512 MB moves, at the speed of a 1 Gbit/s network. How long is there no answer? |
| T3.5 | At each of 12 points of a migration, the old host, the new host, the controller or the connection fails. Everything that any copy prints is recorded: two copies would print the same number twice |
| T3.5 | 8 unsuitable hosts: offline, too little memory, another CPU, another disk, ... |
| T3.6 | A VM that changes memory as fast as it can |
| Network | A TCP connection survives moves, and all data is correct |

Run them with `make test`, or only these with `bash tests/m7.sh`. By default,
each failure is tried twice at each point, 96 in total. The design document
asks for 25 times. To run the longer version:

```bash
FAULTS=25 MOVES=200 bash tests/m7.sh
```

#### Results

| Machine | CPU | Result | Date |
|---|---|---|---|
| Laptop | 13th Gen Intel Core i7-13620H | All tests passed | 27 December 2026 |
| Emulated machine (QEMU) | AMD EPYC model | Passed, with 4 to 8 moves instead of 50, except for the two notes below | 27 December 2026 |

**On the laptop:**

- 200 moves of four kinds of VMs: the counter had no gap, 10,800 MB of memory
  had no wrong page, every disk block was correct, and Linux stayed healthy.
- **The pause:** a VM with 512 MB that changed 50 MB per second moved 30 times
  at the speed of a 1 Gbit/s network. A client was without an answer for 115 ms
  in half of the moves, and for at most 180 ms in 95% of them. The target is
  300 ms. What `vmostafa migrate` reports was at most 8 ms away from that.
- 96 failures at 12 points: never two running copies. 18 VMs were lost with
  their host, as expected.
- A VM that changed 3,985 MB per second was slowed down, but still could not
  move within 200 ms. It stayed, and was as fast as before afterwards. With a
  longer pause, it moved. Since v0.4 it moves without that.
- An idle VM was paused for 10 ms and 6 ms. A ping every 200 ms lost none of
  60 packets during both moves.

All tests of milestones 1 to 6 passed again too. 95 of 100 boots of Linux
finished within 140 ms. It was 190 ms with milestone 6, and 110 ms with
milestone 5. The cause of these differences was not examined.

**Not done.** The design document asks for more before v0.3: each failure 25
times instead of twice, the pause and changing memory over 200 moves instead of
30 and 50, 1,000 moves in a row, and moving a VM with Redis and PostgreSQL 100
times while clients use them. v0.3 was released without these tests.

**In the emulated machine:**

- 288 failures at 12 points, 6 times each: never two running copies. 54 VMs
  were lost together with their host, as expected. All others went on.
- On the build with memory checks, all moves passed without a memory error.
- The pause cannot be judged there. Up to three busy programs share two slow
  CPUs, and a client waited between 170 and 800 ms.

With several busy programs, guests also crash in this machine. That is not
caused by this milestone: in the same test with four connections at once, v0.2
failed in 7 of 43 runs, and this version in 3 of 43. Once, a guest crashed right
after it had moved, with addresses of the host's kernel in its registers. On
the laptop, no guest crashed.

### Problems found on the way

**A lock that was held for a moment longer.** The connection broke right after
everything was sent, and the controller said "cancelled". But the new host
still had the disk for some milliseconds, until it had asked too. The old host
found the disk in use and stopped the VM, which was then lost. It now waits.
The test with 12 points found this.

**No answer while arriving.** While the memory of a VM arrived, its process
took no commands. `vmostafa list` on that host waited for five seconds.

**A cable that nobody noticed.** On one computer, both copies of a VM used the
same TAP, one after the other. Linux can take up to a second to notice that a
cable is plugged in again. Now each VM has two, and the new copy is connected
before the pause begins.

**A number below zero.** The controller used the number of a migration to find
it in a table before it checked the number. The build with memory checks found
this.

**A VM that slept forever.** Found after v0.3 was released, and fixed in v0.3.1.
On the laptop, one of 89 VMs in the failure test moved correctly and then did
nothing any more. A timer interrupts the guest with a short pulse: a line goes
up, and down again a microsecond later. The VM had been saved exactly between
the two. On the new host, the line was up already, so the next pulse was not
noticed, and KVM's timer waited forever for an answer. This could also happen
after `vmostafa restore`. All these lines start low now. A new test puts the VM into
exactly this moment. Without the change, 2 of 3 VMs stopped. With it, none did.
Then 700 quick moves in the emulated machine and 240 failures on the laptop went
well.

**Slower than what?** Found with v0.3.1. A VM could be slowed down to 20% of a
processor. But a VM can change 100 MB per second with only 3% of a processor.
So nothing changed for it, and it could never move. A sick host in
[milestone 9](#milestone-9-rules-and-automatic-moves) showed that. Now it is slowed down compared with what
it used before.

**Hypercalls.** The results that the hypervisor writes for the test OS were
almost forgotten in the list of changed pages.

### Limits

- After an update from an older version, run `sudo vmostafa network down` and `up`
  once. Otherwise each VM has only one TAP, and the pause is longer.
- Not tested with several real computers, or with a shared file system. See
  [several computers](several-computers.md).
- The hosts need the same kernel files and disk images at the same paths.
- All VMs of a cluster together have 32 addresses.
- If the disk of the controller is lost, nobody knows any more which host owns
  a VM. Keep a copy of its folder, `~/.local/share/vmm-controller`.
- Nothing starts the controller again by itself after a crash.

## Milestone 8: Fault lab

**Goal:** several simulated hosts on one computer that can be made sick on
purpose, exactly as strongly as wanted, without touching the real computer.

Milestones 9 and 10 learn to recognise a sick host. For that, they need hosts
whose sickness is known.

### Try it

```bash
sudo vmostafa lab up
vmostafa lab status

vmostafa lab disk web --size 256M
vmostafa --host lab1 run --name web --disk ~/.local/share/vmm-lab/disks/web
vmostafa lab exec switch ping -c 3 10.77.0.11       # the address of web

vmostafa fault inject lab1 net-delay severe
vmostafa lab exec switch ping -c 3 10.77.0.11       # 50 ms slower
vmostafa --host lab1 migrate web --to lab2          # leave the sick host
vmostafa lab exec switch ping -c 3 10.77.0.11       # fast again

vmostafa fault clear
vmostafa lab down
```

Only `lab up` needs `sudo`. The VMs, and everything else in the lab, run
without root rights. Your own VMs and their network are not touched.

### Commands

| Command | Purpose |
|---|---|
| `vmostafa lab setup` | A complete lab with busy VMs and hosts that get sick (since v1.0, see [the window](#milestone-11b-a-window-for-vmostafa)) |
| `sudo vmostafa lab up` | Create the hosts. Options: `--hosts 3 --cpus 2 --mem 2G`, and `--controller lab2` to run the controller on a host |
| `vmostafa lab status` | Show the hosts and their faults |
| `vmostafa lab disk NAME --size SIZE` | A new disk that all hosts can use. `--image FILE` takes an existing one. |
| `vmostafa --host lab1 COMMAND` | Any `vmostafa` command, on that host |
| `vmostafa lab exec HOST COMMAND` | Any program, on that host |
| `vmostafa fault` | Show all kinds of faults |
| `vmostafa fault inject HOST FAULT STRENGTH` | Make a host sick. `all` means every host. `--for 30` ends it after 30 seconds, and `--after 30` begins later. |
| `vmostafa fault clear [HOST]` | Make it healthy again |
| `vmostafa lab down` | Stop all VMs and remove the lab. VMs and disks are there again after the next `lab up`. |

### The faults

| Fault | mild | medium | severe | What it is like |
|---|---|---|---|---|
| `disk-delay` | 5 ms | 20 ms | 80 ms | A dying disk that repeats each request |
| `disk-stall` | 100 ms | 500 ms | 2 s | Every 5 seconds, a disk does nothing at all |
| `packet-loss` | 0.5% | 2% | 8% | A bad cable |
| `net-delay` | 2 ms | 10 ms | 50 ms | An overloaded switch |
| `cpu` | 80% left | 50% left | 25% left | A processor that is too hot |
| `memory` | 5% taken | 15% taken | 30% taken | Too little memory, so Linux moves some of it to disk |

A number works too, such as `vmostafa fault inject lab1 disk-delay 12`. One host can
have several faults at once.

All of them have one thing in common: the host still answers. A simple check
such as "does it respond to a ping?" would call it healthy.

### How a host is simulated

```text
             switch (10.77.0.1): the controller, and all clients
             /                |                \
   lab1 (10.77.0.2)   lab2 (10.77.0.3)   lab3 (10.77.0.4)
     VMs                VMs                VMs
     layer 1            layer 2            layer 3
             \                |                /
                       shared disk images
```

Linux can already separate programs from each other. A host is made of these
parts:

| Part | Made of | Fault |
|---|---|---|
| Network | A network namespace, with a virtual cable of 1 Gbit/s to the switch | `netem` on the cable |
| Processors | A control group, tied to its own cores | `cpu.max` |
| Memory | A limit in the same control group | `memory.high` |
| Disks | A layer of its own on each shared disk (device mapper) | `dm-delay`, or stopping the layer |
| Files | A mount namespace, so that one path leads to a different layer in each host | |

Each host gets whole cores, and all of them get the same kind. Many laptops
have fast and slow cores, and different hosts could not be compared.

Large packets are split before they reach the cable, as in a real network. If
not, one lost "packet" could be 64 KB.

#### Nothing may stay behind

A forgotten fault would make a computer slow, and nobody would know why. So:

- Networks and their faults belong to processes. When these end, Linux removes
  everything.
- A second process does nothing but wait for the end of the first one. Then it
  removes the disk layers and the control groups, also after a crash.
- If both are killed, `sudo vmostafa lab down` or the next `lab up` cleans up.

#### Rights

The service runs as root, and it takes orders from you. It accepts them only
from the user who called `sudo`, and the kernel tells it who that is. Programs
in the lab run with your rights, and cannot get more, not even with `sudo`.

#### What really happened

`~/.local/share/vmm-lab/faults.log` has the exact time, host, kind and strength
of each fault. Milestone 9 compares its verdicts with this list.

### Changes outside the lab

- After a move, the new host forgets what its cache knows about the disk,
  because the old host has written to it. On one computer without the lab,
  both have the same cache, so this could not go wrong until now.
- A disk can be a block device when its VM moves.

### Code

| File | Content |
|---|---|
| `lab/service.c` | Creates the hosts, injects faults, cleans up |
| `lab/dm.c` | Disk layers, directly through the kernel's interface |
| `lab/commands.c` | `vmostafa lab`, `vmostafa fault` and `vmostafa --host` |
| `tests/labprobe.c` | Measures disk, network and processors, without knowing the faults |

### Tests

```bash
make test-lab          # asks for your password, some minutes
TIMES=100 make test-lab
```

| Test | What it checks |
|---|---|
| T4.1 | Create and remove the lab 20 times. In 4 of them, it is killed at some moment. Nothing may be left. The design document asks for 100 times. |
| T4.2 | Measure each fault at three strengths. It must be within 10% of its setting, `lab1` must stay healthy while `lab2` is sick, and the times in the list must be right to 100 ms. |
| VMs | A VM with a busy disk leaves a sick host nine times, and every block is correct |
| Safety | 15 wrong commands and a stranger are refused. A killed controller comes back. |

#### Results

| Machine | CPU | Result | Date |
|---|---|---|---|
| Laptop | 13th Gen Intel Core i7-13620H | All tests passed | 27 December 2026 |
| Emulated machine (QEMU) | AMD EPYC model | Passed, with fewer repeats and larger allowed differences | 27 December 2026 |

Measured on the laptop:

| Fault | Set to | Measured |
|---|---|---|
| Disk delay | 5, 20, 80 ms | 5.0, 20.2, 88.0 ms |
| Disk stall | 100, 500, 2000 ms | 102.0, 501.3, 2001.1 ms |
| Network delay | 2, 10, 50 ms | 2.0, 10.0, 50.0 ms |
| Lost answers (two packets each) | 1.0, 4.0, 15.4% | 1.0, 4.0, 15.1% |
| Processors left | 80, 50, 25% | 80.5, 50.4, 25.2% |
| Memory left | 70% at most | 53% to 69% |

The times in the list of faults were less than a millisecond away from what the
measuring program saw. Milestones 6 and 7 passed again too, with 240 failures
on purpose.

In one early round, the VM with the busy disk never finished. The next section
has the probable reason.

### Problems found on the way

**A VM that slept forever.** This was a bug of milestone 7, and the tests on the
laptop found it. It is fixed in v0.3.1. See
[milestone 7](#milestone-7-live-migration).

**A host that came too early.** On the laptop, the lab did not start at first.
The first host asked for the controller's key while the controller was still
saving it. In the emulated machine, saving takes no time, so nobody noticed.

**Tested only as root.** In the emulated machine, all tests had run as root. As
a normal user, `ping` was not allowed in the lab. The tests now also run as a
normal user there.

### Limits

- The faults are simulated. A real dying disk may behave less regularly.
- The memory fault needs swap space. Its limit is exact, but Linux often moves more
  to the disk than it has to.
- Linux rounds waits of more than about 50 ms up by as much as 8 ms. So a disk
  delay of 80 ms takes up to 88 ms.
- A busy laptop disturbs the measurements. Do not work on it during
  experiments.
- The VMs in the lab cannot reach the internet.
- Your browser cannot reach them either. Use `vmostafa lab exec switch curl ...`.
- One lab at a time

## Milestone 9: Rules and automatic moves

**Goal:** recognise a host that is sick but not dead, explain why, and move its
VMs away before anybody has to do it by hand. Without machine learning, so that
every decision can be checked.

This completes the plan for v0.4.

### Try it

```bash
sudo vmostafa lab up
vmostafa lab disk web --size 256M
vmostafa --host lab1 run --name web --disk ~/.local/share/vmm-lab/disks/web
vmostafa mode auto
vmostafa watch                                      # leave this open

# in a second terminal: give the VM something to do
vmostafa --host lab1 console web
while true; do dd if=/dev/vda of=/dev/null bs=4k count=1 iflag=direct; sleep 0.2; done

# in a third one
vmostafa fault inject lab1 disk-delay severe
vmostafa why lab1
vmostafa hosts                                      # web is somewhere else now
vmostafa fault clear
vmostafa clear lab1                                 # lab1 may get VMs again
```

After some seconds, `vmostafa watch` shows something like this:

```text
alert     lab1: sick: a small read from its disk takes 87.6 ms. Normal is 1.2 ms; 2 of its 2 VMs that use the disk are slow
marked    lab1: it gets no more VMs. If it is healthy again: vmostafa clear lab1
move      lab1/web: to lab2, because its host is sick
moved     lab1/web: it runs on lab2 now
```

(From the emulated test machine. On a real computer, a healthy disk is faster.)

### Commands

| Command | Purpose |
|---|---|
| `vmostafa mode` | Show or change what happens: `off`, `advise` (default) or `auto` |
| `vmostafa watch` | Follow all verdicts, moves and problems. `--all`: from the beginning. `--once`: do not wait for more. `--json`: for programs. |
| `vmostafa why HOST` | The verdict, its evidence and the latest measurements. `--raw`: only the numbers. |
| `vmostafa clear HOST` | A host that was marked as sick is healthy again |
| `vmostafa limit NAME PERCENT` | Change how much of a processor a running VM may use |
| `vmostafa hosts` | Has a new column, `HEALTH` |

If this computer has no cluster of its own but a lab is running, these commands
ask the lab.

### From measurement to move

```text
 each host                              controller
 +-----------------------------+        +--------------------------------------+
 | 10 times per second: sample |  once  | rules:  compare the hosts            |
 | its VMs and itself          | -----> |         -> a verdict for each        |
 |                             |  per   | policy: may a VM move, and where to? |
 | migrates or limits a VM     | <----- |         -> orders, events            |
 +-----------------------------+ second +--------------------------------------+
```

#### What is measured

Everything comes from outside. Nothing looks into a VM: not at its memory, not
at its packets, and no program has to be installed in it.

| Of each VM | From |
|---|---|
| Time that it ran, and time that it wanted to run but had to wait | Linux scheduler |
| Disk requests, how long they took, and how long the current one has been waiting | Our virtual disk |
| Packets, and whether it still takes them | Our virtual network card |
| Memory that Linux has moved to the swap space | Linux |
| VM exits, and time that it was held by its own limit | The VM process |

| Of each host | From |
|---|---|
| How long a read of 4 KB takes | A small test of our own, five times per second |
| How long an answer from other hosts takes, and how many get lost | A ping to each host, ten times per second. The kernel answers it, so busy processors do not change the result. |
| Processors in use, waiting for processors, waiting for memory | Linux (`/proc` or the control group) |

Each VM process keeps its counters in a small file that the measuring process
has in its memory, too. So measuring costs the VM nothing, and works even while
its disk stands still.

In the lab, a host is only a part of the computer. The lab tells it how many
processors and how much memory it was promised. It does not tell anybody about
faults, and the measurements never look at the settings that a fault changes.

#### The verdict

| What is seen | Verdict | What happens in mode `auto` |
|---|---|---|
| One signal of a host is far from the median of the other hosts, **and** at least half of its VMs that need this resource are slow | Sick | Its VMs move away |
| The host's disk is slow because one VM reads or writes most of the data. Or its processors are full, and one VM wants much more than all others. | Noisy neighbour | After 20 seconds, this VM gets a limit. If that is not enough after 30 more, it moves. |
| All processors are busy, but nobody stands out | Full | You are told |
| One VM is slow or stuck, and everything around it is fine | VM problem | You are told |
| Most hosts have the same problem | Shared problem | You are told. Moving would not help. |
| The host is slow, but no VM suffers | Unsure | It keeps watching |

"Far" means three times the normal value **and** a certain amount more:

| Signal | Abnormal from | Which VM is slow |
|---|---|---|
| Disk | 3 × normal + 3 ms | Its own requests take as long |
| Disk stands still | Twice for more than 1 s, or three times for more than 75 ms, within 15 s each | One of its requests took that long |
| Network | 3 × normal + 1 ms | It uses the network |
| Lost answers | 0.7% more than normal, and at least 3 | It uses the network |
| Memory | Programs wait for it in 10% more of the time | A part of its memory is in the swap space |
| Processors | VMs wait in 25% more of the time, while less than 70% of the processors are in use | It takes 1.5 times as long as without waiting |

All of this must be so in 3 of the last 5 seconds. With fewer than three hosts,
there is no median. Then a host is compared with its own past.

The numbers are in `detect/rules.c`. To change some, write them into
`limits.json` in the folder of the controller, such as `{"stay_s": 60}`, and
start it again. The names are those in `struct limits` in `detect/detect.h`.

#### The policy

A wrong move costs more than a late one. So:

- At most two VMs leave a host at the same time, and at most three move in the
  whole cluster. A host that lacks processors or memory moves one at a time.
- A VM that was moved automatically stays for ten minutes.
- The new host must be healthy. After the move, 20% of its memory and of its
  processors must still be free.
- The VM that suffers most goes first. If the network is sick, the smallest one
  does, because it has the best chance to arrive.
- A sick host is marked, and gets no VMs until a person runs `vmostafa clear`. Not
  even by hand: `vmostafa run` and `vmostafa migrate` refuse.
- After a move that failed, it waits 10 seconds, then 20, then 40, and so on.
- 15 seconds after each move, it checks if the VM still has the same problem.
  If two moves in a row did not help, the verdict was probably wrong. Then it
  stops and asks a person. `vmostafa mode auto` continues.

The mode, the marks and the ten minutes are in the controller's journal, so
they survive a crash. All events are in `events.log`, next to it.

#### Orders can get lost

The controller cannot reach a host by itself. Its orders are part of the answer
to the next report. It repeats an order until the host reports that it has it,
and the host does the same order only once. The move itself is an ordinary
`vmostafa migrate` with all the safety of [milestone 7](#milestone-7-live-migration).

### Code

| File | Content |
|---|---|
| `detect/rules.c` | From measurements to verdicts |
| `detect/policy.c` | From verdicts to moves |
| `detect/measure.c` | The format of a report |
| `cli/measure.c` | The measuring process of each host |
| `cli/automation.c` | Reports, events and orders in the controller |
| `cli/events.c` | `vmostafa mode`, `watch`, `why` and `clear` |
| `common/counters.h` | What a VM process counts |

The code in `detect/` never looks at a clock, a file or a network. Everything is
given to it. So the same code runs in the controller and in a test that
simulates a whole day in a few seconds.

### Tests

```bash
make test                       # rules and policy, no root rights needed
make test-lab                   # in the lab, asks for your password
EPISODES=30 HEALTHY=86400 make test-lab       # as long as the design wants it
```

| Test | What it checks |
|---|---|
| Rules (`tests/ruletest.c`) | Thousands of invented situations: each kind of fault at three strengths, noisy neighbours, VM problems, shared problems, healthy days with changing load, and damaged reports. Whatever happens, the limits of the policy must hold. |
| Policy (`tests/policy.py`) | The real controller with three invented hosts: lost orders, failed moves, a crash of the controller, wrong reports and strangers |
| T4.3 | The measurements are compared with those of the VM process, and may use at most 2% of a processor |
| T4.4 | Severe faults in the lab. At least 90% must be recognised, half of them within 10 seconds, no other host may be blamed, and the VMs must leave by themselves. |
| T4.5 | Nothing may move while all hosts are healthy, not even while a busy VM is moved by hand |
| T4.6 | A problem of all hosts and a VM that is too small must not lead to a move |

#### Results

| Machine | CPU | Result | Date |
|---|---|---|---|
| Laptop | 13th Gen Intel Core i7-13620H | Passed, see below | 28 December 2026 |
| Emulated machine (QEMU) | AMD EPYC model | Passed, once for each fault, with looser limits | 28 December 2026 |

| Severe fault | Laptop | Emulated machine |
|---|---|---|
| Disk delay | 6 s | 6 s |
| Disk that stands still | 8 s | 9 s |
| Network delay | 5 s | 5 s |
| Lost packets | 7 s | 6 s |
| Processors | 5 s | 6 s |
| Memory | 11 and 12 s | 6 s |

**On the laptop:**

- Half of the severe faults were recognised within 5.7 seconds. No other host
  was blamed, and the VMs left by themselves. The memory fault takes longer,
  because Linux first gives away what nobody needs.
- A VM with 512 MB that changed 100 MB per second left a host that lacked memory
  within 46 seconds. Moved by hand, it needed 33 seconds.
- For two minutes without a fault, nothing moved.
- A VM used 39.9% of a processor, and 39.9% were measured. The measurements cost
  0.2 to 0.7% of a processor, and no sample was missed.

These are results of several runs on the same day. The first ones found the
mistakes described below. Five faults passed in the last complete run. The
memory fault passed after one more fix, together with all of milestone 7.

**Not done.** The design document asks for each fault 30 times, 24 hours without
a fault, and 50 times each kind of cause. Here, each severe fault was tried only
once per run, and the time without a fault was two minutes. The command for the
long test is above.

**In the emulated machine,** it was only tested that the memory fault is
recognised, because moving a VM out of the swap space takes too long there. VMs
also crash in this machine, and its own Linux did several times. This version
made it worse, so it was examined: the VM process of v0.3.1, without any change,
crashed in 6 of 10 rounds when the new measuring program ran beside it, although
that program did not touch the VM. v0.3.1 alone crashed there too. On the
laptop, no guest crashed.

In invented situations, all severe faults were recognised, half of them within 4
to 6 seconds. Of the mild ones, small packet loss and slightly fewer processors
were almost never recognised. In 32 invented days with healthy hosts and
changing load, one VM moved: it was really a noisy one.

### Problems found on the way

**A VM that could not leave.** A VM that only calculates never gives its
processor back by itself. While it runs, KVM lets nobody else ask it anything.
The code for moving asked for the speed of its clock, and waited forever. So
since v0.3, such a VM could not move. Now this is
asked before the guest starts. Nobody had noticed, because all test programs
printed something now and then.

**Traces of a busy VM.** After a noisy VM had got its limit, its host looked sick
for some seconds: the noise was gone, but the last measurements were still bad.
So all VMs moved. Now a new verdict also needs that it is true right now. The
invented hosts found this within minutes.

**Every disk pauses sometimes.** In one of the first healthy days, two short
pauses within 15 seconds made VMs move. Now short pauses count from the third
one on, and only pauses of more than a second from the second.

**A mark that came back.** After `vmostafa clear`, the host was marked again at once,
because the controller still remembered the old seconds. Now it looks at the
host with fresh eyes.

**It fooled itself.** On the laptop, a VM that changes a lot of memory moved, and
filled the network cable. So answers from other hosts took 28 ms instead of
0.5, the host looked sick, and two more VMs had to leave for nothing. Now a
problem of the network does not count while a VM is moving and for some seconds
after, unless it was there before. The same holds for the disk of a host that
moves or saves a VM. In simulated time, with one such move per hour, healthy VMs
had moved 6 to 9 times per day. Now it is about one in several days.

**302 of 300 milliseconds.** The same VM could not leave its sick host, because
it changed its memory so fast that the pause would have been 302 ms, and more in
the next try. The real reason was a mistake in milestone 7: slowing this VM down
had no effect. See [there](#milestone-7-live-migration). Besides, automatic moves now
accept up to 2 seconds if it does not get shorter (`vmostafa migrate --at-most 2000`). Staying would be worse.

**Memory that nobody misses.** The first test on the laptop took 30% of the
memory of a host with one busy VM and five idle ones. Linux took it from the
idle ones, nobody suffered, and the verdict was "healthy". That was right, and
the test was wrong.

**Swapped memory is hard to see.** KVM brings memory back in the background, and
Linux does not count that for the VM. So the number of page faults was almost
zero. The size of the swapped memory shows it.

**A patient receiver.** The new host gave up after 10 silent seconds. But a sick
host is slow, and it is exactly the one that VMs want to leave. While the VM
still runs, both sides wait for 30 seconds now.

### Limits of this milestone

- **Mild faults are not always found.** 0.5% lost packets or 80% of the
  processors left are too close to normal. The model of [milestone 10](#milestone-10-how-slow-is-a-vm) does not
  find them either.
- **From outside, nobody sees how long a program waits for the network.** If the
  network of a host is sick, every VM that uses it counts as slow.
- **A slowdown is not measured, only noticed.** The rules know that requests
  take longer. They do not know what this means for the program in the VM.
  [Milestone 10](#milestone-10-how-slow-is-a-vm) is about that.
- **A bad network makes moving slow.** With 8% lost packets in each direction,
  25 MB took between 20 and 60 seconds in the emulated machine. A large VM would
  take hours, and gives up after ten minutes. Linux 6.15 and later wait less
  before they repeat a packet, and vMostafa uses that.
- **A noisy neighbour rarely exists here.** Each VM has one processor, and Linux
  shares them fairly. The test in the lab does not cover this case. Only the
  invented hosts do.
- **While a VM moves, a new problem of the network is not noticed.** It is found
  some seconds after the move.
- **A dead host is only reported.** Its VMs are not started elsewhere, because
  nobody can be sure that they do not run any more.
- Two hosts on one computer, as in the example of milestone 7, have the same
  address. So their network is not measured.

## Milestone 10: How slow is a VM?

**Goal:** from outside, nobody sees how long the users of a VM have to wait. Can
a model learn to estimate it? And does it find sick hosts better than the
[rules of milestone 9](#milestone-9-rules-and-automatic-moves)?

**The answer:** it estimates the slowness of a VM much better than the rules, for
apps that it knows. It does **not** find sick hosts better. So the rules still
decide, and the model only tells you how much each VM suffers.

### What you see

```bash
vmostafa why lab1
```

The column `SLOWDOWN` says how many times slower than normal the app in this VM
is, such as `3.2x`. A `-` means that the model has never seen anything like
this VM, and does not guess. The dashboard shows it, too.

### What it learned from

Six VMs ran in the fault lab, two each with Redis, Nginx and PostgreSQL. A
client asked them all the time, at fixed moments, and measured the real response
times. In each of 165 runs:

1. Everything is healthy for 12 seconds, with a new random load for each VM.
2. Something happens for 20 seconds: one of six faults on one host, or a load
   peak, a mistake in an app, a noisy neighbour, a problem of all hosts, or
   nothing at all.
3. The slowdown is the 95th percentile of the response times then, divided by
   the one before, with exactly the same load.

This gave 6.4 million response times and 21,736 examples: what the hosts
measured in one second, and how slow the VM really was.

The model is a random forest: 100 decision trees, at most 8 questions deep. It
sees 35 signals of the VM, its host and the other hosts. It never sees the name
of the app or host, or what was wrong. The program needs no library for it:
`detect/model.c` walks the trees in less than 10 microseconds.

### Results

Everything below comes from 33 runs that the model had never seen. The data was
split by whole runs, because two seconds of the same run are almost the same and
would give the answer away. All methods got the same recorded measurements,
through the real code.

The same results as pictures: [charts](../ml/vis/README.md).

**Is this VM slow (1.5 times or more), in this second?**

| Method | Right when it says "slow" | Slow ones found | F1 | Typical error of the number |
|---|---|---|---|---|
| Rules (milestone 9) | 79% | 50% | 0.61 | They give no number |
| Simple weighted sum | 53% | 86% | 0.65 | 2.85 times |
| **The model** | 79% | 87% | **0.83** | 1.34 times |

**Is this host sick, in this run?**

| Method | Found | Missed | False | F1 | Half of them within |
|---|---|---|---|---|---|
| Fixed limits | 10 | 2 | 7 | 0.69 | 4.5 s |
| Only comparing hosts | 11 | 1 | 0 | 0.96 | 4.6 s |
| **Rules (milestone 9)** | 11 | 1 | 0 | 0.96 | 5.6 s |
| Rules with the model | 11 | 1 | 0 | 0.96 | 5.6 s |

The model changed nothing at all here. A sick host shows itself through its own
signals, and for those, a comparison is enough. The one that all three missed was
2% lost packets. The design document said before: if the model does not win, the
simpler method stays the default. So it does.

12 harmful faults are few. One more or less changes the numbers by 0.04, so
nobody can say from this which of the last three methods is best.

**Apps that it has never seen.** Trained on two apps, tested on the third:

| Unknown app | F1 | Typical error |
|---|---|---|
| Nginx | 0.81 | 1.53 times |
| Redis | 0.57 | 2.13 times |
| PostgreSQL | 0.30 | 6.12 times |

So for an app that is very different, **do not trust the number.** PostgreSQL
waits for its disk after every change, and nothing in the other two is like
that.

**Goals of the design document:**

| Test | Goal | Result |
|---|---|---|
| T5.1 The same data a week later | Within 10% | Not done |
| T5.2 Known apps | F1 0.85, error 20% | **Missed** for VMs: 0.83 and 34%. Hosts: 0.96 |
| T5.3 Unknown apps | 0.70 on average, none below 0.55 | **Missed**: 0.56 on average, PostgreSQL 0.30 |
| T5.4 Unknown faults | 0.65 on average | Reached for hosts, 0.93 to 1.00, but the rules alone do that. Memory could not be tested. |
| T5.5 Better than the others | F1 0.05 higher | **Missed**: the same |
| T5.6 C and Python | The same within 0.000001, 100 µs | Reached: 3 × 10⁻¹⁵, 8 µs |
| T5.7 Do people understand the verdicts? | 10 people | Not done |

Other than planned, there were 3 apps instead of 5, 2 strengths instead of 3,
and 165 short runs instead of 2,400 long ones.

#### Faults that hurt nobody

39 of the 100 faults slowed no app down. Redis writes to its disk only once per
second, in the background, so a slow disk does not matter to it. Taking half of
the processors away did not matter either, because there was enough left. The
same holds for all 15 memory faults: the apps did not need the memory that was
gone. So **the model knows nothing about too little memory.**

The rules called the host sick in 14 of these 39 cases. That is not wrong: its
disk really was sick. But nobody would have noticed yet.

### Use it to decide anyway

In `limits.json`, in the folder of the controller:

| Setting | Meaning |
|---|---|
| `"use_model": 0` | No model |
| `"use_model": 1` | It only informs (default) |
| `"use_model": 2` | A VM also counts as slow if the model says so |
| `"slow_pm": 1500` | From which slowdown on: 1.5 times |
| `"mild_pm": 500` | With `use_model` 2: a signal of the host counts from half of its limit on, if the model says that its VMs are slow |

If the file of the model is missing, damaged or made for another version, `vmostafa`
says so and goes on without it.

### Your own model

The model has only seen one laptop. For other computers and apps, train your own:

```bash
make debian                       # once
make model-data                   # 2 hours, asks for your password
pip install numpy scikit-learn
make build/replay build/modeltest
python3 ml/train.py build/ml
cp build/ml/forest.model ~/.local/share/vmm-controller/
```

`ml/collect.py` says which apps run and what happens to them. `ml/load.c` is the
client.

### Tests

`make test` checks 1,000 estimates against those of scikit-learn (100,000 when
the model is trained), 300 damaged model files, invented situations in which
the model helps to decide, and the controller with a damaged model.

### Problems found on the way

**The disk of the laptop was the limit.** At first, Redis saved each change at
once. That was as much as the SSD could do, so each small hiccup made Redis 20
times slower on a healthy host. Now it saves once per second, as it normally
does.

**Too little to do.** The apps needed only 6% of a processor, and nobody missed
the processors that a fault took away. Now some requests need real work.

**A disk that is cut off.** After a sudden stop, PostgreSQL found an empty file
with the number of its old process, and refused to start.

### Limits of this milestone

- It knows three apps, one computer and six VMs.
- Short runs of 20 seconds. How a VM behaves over hours, it has not seen.
- The numbers say how it did in these 33 runs. In another lab, they would be a
  little different.

## Milestone 11: Dashboard and security

**Goal:** see at a glance which host is sick and why, and make sure that nobody
else can listen, interfere, or break out of a VM and do much harm.

### The dashboard

```bash
vmostafa dashboard                # prints an address. Open it in a browser
```

![The dashboard, with a sick host](images/dashboard.png)

(A lab in a small emulated machine. So some VMs look slow on healthy hosts, too: they wait
for its two processors.)

It answers four questions: Is everything healthy? Which host is sick? Why does
`vmostafa` think so? What is it doing about it? It is updated once per second.

- It can change what happens to sick hosts (`vmostafa mode`) and take away the mark
  of a host (`vmostafa clear`). In v0.5, it could do nothing else. Since
  [milestone 11b](#milestone-11b-a-window-for-vmostafa), it can also manage VMs.
- Everything works with the keyboard alone. Each state has a word and a shape,
  not only a colour. It fits on a phone. Since v1.1, it is always black, white and
  purple, and does not follow the dark mode of the computer any more.
- If only a lab is running, it shows the lab. The hosts of the lab have a
  network of their own, which no browser can reach. In v0.5, `vmostafa` opened the
  port outside, and handed it to a program inside. Now it runs outside, and
  only its questions run inside.

From another computer, use SSH:

```bash
ssh -L 7780:127.0.0.1:7780 COMPUTER      # then open the address here
```

#### Who may look

It listens on this computer only. But other users of this computer, and every
web page in the same browser, can reach that too. So:

| Danger | What stops it |
|---|---|
| Another user opens the address | A random token, new after each start. It is in the part of the address that browsers never send. |
| A web page sends orders to it | Each request needs the token in a header, and other pages do not know it |
| A web page pretends to be this address (DNS rebinding) | Only `127.0.0.1` and `localhost` are accepted as names |
| A host or a VM sends text that contains HTML | The page never builds HTML from text |
| The page loads something from elsewhere | It forbids that to the browser. Everything is in one file, inside the program. |

### Connections between hosts

Everything between hosts is encrypted now with TLS 1.3 from OpenSSL: questions
to the controller, measurements, and VMs that move. There is no way to turn it
off, so nobody can forget to turn it on.

There are no certificates. All hosts of a cluster know the same secret key, as
before. TLS uses it so that both sides prove that they know it, without sending
it (`psk_dhe_ke`). Each connection gets fresh keys, so a recording stays secret
even if the key is stolen later.

This differs from the design document, which wanted a certificate for each host.
The key was there already, and works without any new step for the user. The
price: **a host of the cluster could pretend to be another one.** Whoever takes
over one host has the key of the whole cluster.

A program that moves a VM still uses a normal socket. A thread, or on the other
side a small process, carries the data between it and the encrypted connection.
So the code of milestone 7 did not have to change.

**Not compatible:** hosts with an older version cannot talk to this one. Update
all of them together.

### The VM process

If a guest finds a mistake in the hypervisor, it can perhaps run its own code in
its VM process. Then this is what it can do:

- It never had root rights. If root himself starts a VM, it gives up his rights
  before the guest runs.
- It cannot start any program, and it can never get new rights
  (`no_new_privs`).
- It has a list of system calls. Everything else fails. For what only an
  attacker would try, such as starting a program, looking into other processes
  or typing into the terminal of the user, the kernel ends it at once.
- It can use IP and local connections only, no raw packets.

The list is in `core/sandbox.c`.

### Tests

```bash
make test
```

| Test | What it checks |
|---|---|
| `tests/secure.c` | What is on the wire, a changed bit, a wrong key, no encryption, somebody who says nothing, and a gigabyte in both directions |
| `tests/sandbox.c` | 11 things that must not work, and the normal work, which must |
| `tests/dashboard.py` | The real controller with three invented hosts: strangers, wrong names, wrong orders, 300 broken requests, slow clients. With Playwright and Chrome, a real browser follows the story of a sick host, using only the keyboard. |
| All earlier tests | They use the encrypted connections and the limited VM process |

#### Results

| Machine | CPU | Result | Date |
|---|---|---|---|
| Laptop | 13th Gen Intel Core i7-13620H | All tests of all milestones passed | 28 December 2026 |
| Emulated machine (QEMU) | AMD EPYC model | See below | 28 December 2026 |

On the laptop, encryption and the list of system calls broke nothing:

| What | Before, v0.4 | Now |
|---|---|---|
| Pause of a VM with 512 MB that changes 125 MB/s, half of 30 moves | 113.3 ms | 114.3 ms |
| The same, 95% of them | 119.5 ms | 120.2 ms |

- 1.9 GB per second go through an encrypted connection, and a new one takes
  1.2 ms. Both are measured inside one computer.
- 96 failures at 12 points of a move never led to two running copies. 18 VMs
  were lost together with their host.
- All six severe faults were recognised, half of them within 5.1 seconds, and
  the VMs left by themselves.
- For 11 minutes, 17 faults hit the hosts at random, while VMs moved 12 times by
  hand and 14 times by themselves. Afterwards, every VM ran exactly once, and no
  data was wrong.
- Each VM needs 0.45 MB more memory, because OpenSSL is loaded (measured on the
  build machine).
- In a real browser, a sick host was on the page 0.4 to 0.9 seconds after the
  controller had written it down. This ran on the build machine only, because
  the laptop has no Playwright.

**In the emulated machine,** the last two parts of the migration test failed,
because the guest crashed after it had arrived. The hypervisor of v0.3.1 has
crashed in the same way there, see [milestone 9](#milestone-9-rules-and-automatic-moves). On the laptop,
this has never happened.

### Limits of this milestone

- One key for the whole cluster, see above.
- **The VM process can still open every file that your user can open.** So a
  guest that breaks out could read your files. It cannot start a program with
  them, but it could send them somewhere. A real server should run VMs as a user
  of their own.
- `io_uring` does not look at the list of system calls. It can only do what is
  allowed anyway: use files and sockets.
- Disks and snapshots are not encrypted.
- Nobody outside the project has looked for mistakes in the security.

## Milestone 11b: A window for vMostafa

**Goal:** do everything important without the terminal: create VMs, use them,
move them, and see a sick host.

```bash
sudo apt install libwebkit2gtk-4.1-dev     # once
make
vmostafa-gui
make menu                                  # once: an icon in the menu
```

![The window, with two running VMs and a snapshot](images/gui.png)

Without a lab, it shows the VMs of this computer. With one, it also shows the hosts, as in
[milestone 11](#the-dashboard).

### What it can do

| Where | What |
|---|---|
| New VM | Name, memory, CPU limit, network, and a disk: none, a new one, or an image that exists. For a host of the lab, also a copy of an image file (after v1.1). |
| Name of a VM | All about it. Pause, continue, stop, turn off by force, delete, change the CPU limit, save a snapshot, move it |
| Console | The text console, with colours and programs such as `vi`. Ctrl-A, then D leaves it, as at the terminal. |
| Snapshots | Continue one as a new VM, or delete it |
| Set up a lab, Stop the lab | A complete lab without the terminal, see below |
| This computer | Turn the network for VMs on or off (after v1.1). VMs that run without it get it at their next start. |
| A host of the lab | Make it sick, and heal it |
| Above the hosts | What is going on. A move shows how far it is, and can be stopped. |

What it shows depends on what is there:

| Situation | It shows | It manages |
|---|---|---|
| No cluster | The VMs of this computer | The same |
| The lab is running | Its hosts, and the VMs of this computer | All of them |
| This computer is a host of a cluster | All hosts | Only the VMs that are here |

It notices by itself when a lab starts or stops. The commands stay, and
`vmostafa dashboard` shows the same page in a browser.

### A lab with your own options

![The form for a new lab](images/lab-setup.png)

**Set up a lab** asks for everything that matters:

| Option | Possible |
|---|---|
| Hosts | 1 to 8 |
| Processors and memory of each host | As much as this computer has |
| Where the controller runs | Outside all hosts, where no fault reaches it, or on one of them |
| What the VMs do | Disk and network, processor, memory, a mixture, or nothing. Or real apps (after v1.1). |
| For each host | How many VMs it has, whether it gets sick, of what, and how much |
| When it gets sick, and for how long | 0 to 3600 seconds, and 5 seconds to a day, or until you heal it |
| When a host is sick | Do nothing, give advice, or move its VMs |

**Start the lab** opens the password window of the desktop, because only root can
create hosts. `vmostafa` never sees the password. Then it starts the VMs and waits
until they are measured. The sickness comes later, so you can see how the
controller finds it.

**Stop the lab** deletes the VMs that the form has made. Your own VMs are kept.

Values that make no sense are explained while you type, and the lab cannot be
started. Examples:

| Value | Answer |
|---|---|
| 20 hosts | A lab has 1 to 8 hosts, but not '20' |
| 8 hosts with 4 GB on a computer with 16 GB | 8 hosts with 4 GB each are more than the memory of this computer |
| 16 VMs on a host with 2 GB | They need 2 GB, and 128 MB must stay free |
| More VMs than fit into the memory that is free right now | How much is free, and how much must stay free |

Other plans are possible, but not useful. They get a warning: one or two hosts,
half of the hosts sick, a fault that no VM can feel, no space for a VM that wants
to leave, or the controller on a host that will be sick.

At the terminal, the same is one command:

```bash
vmostafa lab setup --hosts 4 --vms 2,2,1,0 --controller lab4 \
              --sick lab1:disk-delay:severe --after 30 --for 120 --mode auto
vmostafa lab setup --hosts 8 --mem 4G --check      # only say what is wrong with it
vmostafa lab down --demo
```

All limits are in one place, `lab/setup.c`. The page only asks. So the page and
the terminal can never disagree.

**A controller on a host** suffers with it: its reports and orders become slow. If
that host is really gone, nobody moves VMs until it is back. VMs themselves go on.

### Real apps in the lab

After v1.1, the VMs of the form can run Nginx, PostgreSQL, Redis, Nginx with PostgreSQL, or
a different one of these four each.

- **No new image.** Each VM starts from its own copy of `guest/out/debian.img`, which has all
  of them. `systemd.mask=` on the command line of the kernel keeps the others from starting.
- **The work is in the VM, too.** A small script, on a disk that all VMs share read-only,
  prepares the apps and then uses them a few times per second with `ab`, `pgbench` and
  `redis-benchmark`. So it moves together with the app. A VM needs 3 to 7% of a processor.
- **All of them use the disk**, or a slow disk would hurt nobody. PostgreSQL writes every
  change, and Redis saves every second. Nginx reads its page from the disk each time.
- **The lab is ready** when each VM has said on its console that its apps answer.
- **Copies** are made into a file without a name. It gets its name when it is complete, so a
  copy that was stopped or killed leaves nothing behind. While it is copied, no VM can write
  to the original.
- All copies are in the list `demo.disks`, in the folder of the lab. Only what is there is
  deleted.

### How it works

`vmostafa-gui` is a small program. It starts `vmostafa dashboard` on a free port, reads
the address with the token from it, and shows the page with WebKitGTK. When the
window closes, the dashboard ends. VMs, and moves that have begun, go on.

**The dashboard runs the normal commands**, such as `vmostafa stop web`, or
`vmostafa --host lab1 stop web`, each in a process of its own (`cli/jobs.c`). So:

- The rules of the commands count here too. For example, the controller still
  decides who may start a VM.
- The controller has not changed. It still cannot start, stop or delete a VM.
- The dashboard never waits. A host with a very slow network does not make the
  page slow. Before, the dashboard ran inside `lab1` and was as sick as `lab1`.

In the lab, it asks the controller from the place where the controller runs,
because no fault reaches that place.

### Security

The page can do more than before: whoever has the token can stop and delete the
VMs of this user. All the walls of [milestone 11](#milestone-11-dashboard-and-security)
stay: the token, the check of the name, the strict rules for the page, and no
HTML from text. New:

| Danger | What stops it |
|---|---|
| The page sends a wrong order | There is a fixed list of orders. Names have letters, digits, `-` and `_` only, and never begin with `-`. |
| It wants to run something else | No shell is involved. Texts from the page are single words of a command. |
| It wants to read or change files | Snapshots have names, not paths, and a folder of their own. A disk needs a full path to a normal file that ends in `.img`. For a copy, a link must not lead to another kind of file. |
| A VM writes something evil to its console | It becomes text in boxes. Its colours come from a fixed list. |
| It wants to become root | Only `vmostafa lab up` and `vmostafa network up` and `down` need root rights, and the page cannot choose anything but the numbers of the lab. Each time, the desktop asks for the password. |
| Somebody clicks too fast | Stopping the lab, deleting and turning off by force ask first, and "Cancel" is selected |
| The window is led to another page | It opens only its own address |

### Where files are

In the folder of the VMs, `~/.local/share/vmm`:

| Folder | What |
|---|---|
| `.disks` | New disks that were made in the window |
| `.snapshots` | Snapshots that were made in the window, and the disks of VMs that were continued from them |

### Tests

```bash
make && bash tests/m11b.sh
```

They need no root rights. If a lab is running and empty, they use it too.

| Part | What it checks |
|---|---|
| `tests/gui.py` | 61 hostile orders. The life of a real VM, from creating it to deleting its disk. A cluster of two hosts on this computer. The checkbox for the network, in a network of its own and with a program in the place of the password window. |
| `tests/gui.py --image` | A copy of an image for the lab: 23 wrong images and disks, copies that are stopped, killed or fail, and a Debian that starts from its copy. `tests/fakelab.py` takes the place of the lab, so it needs no root. |
| `tests/gui.py --lab` | The same with hosts of the lab, and moves, progress, making a host sick and healing it. A copy of Debian starts there and moves. |
| `tests/labsetup.py --apps` | Real apps, also with `tests/fakelab.py`: what does not fit is refused, only the chosen apps run, and only what the form has made is deleted |
| Both, with Playwright and Chrome | A real browser does it with the keyboard, and all dialogs have to fit on a phone |
| `bash tests/labsetup.sh` | The form: 77 impossible plans, 10 warnings, and a real browser. Then real labs, also with real apps, with a program in the place of the password window. It asks for your password once. |
| `vmostafa-gui --check` | The window loads the page, and leaves nothing behind |

#### Results

On the laptop (13th Gen Intel Core i7-13620H), 28 December 2026:

- All of these tests passed, in the lab and without it, also with a real browser
  (Chrome without a window, version 161), and `tests/dashboard.py` too.
- `tests/gui.py` without a browser, and `tests/dashboard.py`, also passed with
  the checks for memory errors, but without the lab.
- Milestones 5, 6, 7 and 11 use code that was changed here. Their tests passed.
  In the following night, the long tests of milestones 4 to 9 passed too, see the
  [final report](final-report.md).
- With a network delay of 50 ms on `lab2`, the page got its answer in 0.03 s.

#### Results of the real apps

On the same laptop, 1 January 2027. Three hosts, each with one VM with Nginx and PostgreSQL,
and a disk delay of 80 ms on `lab1`, in mode `auto`:

| Step | Result |
|---|---|
| All apps answer | 12 s after the start |
| `lab1` is called sick | 5.1 s after its disk got slow |
| The VM runs on `lab2` | 8.4 s after its disk got slow |
| Nginx, asked twice per second from outside | answered 70 of 70 times, also during the move. The slowest answer took 0.26 s. |
| PostgreSQL | went on without a restart, and saved 100 more changes in 5 s on `lab2` |

- The same VMs leave a host with `disk-stall` after 8 s, with `net-delay` after 6 s, and with
  `packet-loss` after 12 s. With `cpu` and `memory`, nobody left: these apps need too little
  of both. The form warns about that.
- A copy of `debian.img` (625 MB) took 1.1 s.

### Problems found

| Problem | Solution |
|---|---|
| Nginx did not read a page of 16 KB from the disk, although it was told to | It only does that for files larger than its buffer. The page has 64 KB now. |
| After a lab, `tests/gui.py` started itself again and again | It forgot its own option on the way |
| In the console, Escape and the next key arrived together. `vi` took them for one special key. | Escape travels alone, with a short pause after it |
| "New VM" showed fields that did not belong there | `display` in the style had won against `hidden` |
| Closing the console left a question behind, and the browser reported an error | The page ends its question first |

### Limits

- **The memory fault with the work "Memory" often moves nobody** when each host has only one
  processor. In 7 tries on 1 January 2027, one VM left. Three of them used
  the version before the real apps, so these are not the reason. `lab1` is
  called sick, but the controller finds no host with enough room, although the others have
  1.5 GB of 2 GB free. Probably the VM needs so much processor time while Linux takes its
  memory that no other host could keep 20% of its processor free. This was not proven.
  So `tests/labsetup.sh` can fail there.
- **Not tested:** apps that never answer. The time limit of 4 minutes for them was never
  reached.
- **Not tested:** the window on Wayland, a cluster of several real computers, and
  VMs with a network outside of the lab, because that needs `sudo`. The tests with
  the keyboard ran in Chrome, not in the window itself.
- When this computer is a host of a cluster, the window has no checkbox for the network.
  Then `sudo vmostafa network up` needs the terminal.
- In the form, a host gets one fault. "Make it sick" can add others later.
- VMs of other real hosts can be seen, but not managed. That would need new
  orders from the controller.
- A new VM gets the supplied Linux, or an image. Other kernels need `vmostafa run`.
- The console has 80 columns and 24 lines, and only 8 colours. Only one console
  can be open for each VM.
- The size of a disk cannot be changed later.
- Whoever takes over the browser part can stop and delete the VMs of this user.

## Milestone 12: Final proof

**Goal:** show with long tests that everything works together, and say honestly what
does not.

| Part | Where |
|---|---|
| All long tests for one night | `bash tests/overnight.sh` |
| VMs of older versions go on | `bash tests/upgrade.sh` |
| Everything together, with faults at random | `tests/endurance.py` |
| Speed and size next to QEMU | `make compare` |
| All results, and every goal that was missed | [Final report](final-report.md) |

In the night of 28 December 2026, all of them passed. Before the release of v1.0, the
project got its new name, and the lab got its form in the window.

After v1.0, the window got its new style and the project a logo. In the lab, the VMs that
compute take short breaks now. Before, they always wanted more than their limit, so
healthy hosts were shown with a "VM problem".
