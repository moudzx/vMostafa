# Commands

Everything that vMostafa can do at the terminal. For a first try, see the
[tutorial](tutorial.md).

`sudo make install` makes these commands work in every folder. Repeat it after each new
`make`. Without it, write `./vmostafa` in the folder of the project.

- [Virtual machines](#virtual-machines)
- [Hosts and moves](#hosts-and-moves)
- [Sick hosts](#sick-hosts)
- [The lab](#the-lab)
- [One VM without a manager](#one-vm-without-a-manager)
- [Programs in the test OS](#programs-in-the-test-os)
- [Build and test](#build-and-test)
- [Files and folders](#files-and-folders)
- [Source code](#source-code)

## Virtual machines

| Command | Purpose |
|---|---|
| `vmostafa run --name NAME [OPTIONS]` | Create a VM and start it |
| `vmostafa start NAME` | Start a VM that has stopped |
| `vmostafa list [--json]` | Show all VMs. `CPU` is the limit of a VM, not what it uses. |
| `vmostafa show NAME [--json]` | Show one VM in detail |
| `vmostafa console NAME` | Open its text console. Leave it with Ctrl-A, then D |
| `vmostafa log NAME` | Print what it wrote to its console |
| `vmostafa pause NAME`, `vmostafa resume NAME` | Freeze a VM and continue it |
| `vmostafa limit NAME PERCENT` | Change the processor limit of a running VM |
| `vmostafa stop NAME [--force]` | Save its disks and turn it off |
| `vmostafa snapshot NAME FILE` | Save it with a copy of its disks. It goes on. |
| `vmostafa snapshot NAME FILE --stop` | Save it and turn it off. Its disks are not copied. |
| `vmostafa restore FILE [--name NAME] [--no-net]` | Continue a saved VM |
| `vmostafa delete NAME [--yes] [--disks]` | Forget it. Disk images are kept, unless `--disks` is given. |
| `sudo vmostafa network up`, `down` | Prepare the network, once after each start of the computer. `status` needs no `sudo`. |

| Option of `run` | Meaning |
|---|---|
| `--image FILE` | Disk image that Linux starts from |
| `--disk FILE[,ro]` | Another disk image. `,ro` makes it read-only. |
| `--kernel FILE`, `--initrd FILE` | Your own kernel and initramfs |
| `--mem SIZE` | Memory, such as `512M` or `2G` (default `256M`) |
| `--cpu PERCENT` | Most processor time of one core, 1 to 100 (default 100) |
| `--no-net` | No network card |
| `--cmd TEXT` | Extra text for the kernel's command line |
| `--console` | Open the console after the start |

A snapshot contains the memory of the guest, including passwords. It is not encrypted.

`--cmd "vmm.run=/disk/job.sh"` lets the supplied Linux run that script from its disk, and
then stop.

## Hosts and moves

| Command | Purpose |
|---|---|
| `vmostafa controller start`, `stop`, `status` | The program that remembers where each VM is. `--listen IP:PORT` for other computers. |
| `vmostafa host start`, `stop`, `status` | Let this host send and receive VMs |
| `vmostafa hosts` | Show all hosts, their health, and where each VM is |
| `vmostafa migrate NAME --to HOST` | Move a running VM |
| `vmostafa migrate NAME --cancel` | Stop a move that is going on |

| Option of `host start` | Meaning (only needed the first time) |
|---|---|
| `--name NAME` | Name of this host |
| `--controller IP:PORT` | Where the controller is (default `127.0.0.1:7700`) |
| `--key FILE` | The key of the cluster (default: the one on this computer) |
| `--listen IP` | Address for other hosts (default `127.0.0.1`) |
| `--mem SIZE` | Most memory for all VMs (default: no limit) |

| Option of `migrate` | Meaning |
|---|---|
| `--pause MS` | The longest pause that is fine (default 200) |
| `--at-most MS` | Accept this if it cannot get shorter |
| `--speed MB` | Most megabytes per second (default: no limit) |
| `--progress` | Show how far it is, also without a terminal |

One computer can play two hosts, each with its own folder:

```bash
vmostafa controller start
vmostafa host start --name A
VMM_HOME=~/hostB vmostafa host start --name B
vmostafa run --name web
vmostafa migrate web --to B
vmostafa hosts
```

From then on, `run`, `start` and `delete` on these hosts need the controller. After a restart
of the computer, start the controller and the hosts again. VMs that already run go on without
them.

For real hosts, see [several computers](several-computers.md).

## Sick hosts

| Command | Purpose |
|---|---|
| `vmostafa mode` | Show what happens to a sick host |
| `vmostafa mode off`, `advise`, `auto` | Nothing, give advice (default), or move its VMs |
| `vmostafa watch [--all] [--once] [--json]` | Follow what happens |
| `vmostafa why HOST [--raw]` | Explain the verdict about a host |
| `vmostafa clear HOST` | A host that was sick may get VMs again |
| `vmostafa dashboard [--port PORT]` | The page of the window, for a web browser |

## The lab

Simulated hosts on this computer. They are called `lab1`, `lab2` and so on.

| Command | Purpose |
|---|---|
| `vmostafa lab setup [OPTIONS]` | A complete lab, with busy VMs and hosts that get sick. It asks for your password. |
| `sudo vmostafa lab up [OPTIONS]` | Only the hosts, without VMs |
| `vmostafa lab status` | Show the hosts, their faults, and where the controller runs |
| `vmostafa lab disk NAME --size SIZE` | A new disk that all hosts can use. `--image FILE` takes an existing one, `--remove` removes it. |
| `vmostafa --host lab1 COMMAND` | Any command of this page, on that host |
| `vmostafa lab exec HOST COMMAND` | Any program, on that host. `switch` is the place outside all hosts. |
| `vmostafa lab down` | Stop all VMs and remove the hosts. VMs and disks are there again in the next lab. `--demo` also deletes the VMs of `lab setup`. |

| Option | For | Meaning |
|---|---|---|
| `--hosts N` | both | 1 to 8 (default 3) |
| `--cpus N` | both | Processors of each host (default 2) |
| `--mem SIZE` | both | Memory of each host (default `2G`) |
| `--controller HOST` | both | Run it on this host. By default, it is outside, where no fault reaches it. |
| `--vms N[,N...]` | `setup` | VMs of each host: one number for all, or one for each (default 2) |
| `--work KIND` | `setup` | `mixed` (default), `disk`, `cpu`, `memory` or `nothing`. Or real apps, see below. |
| `--sick HOST:FAULT:STRENGTH[,...]` | `setup` | Who gets sick, and of what |
| `--after SECONDS`, `--for SECONDS` | `setup` | When (default 30), and for how long (default 0: until you heal it) |
| `--mode MODE` | `setup` | `off`, `advise` or `auto` (default) |
| `--check` | `setup` | Only say if this is possible |

### Real apps in the lab

| `--work` | In each VM |
|---|---|
| `web` | Web server (Nginx) |
| `database` | Database (PostgreSQL) |
| `cache` | Cache (Redis) |
| `web-database` | Nginx and PostgreSQL |
| `apps` | A different one of these four for each VM |

```bash
make debian                           # once, if guest/out/debian.img is missing
vmostafa lab setup --work web-database --vms 1 --sick lab1:disk-delay:severe
```

Each VM gets its own copy of `guest/out/debian.img` and 512 MB of memory, and up to 512 MB
more on the disk for what it writes. 1 GB of the disk must stay free. The lab is ready when
all apps have answered. That may take up to 4 minutes, and then it gives up.
`vmostafa lab down --demo` deletes the VMs and the copies.

### Making a host sick

```bash
vmostafa fault inject lab1 disk-delay severe --after 10 --for 60
vmostafa fault clear lab1
```

`all` instead of a host means every host. `vmostafa fault` lists all kinds:

| Fault | mild | medium | severe | What it is like |
|---|---|---|---|---|
| `disk-delay` | 5 ms | 20 ms | 80 ms | A dying disk that repeats each request |
| `disk-stall` | 100 ms | 500 ms | 2 s | Every 5 seconds, a disk does nothing at all |
| `packet-loss` | 0.5% | 2% | 8% | A bad cable |
| `net-delay` | 2 ms | 10 ms | 50 ms | An overloaded switch |
| `cpu` | 80% left | 50% left | 25% left | A processor that is too hot |
| `memory` | 5% taken | 15% taken | 30% taken | Too little memory. This needs swap space. |

A number works too, such as `disk-delay 12`.

**Exit codes** of `vmostafa`: 0 success, 1 failed, 2 wrong usage, 3 not found, 4 refused,
because it would not be safe.

## One VM without a manager

`vmostafa-run` is the hypervisor itself. `vmostafa` starts one for each VM, but it also works
alone, in your terminal.

```bash
vmostafa-run --kernel build/testos.bin --mem 64M --cmd "counter 10 500"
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

**Linux** starts in the same way:

```bash
vmostafa-run --kernel guest/out/bzImage --initrd guest/out/initramfs.cpio.gz \
          --mem 256M --cmd quiet --disk disk.img
```

Every key goes to the guest, including Ctrl-C. Type `exit` or `poweroff` to
stop the VM, or press Ctrl-A and then X to stop it from outside.

`make linux` creates `disk.img`, a 256 MB disk. The guest shows it as `/disk`,
and files there are kept when the VM stops. Everything else is lost. With
`--cmd "vmm.run=/disk/job.sh"`, the guest runs that script and stops.

## Programs in the test OS

The project has a small 64-bit operating system of its own, to test the hypervisor. Its
programs start with `--cmd`:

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

Without `--kernel`, `vmostafa-run` runs four tiny 16-bit programs: `hello`, `invalid`,
`outside` and `hang`.

`vmostafa-run --kernel build/testos.bin --cmd selftest` ends like this:

```text
  [ ok ] bad addresses are refused
  [ ok ] unknown hypercalls are refused
selftest: 20 passed, 0 failed
```

## Build and test

```bash
make            # build the hypervisor and the test OS
make run        # boot the test OS and run its self-test
make guest      # build a Linux kernel for the VM (once, a few minutes)
make linux      # boot Linux and open a shell in it
make test       # run every test (needs "make guest" first)
make test-lab   # test the fault lab (needs sudo)
make fuzz MINUTES=10   # attack the virtual devices, with memory checks on
HOURS=8 bash tests/overnight.sh   # the long tests, for one night
sudo make install      # optional: use "vmostafa" in every folder
```

`make guest` downloads the kernel source from the Ubuntu package `linux-source-6.8.0`, so it
works on Ubuntu 24.04 and systems based on it. For other systems, see the first lines of
`guest/build.sh`.

| Test | Needs |
|---|---|
| `make test` | About 20 minutes. Some parts of the network test may ask for your password. |
| `make test-lab` | Your password, and a computer that has nothing else to do |
| `bash tests/labsetup.sh` | The same, for the form of the lab |
| `make test-apps` | Real programs in Debian. First: `make debian` |
| `make compare` | QEMU |

## Files and folders

| Folder | Content |
|---|---|
| `~/.local/share/vmm` | One folder for each VM. `VMM_HOME` chooses another place. |
| `~/.local/share/vmm/.disks`, `.snapshots` | What was made in the window |
| `~/.local/share/vmm-controller` | The controller: its key, its journal and `events.log`. **Keep a copy of it.** `limits.json` here changes the rules. |
| `~/.local/share/vmm-lab` | The lab, with the disks and VMs of its hosts |

The folders have `vmm` in their names because the project was called so until v0.5.

## Source code

| Path | Content |
|---|---|
| `include/vmm_abi.h` | The contract between the hypervisor and the test OS |
| `cli/` | The `vmostafa` command |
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
| `core/demo.c` | Four tiny 16-bit programs, the simplest test |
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
| `tests/` | All tests. `m1.sh` to `m11b.sh` belong to the [milestones](milestones.md). |
