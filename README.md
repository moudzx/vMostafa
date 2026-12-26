# vmm

A small hypervisor for Linux, written in C on top of KVM.

The long-term goal is a hypervisor that notices when its host machine is
**sick but not dead**, such as one with a failing disk, and moves its virtual
machines to a healthy host while they keep running.

**Status:** milestone 1 of 12. It creates a virtual machine, runs a few
bytes of machine code in it, and prints what the guest writes.

## Requirements

- An x86-64 Linux machine with VT-x (Intel) or AMD-V (AMD)
- GCC and make
- Access to `/dev/kvm`

```bash
lscpu | grep -i virtualization    # should show VT-x or AMD-V
ls -l /dev/kvm                    # should exist
```

If `/dev/kvm` says "permission denied", run `sudo usermod -aG kvm $USER`,
then log out and in again.

## Build and run

```bash
make run
```

Expected output:

```text
A
vmm-run: guest finished after 3 VM exits
```

## Guest programs

Run one with `./vmm-run NAME`.

| Name | What the guest does | Expected result |
|---|---|---|
| `hello` | Prints `A` and stops | Exit code 0 |
| `invalid` | Runs an invalid instruction | Crash address and register dump |
| `outside` | Reads past the end of its memory | Bad address and register dump |
| `hang` | Loops forever | Stopped after 3 seconds |

Exit codes: 0 the guest finished, 1 something failed, 2 wrong usage.

## Test

```bash
make test
```

This runs six checks, including 100 runs in a row.

## Documentation

- [How milestone 1 works](doc/m1-first-breath.md)
- [All milestones](doc/milestones.md)
- [Design document (PDF)](doc/design-document.pdf): requirements,
  architecture, migration protocol and test plan. It describes the planned
  system, and most of it is not built yet.

## Files

| Path | Content |
|---|---|
| `core/main.c` | The whole hypervisor, for now |
| `tests/m1.sh` | Tests for milestone 1 |
| `Makefile` | `make`, `make run`, `make test`, `make clean` |
