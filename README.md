# vmm

A small hypervisor for Linux, written in C on top of KVM. It notices when a host
is **sick but not dead**, such as one with a failing disk, and moves its virtual
machines to a healthy host while they keep running.

![The window: lab1 has a slow network](doc/images/gui.png)

- **Runs real systems:** Linux, a complete Debian, or a small 64-bit OS written
  from scratch. As fast as QEMU for disk and network, with 6 MB of extra memory
  per VM instead of about 40.
- **Moves running VMs** between hosts, without an answer for about 0.12 seconds.
  Whatever fails on the way, a VM never runs twice.
- **Finds sick hosts** by comparing them with each other, says why, and can move
  the VMs away by itself. Half of all severe faults were recognised within 5.3
  seconds.
- **Has a lab:** three simulated hosts on one computer, which you can make sick
  on purpose.
- **Commands, a window, or a web page.** Connections between hosts are encrypted.

**New here?** Follow the [getting-started guide](doc/getting-started.md).

**Status:** v1.0. All this was only tested between simulated hosts on one laptop,
so it is made for learning and experiments, not for real servers. The
[final report](doc/final-report.md) says what was reached, and what was not.

## Requirements

- An x86-64 Linux machine with VT-x (Intel) or AMD-V (AMD)
- GCC, binutils, make and OpenSSL (`sudo apt install libssl-dev`)
- Access to `/dev/kvm`
- Only for the window: `sudo apt install libwebkit2gtk-4.1-dev`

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
make guest      # build a Linux kernel for the VM (once, a few minutes)
make linux      # boot Linux and open a shell in it
make test       # run every test (needs "make guest" first)
make test-lab   # test the fault lab (needs sudo)
make fuzz MINUTES=10   # attack the virtual devices, with memory checks on
HOURS=8 bash tests/overnight.sh   # the long tests, for one night
sudo make install      # optional: use "vmm" in every folder
```

The network needs the programs `ip` and `iptables`, which most systems have.

`make guest` needs a few more packages:

```bash
sudo apt install e2fsprogs cpio flex bison bc libelf-dev libssl-dev busybox-static
```

It downloads the kernel source from the Ubuntu package `linux-source-6.8.0`,
so it works on Ubuntu 24.04 and systems based on it. For other systems, see
the first lines of `guest/build.sh`.

`make run` ends with:

```text
selftest: 20 passed, 0 failed
```

## The window

![The dashboard in a browser, with a sick host](doc/images/dashboard.png)

```bash
./vmm-gui           # create, use, move and delete VMs
make menu           # once: an icon in the menu, for you only
```

It can do most of what the commands below can. **Set up a lab** starts simulated
hosts with busy VMs, the way you want them, and makes some of them sick. More in [milestone 11b](doc/m11b-gui.md).

## Virtual machines

```bash
sudo ./vmm network up            # once after each start of the computer
./vmm run --name web             # create a VM and start it
./vmm list                       # show all VMs
./vmm console web                # leave it with Ctrl-A, then D
./vmm stop web                   # save its disks and turn it off
```

![Three VMs, one of them paused](doc/images/list.png)

| Command | Purpose |
|---|---|
| `vmm run --name NAME [OPTIONS]` | Create a VM and start it |
| `vmm start NAME` | Start a VM that has stopped |
| `vmm list [--json]` | Show all VMs |
| `vmm show NAME [--json]` | Show one VM in detail |
| `vmm console NAME` | Open its text console |
| `vmm log NAME` | Print what it wrote to its console |
| `vmm pause NAME`, `vmm resume NAME` | Freeze a VM and continue it |
| `vmm stop NAME [--force]` | Turn it off |
| `vmm snapshot NAME FILE [--stop]` | Save it with a copy of its disks. With `--stop`: turn it off, no copies. |
| `vmm restore FILE [--name NAME] [--no-net]` | Continue a saved VM |
| `vmm migrate NAME --to HOST` | Move a running VM to another host |
| `vmm hosts` | Show all hosts, and where each VM is |
| `vmm host start`, `stop` or `status` | Let this host send and receive VMs |
| `vmm controller start`, `stop` or `status` | The service that remembers where each VM is |
| `vmm mode off`, `advise` or `auto` | What to do about sick hosts |
| `vmm watch`, `vmm why HOST` | Follow what happens, and why |
| `vmm dashboard` | The page of `vmm-gui`, for a web browser |
| `vmm clear HOST` | A host that was sick may get VMs again |
| `vmm limit NAME PERCENT` | Change the CPU limit of a running VM |
| `vmm lab ...`, `vmm fault ...` | Simulated hosts that can be made sick. See below. |
| `vmm delete NAME [--yes] [--disks]` | Forget it. Disk images are kept, unless `--disks` is given. |
| `vmm network up`, `down` or `status` | Prepare the network. `up` and `down` need `sudo`. |

| Option of `run` | Meaning |
|---|---|
| `--image FILE` | Disk image that Linux starts from |
| `--disk FILE[,ro]` | Another disk image. `,ro` makes it read-only. |
| `--kernel FILE`, `--initrd FILE` | Your own kernel and initramfs |
| `--mem SIZE` | Memory (default `256M`) |
| `--cpu PERCENT` | Most CPU time of one core, 1 to 100 |
| `--no-net` | No network card |
| `--cmd TEXT` | Extra text for the kernel's command line |
| `--console` | Open the console after the start |

Exit codes: 0 success, 1 failed, 2 wrong usage, 3 not found, 4 refused because
it would not be safe.

### Snapshots

```bash
./vmm snapshot web web.snap --stop      # save it and turn it off
./vmm restore web.snap                  # everything continues where it was
```

Without `--stop`, the VM goes on, and its disks are copied. A snapshot
contains the memory of the guest, including passwords. More in
[milestone 6](doc/m6-snapshots.md).

### Moving a running VM

One computer can play two hosts, each with its own folder:

```bash
./vmm controller start
./vmm host start --name A
VMM_HOME=~/hostB ./vmm host start --name B
./vmm run --name web
./vmm migrate web --to B                # it goes on running
./vmm hosts
```

Connections to the VM stay open. Whatever fails on the way, it never runs
twice. How that works, and what is not safe yet, is in
[milestone 7](doc/m7-live-migration.md).

### Hosts that are sick, but not dead

A disk that answers a hundred times slower than yesterday, a bad cable, a
processor that is too hot: such a host still answers, so nobody notices. `vmm`
compares all hosts with each other, once per second:

```bash
./vmm mode auto        # VMs leave a sick host by themselves
./vmm watch            # follow what happens
./vmm why lab1         # why does it think so?
./vmm dashboard        # all of this in a web browser
```

The default is `advise`: it tells you what to do, and does nothing. Two hosts
are enough for a verdict, but it is much more certain from three on. How it
decides is in [milestone 9](doc/m9-rules.md). The easiest way to try it is the
lab:

### The fault lab

Simulated hosts on this computer, which can be made sick on purpose. The quickest
way is **Set up a lab** in the window, or `./vmm lab setup` at the terminal. Step by
step:

```bash
sudo ./vmm lab up
./vmm lab disk web --size 256M
./vmm --host lab1 run --name web --disk ~/.local/share/vmm-lab/disks/web
./vmm fault inject lab1 disk-delay severe     # lab1 has a slow disk now
./vmm --host lab1 migrate web --to lab2       # so leave it. Or: ./vmm mode auto
./vmm lab down
```

More in [milestone 8](doc/m8-fault-lab.md).

### A complete Debian

```bash
sudo apt install debootstrap debian-archive-keyring
make debian      # once: Debian 12 with Redis, Nginx and PostgreSQL
./vmm run --name debian --image guest/out/debian.img --mem 1G --console
```

Each VM needs its own copy of the image. The console logs you in as root.
Inside the VM, `poweroff` works too.

VMs reach each other, your computer and the internet. Other computers cannot
connect to them.

## One VM in the terminal

`vmm-run` is the hypervisor itself. `vmm` starts one for each VM, but it also
works alone.

```bash
./vmm-run --kernel build/testos.bin --mem 64M --cmd "counter 10 500"
```

| Option | Meaning |
|---|---|
| `--kernel FILE` | Linux `bzImage` or test OS image to boot |
| `--initrd FILE` | Initramfs for Linux |
| `--disk FILE[,ro]` | Raw disk image, up to 4 times. `,ro` makes it read-only. |
| `--mem SIZE` | Guest memory, from `16M` to `3G` (default `64M`) |
| `--cmd TEXT` | Test OS: the program to run. Linux: extra kernel options. |
| `--net TAP,MAC` | Network card, connected to a TAP device |
| `--cpu PERCENT` | Most CPU time of one core (default 100) |
| `--restore FILE` | Continue a saved VM, instead of `--kernel` |
| `--timeout SECONDS` | Stop the guest after this time (default: never) |

Exit codes: 0 the guest finished, 1 it failed or was stopped, 2 wrong usage.

### Linux

```bash
./vmm-run --kernel guest/out/bzImage --initrd guest/out/initramfs.cpio.gz \
          --mem 256M --cmd quiet --disk disk.img
