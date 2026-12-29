<img src="gui/vmm.svg" width="96" alt="The logo of vMostafa">

# vMostafa

**A small hypervisor for Linux that notices when a host is sick but not dead, and
moves its virtual machines to a healthy host while they keep running.**

![Three hosts in the window. lab1 has a slow network](doc/images/gui.png)

- [What is it for?](#what-is-it-for)
- [How it works](#how-it-works)
- [What it can do](#what-it-can-do)
- [Installation](#installation)
- [Tutorial](#tutorial)
- [If something does not work](#if-something-does-not-work)
- [Documentation](#documentation)

## What is it for?

A host that is dead is easy to notice: it does not answer any more. A host that is
**sick** is harder. Its disk is dying, its network cable is bad, or its processor is
too hot. It still answers, so every simple check calls it healthy. But everything on
it is slow, and whoever waits for it is slow, too.

vMostafa compares all hosts with each other, once per second. If one of them is much
slower than the others, and its virtual machines (VMs) suffer, it says why. If you
allow it, it moves the VMs away, without turning them off.

It is written in C on top of KVM, the part of Linux that runs guests directly on the
processor. It does not use QEMU or any other hypervisor.

**It is made for learning and experiments, not for real servers.** So far, it was only
tested with simulated hosts on one laptop, never between real computers. The
[final report](doc/final-report.md) says what was reached, and what was not.

## How it works

```text
                        controller
              compares the hosts, and decides
              /             |              \
         reports,        reports,        reports,
         once per        once per        once per
          second          second          second
            |               |               |
     +-------------+ +-------------+ +-------------+
     |   host A    | |   host B    | |   host C    |
     |  VM    VM   | |  VM         | |  VM    VM   |
     +-------------+ +-------------+ +-------------+
            \               |               /
                       shared disks
```

| Part | What it does |
|---|---|
| **VM** | A complete computer in one Linux process. Its processor is a thread, its memory is the memory of the process, and its disk is a file. |
| **Host** | A computer that runs VMs. It measures its disk, network, processors and memory, and how long its VMs have to wait. |
| **Controller** | One program for all hosts. It knows where each VM is, finds sick hosts, and decides which VM moves where. |

**When a VM moves,** it keeps running while its memory is copied to the new host. Then
it stands still for about 0.12 seconds for the last part. Its disk image is not copied,
so both hosts must be able to reach it. The controller decides exactly once where the
VM belongs, so it never runs twice, whatever fails on the way.

**Not every slow VM means a sick host.** So there are different answers:

| What it sees | What it does |
|---|---|
| One host is slow, and its VMs suffer | Moves the VMs away |
| One VM takes too much from the others | Limits it first |
| One VM is slow, and its host is fine | Tells you |
| All hosts are slow | Tells you, because moving would not help |

## What it can do

- **Run real systems:** Linux, a complete Debian with a web server and databases, or
  a small 64-bit operating system written for this project
- **Manage VMs:** create, start, pause, stop, limit and delete them, use their console,
  and save them in snapshots
- **Move running VMs** between hosts, and find sick hosts by itself
- **Simulate a cluster:** a lab with up to 8 hosts on one computer. You choose the
  hosts, their VMs, where the controller runs, and who gets sick, of what and when.
- **Be used your way:** in a window, in a web browser, or at the terminal

Compared with QEMU 8.2 on the same laptop:

| | vMostafa | QEMU |
|---|---|---|
| Random reads, 4 KB (per second) | 74,050 | 74,676 |
| Network, VM to host (MB/s) | 4,705 | 4,590 |
| Extra memory per VM (MB) | 6.0 | 42.9 |
| Start and stop Linux (ms) | 196 | 219 |

It needs less memory because it does much less: one processor per VM, only Linux
guests, no graphics and no USB. QEMU's network is faster if the kernel helps it
(`vhost`). [All numbers](doc/final-report.md#compared-with-qemu)

## Installation

You need a computer with an Intel or AMD processor, and Ubuntu 24.04, Linux Mint 22 or
a similar Linux.

**1. Check that the processor can run VMs.** This file has to exist:

```bash
ls -l /dev/kvm
```

If it does not, switch on "virtualization" (VT-x or AMD-V) in the BIOS. Inside another
VM, it usually does not work.

**2. Install what is needed to build it:**

```bash
sudo apt install git build-essential e2fsprogs cpio flex bison bc libelf-dev \
                 libssl-dev busybox-static iptables
sudo apt install libwebkit2gtk-4.1-dev      # only for the window
```

**3. Download and build it:**

```bash
git clone https://github.com/moudzx/vMostafa
cd vMostafa
make
make guest      # builds the Linux for the VMs. Some minutes, only once
```

**4. Optional:** `make menu` puts an icon into your menu. `sudo make install` lets you
write `vmostafa` instead of `./vmostafa`, in every folder.

## Tutorial

It takes about 20 minutes. Do the first two parts in any order. The third one shows what
vMostafa is really about.

### 1. Your first VM, in the window

```bash
./vmostafa-gui
```

1. Press **New VM**, give it the name `first`, and create it.
2. Press **Console**, and then Enter. You are in a Linux of its own. Try `uname -a`, or
   `ls /`.
3. Close the console. The VM goes on.
4. Press the name of the VM. Here you can pause it, limit its processor, save a
   snapshot, stop it, and delete it.

### 2. The same at the terminal

```bash
./vmostafa run --name demo --no-net           # create a VM and start it
./vmostafa list                               # show all VMs
./vmostafa console demo                       # leave it with Ctrl-A, then D
```

A snapshot saves a running VM. Later, it goes on exactly where it was:

```bash
./vmostafa snapshot demo demo.snap --stop     # save it and turn it off
./vmostafa restore demo.snap --name copy      # it goes on
```

Clean up:

```bash
./vmostafa stop copy
./vmostafa delete copy --yes
./vmostafa delete demo --yes
rm demo.snap
```

### 3. A host gets sick

The lab simulates several hosts on your computer, so nothing real has to break.

1. In the window, press **Set up a lab**.
2. Keep the values: 3 hosts with 2 VMs each. `lab1` gets slow disks after 30 seconds, and
   the VMs of a sick host move.
3. Press **Start the lab**, and type your password. Only root can create simulated hosts.
4. Wait. About five seconds after its disk has become slow, `lab1` is sick, and the
   window says why. Then all its VMs leave for other hosts by themselves, while they run.
5. Press **Make it sick** at another host, and try something else.
6. Press **Stop the lab**. This also deletes the VMs that the form has made.

The form refuses what your computer cannot do, and warns about plans that make no sense.

**The same at the terminal:**

```bash
./vmostafa lab setup --hosts 3 --vms 2 --sick lab1:disk-delay:severe --after 30 --for 120
./vmostafa --host lab1 hosts                  # where is each VM?
./vmostafa --host lab1 why lab1               # why is it sick?
./vmostafa --host lab1 watch --once           # what has happened?
./vmostafa lab down --demo
```

### 4. A VM with a disk and a network

```bash
sudo ./vmostafa network up                    # once after each start of the computer
truncate -s 256M web.img && /usr/sbin/mkfs.ext4 -q web.img
./vmostafa run --name web --disk web.img --console
```

The last command prints the address of the VM, such as `10.77.0.11`, and opens its
console. In the VM, make a small website. It is on the disk, so it is still there after a
restart:

```bash
mkdir -p /disk/www
echo "<h1>Hello from my own VM</h1>" > /disk/www/index.html
httpd -h /disk/www
```

Now open `http://10.77.0.11` in your browser. VMs reach each other, your computer and the
internet. Other computers cannot reach them.

### 5. A complete Debian

```bash
sudo apt install debootstrap debian-archive-keyring
make debian                                   # once: with Redis, Nginx and PostgreSQL
./vmostafa run --name debian --image guest/out/debian.img --mem 1G --console
```

The console logs you in as root. To turn it off, type `poweroff`. Each VM needs its own copy
of the image.

### 6. Several computers

There are commands for real hosts, too, but nobody has tried them between real computers
yet. If you want to be the first: [Several computers](doc/several-computers.md).

## If something does not work

| Problem | Solution |
|---|---|
| `/dev/kvm`: permission denied | `sudo usermod -aG kvm $USER`, then log out and in again |
| There is no `vmostafa-gui` | Install `libwebkit2gtk-4.1-dev`, and run `make` again. Or use `./vmostafa dashboard` and a browser. |
| A VM has no network | `sudo ./vmostafa network up` |
| "A lab is already running" | `./vmostafa lab down` |
| A VM does not react | `./vmostafa log NAME` shows what it printed. `./vmostafa stop NAME --force` turns it off. |
| A host is healthy again, but gets no VMs | `./vmostafa clear HOST` takes its mark away |
| Something else | `./vmostafa help`, or [report it](https://github.com/moudzx/vMostafa/issues) |

## Documentation

| | |
|---|---|
| [Commands](doc/commands.md) | Every command and option, the test programs, and the source code |
| [Several computers](doc/several-computers.md) | A cluster of real hosts, step by step |
| [Paper (PDF)](doc/paper.pdf) | The whole project in 11 pages: the idea, the design, the measurements, and a demonstration |
| [Final report](doc/final-report.md) | What was tested, what was reached, and what is missing |
| [How it was built](doc/milestones.md) | How each part works, in detail, with its tests and problems |
| [Design document (PDF)](doc/design-document.pdf) | Requirements and architecture, written before the code |
| [Changes](CHANGELOG.md) | What is new in each version |

## Licence

[Apache 2.0](LICENSE). The Linux kernel and the programs that run inside a VM have
licences of their own.
