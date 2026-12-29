<img src="gui/vmm.svg" width="96" alt="The logo of vMostafa">

# vMostafa

**A small hypervisor for Linux that notices when a host is sick but not dead, and
moves its virtual machines to a healthy host while they keep running.**

![The window, with two running VMs and a snapshot](doc/images/gui.png)

- **Runs virtual machines (VMs)** on top of KVM, without QEMU: a tiny Linux, or a
  complete Debian or Ubuntu
- **Manages them** in a window, a browser or the terminal: consoles, limits, snapshots
- **Moves running VMs** to another host, with a pause of about 0.12 seconds
- **Finds sick hosts** by comparing all of them, says why, and moves their VMs away
- **Simulates a cluster** on one computer, and makes its hosts sick on purpose

It is made for learning and experiments, not for real servers. It was only tested on one
laptop, with simulated hosts. [How it works](doc/how-it-works.md)

## Install

You need Ubuntu 24.04, Linux Mint 22 or a similar Linux, and a processor with VT-x or
AMD-V.

```bash
sudo apt install git build-essential e2fsprogs cpio flex bison bc libelf-dev \
                 libssl-dev busybox-static iptables libwebkit2gtk-4.1-dev
git clone https://github.com/moudzx/vMostafa
cd vMostafa
make && make guest        # some minutes, only once
sudo make install
```

## Try it

In the window:

```bash
vmostafa-gui
```

Or at the terminal:

```bash
vmostafa run --name demo --no-net     # create a VM and start it
vmostafa console demo                 # leave it with Ctrl-A, then D
vmostafa list
```

**Then watch a host get sick.** Press **Set up a lab**, and start it. After 30 seconds,
the disks of `lab1` become slow. A few seconds later, it is recognised, and its VMs leave:

![A lab with three hosts. lab1 is sick, and its VMs are moving](doc/images/dashboard.png)

<sub>Recorded in a small emulated machine. A VM there can look slow on a healthy host, too.</sub>

The [tutorial](doc/tutorial.md) goes through all of this, step by step.

## Documentation

| | |
|---|---|
| [Tutorial](doc/tutorial.md) | From the first VM to a sick host, and help if something does not work |
| [Commands](doc/commands.md) | Every command and option |
| [How it works](doc/how-it-works.md) | The idea and the parts, in short |
| [Several computers](doc/several-computers.md) | A cluster of real hosts |
| [Paper (PDF)](doc/paper.pdf) | The whole project in one text, with all measurements |
| [Final report](doc/final-report.md) | What was reached, and what was not |
| [Milestones](doc/milestones.md) | How each part was built and tested, in detail |
| [Design document (PDF)](doc/design-document.pdf) | The plan, written before the code |
| [Changes](CHANGELOG.md) | What is new in each version |

## Licence

[Apache 2.0](LICENSE). The Linux kernel and the programs that run inside a VM have
licences of their own.