```

Every key goes to the guest, including Ctrl-C. Type `exit` or `poweroff` to
stop the VM, or press Ctrl-A and then X to stop it from outside.

`make linux` creates `disk.img`, a 256 MB disk. The guest shows it as `/disk`,
and files there are kept when the VM stops. Everything else is lost. With
`--cmd "vmm.run=/disk/job.sh"`, the guest runs that script and stops.

### Programs in the test OS

![The self-test of the test OS](doc/images/testos.png)

| Program | What it does |
|---|---|
| `selftest` | Checks 20 features one by one |
| `counter [COUNT] [MS]` | Counts, with a pause between numbers |
| `cpu_burn [SECONDS]` | Keeps the CPU busy |
| `memcheck [MB] [MB_PER_SECOND] [SECONDS]` | Changes memory and checks every page |
| `io_basic` | Checks every kind of disk request |
| `io_verify [MB] [TOTAL_MB] [SEED]` | Random reads and writes, all compared |
| `io_log [RUN]` | Writes numbered blocks until it is killed |
| `io_replay RUN COUNT` | Checks the blocks that `io_log` saved |
| `io_speed [SECONDS]` | Measures random 4 KB reads and writes |
| `ring_abuse [SEED] [ROUNDS]` | Attacks the disk with broken requests |
| `net_check [COUNT]` | Pings the host with packets of all sizes |
| `net_abuse [SEED] [ROUNDS]` | Attacks the network card |
| `crash_opcode` | Runs an invalid instruction |
| `crash_page` | Writes to an address that is not mapped |
| `crash_stack` | Overflows the stack |
| `crash_outside` | Reads past the end of RAM |
| `crash_triple` | Crashes so badly that the CPU gives up |

The disk programs need `--disk`, and **overwrite what is on it**.

Without `--kernel`, `vmm-run` runs the 16-bit programs from milestone 1:
`hello`, `invalid`, `outside` and `hang`.

## Documentation

- **[Getting started](doc/getting-started.md)**
- **[Final report](doc/final-report.md)**: every goal, reached or not
- [Milestone 1: First breath](doc/m1-first-breath.md). It describes the
  version tagged `m1`, when all the code was in one file.
- [Milestone 2: Custom OS](doc/m2-custom-os.md). It describes the version
  tagged `m2`.
- [Milestone 3: Boot Linux](doc/m3-boot-linux.md). It describes the version
  tagged `m3`.
- [Milestone 4: Virtual disk](doc/m4-virtual-disk.md). It describes the
  version tagged `m4`.
- [Milestone 5: Network and command line](doc/m5-network-and-commands.md).
  It describes the version tagged `m5`.
- [Milestone 6: Snapshots](doc/m6-snapshots.md)
- [Milestone 7: Live migration](doc/m7-live-migration.md)
- [Milestone 8: Fault lab](doc/m8-fault-lab.md)
- [Milestone 9: Rules and automatic moves](doc/m9-rules.md)
- [Milestone 10: How slow is a VM?](doc/m10-model.md)
- [Milestone 11: Dashboard and security](doc/m11-dashboard-and-security.md)
- [Milestone 11b: A window for vmm](doc/m11b-gui.md)
- [Release tests for v0.2](doc/v0.2-release-tests.md)
- [All milestones](doc/milestones.md)
- [Design document (PDF)](doc/design-document.pdf): requirements,
  architecture, migration protocol and test plan. It was written before the
  code. The final report says what became different.

## Files

| Path | Content |
|---|---|
| `include/vmm_abi.h` | The contract between the hypervisor and the test OS |
| `cli/` | The `vmm` command |
| `common/` | Code for both programs |
| `core/main.c` | Command line options |
| `core/vm.c` | Creates the VM: memory, interrupt chips, timer, CPU |
| `core/boot.c` | Loads a kernel and enters 64-bit mode |
| `core/linux.c` | The Linux boot protocol |
| `core/serial.c` | The serial port, with keyboard input |
| `core/terminal.c` | Passes every key to the guest |
| `core/virtio.c` | Registers and queues of virtio devices |
| `core/disk.c` | The virtual disk |
| `core/net.c` | The virtual network card |
| `core/state.c` | Saves and restores a VM |
| `core/migrate.c`, `core/stream.c` | Move a running VM |
| `core/fault.c` | Breaks something on purpose, for tests only |
| `detect/` | Which host is sick, and what to do about it |
| `lab/` | The fault lab |
| `ml/` | Collects data, trains the model, and compares it with the rules |
| `core/sandbox.c` | What a VM process may do, and what not |
| `common/secure.c` | Encrypted connections between hosts |
| `cli/dashboard.c`, `cli/dashboard.html` | The dashboard |
| `cli/jobs.c` | Runs commands for the dashboard |
| `gui/` | The window, and its icon |
| `core/control.c` | Commands for a VM in the background |
| `core/uring.c` | Fast file access through `io_uring` |
| `core/vcpu.c` | The main loop: handles every VM exit |
| `core/demo.c` | The 16-bit programs from milestone 1 |
| `testos/boot.S` | First instructions and interrupt entry points |
| `testos/interrupts.c` | Exceptions, interrupts and the timer |
| `testos/memory.c` | Page allocation and page tables |
| `testos/disk.c` | The disk driver |
| `testos/net.c` | The network driver |
| `testos/disktest.c`, `testos/nettest.c` | Programs that check the devices |
| `testos/abuse.c` | Hostile drivers |
| `testos/lib.c` | Text output, memory helpers and hypercalls |
| `testos/selftest.c` | The 20 checks |
| `testos/main.c` | Startup and the other programs |
| `testos/linker.ld` | Where each part of the OS goes in memory |
| `testos/mkimage.c` | Build tool: adds the checksum to the image |
| `guest/linux.config` | Options of the Linux kernel for the VM |
| `guest/init` | The first program that Linux runs |
| `guest/debian.sh` | Builds a disk image with Debian or Ubuntu |
| `guest/build.sh` | Builds that kernel and its tiny root system |
| `tests/` | One test script for each milestone, and the release tests |

## Licence

[Apache 2.0](LICENSE). The Linux kernel and the programs that run inside a VM
have licences of their own.
