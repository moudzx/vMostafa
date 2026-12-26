# vmm

A small hypervisor for Linux, written in C on top of KVM.

The long-term goal is a hypervisor that notices when its host machine is
**sick but not dead**, such as one with a failing disk, and moves its virtual
machines to a healthy host while they keep running.

**Status:** milestone 2 of 12. It boots its own 64-bit operating system,
written from scratch, which checks 20 features of the virtual machine.

## Requirements

- An x86-64 Linux machine with VT-x (Intel) or AMD-V (AMD)
- GCC, binutils and make
- Access to `/dev/kvm`

```bash
lscpu | grep -i virtualization    # should show VT-x or AMD-V
ls -l /dev/kvm                    # should exist
```

If `/dev/kvm` says "permission denied", run `sudo usermod -aG kvm $USER`,
then log out and in again.

## Build and run

```bash
make            # build the hypervisor and the test OS
make run        # boot the test OS and run its self-test
make test       # run every test, which takes about a minute
```

`make run` ends with:

```text
selftest: 20 passed, 0 failed
```

## Usage

```bash
./vmm-run --kernel build/testos.bin --mem 64M --cmd "counter 10 500"
```

| Option | Meaning |
|---|---|
| `--kernel FILE` | Test OS image to boot |
| `--mem SIZE` | Guest memory, from `16M` to `3G` (default `64M`) |
| `--cmd TEXT` | The program to run, with its numbers |
| `--timeout SECONDS` | Stop the guest after this time (default: never) |

Exit codes: 0 the guest passed, 1 something failed, 2 wrong usage.

### Programs in the test OS

| Program | What it does |
|---|---|
| `selftest` | Checks 20 features one by one |
| `counter [COUNT] [MS]` | Counts, with a pause between numbers |
| `cpu_burn [SECONDS]` | Keeps the CPU busy |
| `memcheck [MB] [MB_PER_SECOND] [SECONDS]` | Changes memory and checks every page |
| `crash_opcode` | Runs an invalid instruction |
| `crash_page` | Writes to an address that is not mapped |
| `crash_stack` | Overflows the stack |
| `crash_outside` | Reads past the end of RAM |
| `crash_triple` | Crashes so badly that the CPU gives up |

Without `--kernel`, `vmm-run` runs the 16-bit programs from milestone 1:
`hello`, `invalid`, `outside` and `hang`.

## Documentation

- [Milestone 1: First breath](doc/m1-first-breath.md). It describes the
  version tagged `m1`, when all the code was in one file.
- [Milestone 2: Custom OS](doc/m2-custom-os.md)
- [All milestones](doc/milestones.md)
- [Design document (PDF)](doc/design-document.pdf): requirements,
  architecture, migration protocol and test plan. It describes the planned
  system, and most of it is not built yet.

## Files

| Path | Content |
|---|---|
| `include/vmm_abi.h` | The contract between the hypervisor and the test OS |
| `core/main.c` | Command line options |
| `core/vm.c` | Creates the VM: memory, interrupt chips, timer, CPU |
| `core/boot.c` | Loads the test OS and enters 64-bit mode |
| `core/vcpu.c` | The main loop: handles every VM exit |
| `core/demo.c` | The 16-bit programs from milestone 1 |
| `testos/boot.S` | First instructions and interrupt entry points |
| `testos/interrupts.c` | Exceptions, interrupts and the timer |
| `testos/memory.c` | Page allocation and page tables |
| `testos/lib.c` | Text output, memory helpers and hypercalls |
| `testos/selftest.c` | The 20 checks |
| `testos/main.c` | Startup and the other programs |
| `testos/linker.ld` | Where each part of the OS goes in memory |
| `testos/mkimage.c` | Build tool: adds the checksum to the image |
| `tests/` | One test script for each milestone |
