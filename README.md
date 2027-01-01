<p align="center">
  <img src="gui/vmm.svg" width="112" alt="The logo of vMostafa">
</p>

<h1 align="center">vMostafa<br>Live Migration Away from Degraded Hosts<br>in a Small KVM Hypervisor</h1>

<p align="center"><b>A hypervisor for Linux, written in C, that runs and protects virtual machines (VMs) from gray failures.</b></p>


<p align="center">
  <a href="#install">Install</a> ·
  <a href="#first-vm">First VM</a> ·
  <a href="#degraded-host">Degraded host</a> ·
  <a href="#documentation">Documentation</a> ·
  <a href="#sec-eval">Results</a> ·
  <a href="#licence">Licence</a>
</p>

<p align="center" id="fig-win">
  <img src="doc/images/gui.png" width="100%" alt="The window with three VMs, on the laptop">
</p>
<p align="center"><b>Figure 1:</b> The window with three VMs, on the laptop.</p>

- **Runs virtual machines (VMs)** on top of KVM, without QEMU: a tiny Linux, or a
  complete Debian or Ubuntu ([Section 5](#sec-hyp))
- **Manages them** in a window, a browser or the terminal: consoles, limits, snapshots ([Section 2](#sec-use))
- **Moves running VMs** to another host, with a pause of about 0.12 seconds ([Section 6](#sec-mig))
- **Finds sick hosts** by comparing all of them, says why, and moves their VMs away ([Section 7](#sec-det))
- **Simulates a cluster** on one computer, and makes its hosts sick on purpose, also with real apps
  such as Nginx and PostgreSQL ([Section 8](#sec-lab))

It is made for learning and experiments, not for real servers. It was only tested on one
laptop, with simulated hosts. [How it works](doc/how-it-works.md)

> **Abstract.** Cloud systems recover well from hosts that stop, but poorly from hosts that keep answering while they have become slow. This paper presents vMostafa, an open-source hypervisor for Linux, written in C on top of KVM, that finds such hosts and moves their virtual machines (VMs) to healthy ones while they run. It joins four parts: a small hypervisor with virtio devices; a pre-copy migration protocol in which one durable decision transfers ownership, so that a VM never runs twice; a detector that compares hosts with each other and acts only if VMs suffer; and a laboratory that simulates up to eight hosts on one laptop and degrades them on purpose. On that laptop, disk throughput was 93 to 107% and network throughput 103 to 117% of QEMU without kernel assistance, with 6.0 instead of 42.9 MB of extra memory per VM. A VM that moved over a simulated gigabit link gave no answer for 119 ms (median). In 96 injected failures, no VM ran twice. All 24 severe faults were recognised, half of them within 5.3 s, and in 22 fault-free minutes nothing moved. A random forest estimated the slowdown of VMs better than the rules (F1 0.83 against 0.61), but did not find degraded hosts better. The system was never tested between physical computers.
>
> **Keywords:** hypervisor, KVM, virtio, live migration, gray failure, fault injection, machine learning

## 1 Introduction

A host that dies is easy to notice, because it stops answering. A host that is *degraded* is harder. Its disk repeats every request, its cable loses packets, or its processor is too hot. It still answers health checks, so it stays in service, and everything on it is slow. Huang et al. call this *gray failure* and report that it lies behind many incidents in a large cloud &#91;[1](#ref-1)&#93;. A study of 101 reports from 12 institutions shows that disks, memory, processors and networks can all fail in this way &#91;[2](#ref-2)&#93;.

Slow hosts cost more than their own work. A parallel job often finishes only with its last task, so a single slow machine delays all others &#91;[3](#ref-3), [4](#ref-4)&#93;. Restarting that task elsewhere hides the problem, but repeats work and leaves the host in service.

A virtualised system has another option. A running VM can be moved to a different host without the programs in it noticing &#91;[5](#ref-5)&#93;. This paper asks: *can a small system, seen as a whole, find a degraded host from outside its VMs, and move them away safely and soon enough to matter?* We built the complete system to answer it, from the first instruction of a guest to the decision to move it. The contributions are:

- a hypervisor of about 8,000 lines whose disk and network speed is close to that of QEMU (Section [5](#sec-hyp));
- a migration protocol with a simple safety argument, tested with failures at 12 points (Section [6](#sec-mig));
- a detector that separates a degraded host from a noisy VM, a VM that is too small, and a problem shared by all hosts (Section [7](#sec-det));
- a fault laboratory on one laptop, with a graphical setup (Sections [2](#sec-use) and [8](#sec-lab));
- an evaluation with the goals that were missed (Section [9](#sec-eval)).

<a id="sec-use"></a>

## 2 Using vMostafa

vMostafa runs on an x86-64 Linux with KVM, so the processor needs VT-x or AMD-V. It was built for Ubuntu 24.04 and Linux Mint 22. It can be used in a window, in a browser, or at the terminal. The [tutorial](doc/tutorial.md) goes through all of this, step by step.

<a id="install"></a>

### 2.1 Install

```bash
sudo apt install git build-essential e2fsprogs cpio flex bison bc libelf-dev \
                 libssl-dev busybox-static iptables libwebkit2gtk-4.1-dev
git clone https://github.com/moudzx/vMostafa
cd vMostafa
make && make guest        # some minutes, only once
sudo make install
```

<a id="first-vm"></a>

### 2.2 A first VM

`vmostafa-gui` opens the window (Figure [1](#fig-win)). It creates VMs, shows their consoles, and saves and restores snapshots. A checkbox turns the network for VMs on or off. The same at the terminal:

```bash
vmostafa run --name demo --no-net            # create a VM and start it
vmostafa console demo                        # leave it with Ctrl-A, then D
vmostafa list
vmostafa snapshot demo demo.snap --stop      # save it, and turn it off
vmostafa restore demo.snap --name copy       # continue it as a second VM
```

<a id="degraded-host"></a>

### 2.3 A degraded host

Press **Set up a lab** in the window. The form (Figure [2](#fig-form)) asks for a complete laboratory: how many hosts, which VMs, where the controller runs, and which host is degraded, how, and when. Values that the computer cannot support are refused with a reason, and plans that are possible but pointless get a warning.

<p align="center" id="fig-form">
  <img src="doc/images/lab-setup.png" width="60%" alt="The form that sets up a laboratory">
</p>
<p align="center"><b>Figure 2:</b> The form that sets up a laboratory.</p>

Keep the values, and start it. After 30 seconds, the disks of `lab1` become slow. A few seconds later, it is recognised, and its VMs leave (Figure [3](#fig-sick)). The window calls a degraded host *sick*.

<p align="center" id="fig-sick">
  <img src="doc/images/dashboard.png" width="100%" alt="lab1 has slow disks">
</p>
<p align="center"><b>Figure 3:</b> <code>lab1</code> has slow disks. It is recognised with a reason, and both of its VMs are moving. Taken in a small emulated machine, where a VM can look slow on a healthy host, too, because it waits for one of only two processors.</p>

The same works at the terminal:

```bash
vmostafa lab setup --hosts 3 --vms 2 \
   --sick lab1:disk-delay:severe --after 30
vmostafa --host lab1 why lab1                # why is it sick?
vmostafa --host lab1 hosts                   # where is each VM?
vmostafa lab down --demo
```

**With real applications:** under *The VMs work with*, choose for example *Web and database*. Each VM is then a Debian with Nginx and PostgreSQL, and both go on while their VM moves. At the terminal:

```bash
make debian                                  # once, it needs some minutes
vmostafa lab setup --work web-database --vms 1 --sick lab1:disk-delay:severe
```

**With your own image:** press **New VM**, choose a host of the lab, and as the disk *A copy of an image file*. Your image does not change. The [tutorial](doc/tutorial.md) shows more.

### 2.4 More than one computer

A controller and hosts can also be started on different computers. The commands exist and are [described in the documentation](doc/several-computers.md), but nobody has tried them there yet.

<a id="documentation"></a>

### 2.5 Documentation

| | |
|---|---|
| [Tutorial](doc/tutorial.md) | From the first VM to a sick host, and help if something does not work |
| [Commands](doc/commands.md) | Every command and option |
| [How it works](doc/how-it-works.md) | The idea and the parts, in short |
| [Several computers](doc/several-computers.md) | A cluster of real hosts |
| [Paper (PDF)](doc/paper.pdf) | The whole project in one text, with all measurements |
| Presentation ([PDF](doc/presentation.pdf), [PowerPoint](doc/presentation.pptx)) | The project in 13 slides |
| [Charts](ml/vis/README.md) | The results of the machine learning as pictures |
| [Final report](doc/final-report.md) | What was reached, and what was not |
| [Milestones](doc/milestones.md) | How each part was built and tested, in detail |
| [Design document (PDF)](doc/design-document.pdf) | The plan, written before the code |
| [Changes](CHANGELOG.md) | What is new in each version |

## 3 Background

**Hardware virtualisation.** A guest operating system expects to control the processor. Popek and Goldberg described when a hypervisor can allow this safely and efficiently &#91;[6](#ref-6)&#93;. Modern x86 processors support it directly: Intel VT-x and AMD-V run guest code at full speed in a mode of its own, and return to the hypervisor when the guest does something that it must not do alone. This return is a *VM exit*. KVM is the part of the Linux kernel that uses these extensions &#91;[7](#ref-7)&#93;. It does not provide a complete computer: a normal program has to supply memory, disks and network cards.

**virtio.** Imitating a real disk controller is slow, because its driver touches many registers. virtio is a standard for devices that know they are virtual &#91;[8](#ref-8)&#93;. Guest and device share queues in memory, so one notification can cover many requests. Figure [4](#fig-run) shows how these parts work together. Programs in the VM make system calls to the kernel of the VM, as on any Linux, so these do not reach the host. The disk and the network card are parts of vMostafa.

<p align="center" id="fig-run">
  <img src="doc/images/paper/how-a-vm-runs.svg" width="92%" alt="How a VM runs">
</p>
<p align="center"><b>Figure 4:</b> How a VM runs. Its code runs directly on the processor. KVM and vMostafa take part only when the VM needs help.</p>

**Pre-copy migration.** The memory of a VM is copied while it runs. Pages that change meanwhile are copied again, in rounds, until the rest is small enough for a short pause &#91;[5](#ref-5)&#93;.

## 4 System Overview

Figure [5](#fig-arch) shows the parts. Each *host* runs its VMs as normal Linux processes and measures them and itself ten times per second. Once per second, it sends a report to the *controller*. The controller is one program for the whole cluster. It keeps a journal of which host owns which VM, compares the reports, and answers with orders. Hosts move VMs directly between each other, so the controller never carries their memory. Disk images are not copied. They must be on storage that all hosts can reach.

<p align="center" id="fig-arch">
  <img src="doc/images/paper/architecture.svg" width="100%" alt="Architecture">
</p>
<p align="center"><b>Figure 5:</b> Architecture. Hosts send VMs directly to each other, here from A to B. The controller decides, but carries no guest data.</p>

**Design principles.** Three rules guided all parts. (1) *Never trust the guest*: whatever comes from a VM is copied once and checked before use. (2) *Never guess about ownership*: if it is not certain who may run a VM, nobody does. (3) *A needless move costs more than a late one*: evidence must agree before anything happens.

The project has about 22,400 lines of C for the hypervisor, commands, detector and laboratory, 2,500 lines for a 64-bit test operating system, and 11,100 lines of tests and tools for the model.

<a id="sec-hyp"></a>

## 5 The Hypervisor

**A VM is a process.** `vmostafa-run` opens `/dev/kvm`, creates a VM with one virtual processor, and registers a range of its own memory as guest memory (Figure [6](#fig-vm)). A guard region of 1 MB on both sides turns many mistakes in our own code into an immediate crash. The virtual processor is a thread that calls `KVM_RUN` in a loop. Linux schedules it like any other thread.

<p align="center" id="fig-vm">
  <img src="doc/images/paper/vm.svg" width="60%" alt="One VM is one process">
</p>
<p align="center"><b>Figure 6:</b> One VM is one process. The data of a disk request goes directly between the image and guest memory.</p>

**Devices.** The disk and the network card follow the virtio standard. When the guest notifies a device, KVM wakes the thread of that device without returning to our program first. The disk thread checks each address and passes the request to `io_uring`. A flush is answered only after `fdatasync` has finished. The network card moves packets of up to 64 KB between guest and a TAP device.

**Two guests.** Linux is an independent check, because it knows nothing about our code. A test operating system of our own can do what Linux never does: it verifies each block and page, counts without gaps, and attacks the devices with broken requests.

**Snapshots.** The complete state of a paused VM can be saved: memory, registers, interrupt chips, clocks and devices. Each section has two CRC32C checksums, and every value is checked again before use. Live migration sends the same state over the network.

**Containment.** A VM process has no root rights, cannot start programs, and may use only a fixed list of system calls. All connections between hosts use TLS 1.3 &#91;[9](#ref-9)&#93; with one shared key per cluster.

<a id="sec-mig"></a>

## 6 Live Migration

### 6.1 Copying

KVM records which pages the guest writes. It does not see what the hypervisor itself writes into guest memory, such as data from the disk, so these pages are recorded separately. Let $D_i$ be the data that changed during round $i$ and $B$ the measured speed. The VM is paused when the expected rest, $D_i/B$, is below the wanted pause (200 ms by default). If a VM changes memory faster than it can be sent, its processor time is reduced step by step. If that does not help within 30 rounds, the VM stays where it is, at its full speed.

### 6.2 One owner

Two running copies of a VM would write to the same disk and destroy it. The danger lies in the moment when everything has been sent and the connection breaks: neither host can know what the other one did. So a third program decides (Figure [7](#fig-prot)). For each migration, the controller records either *moved* or *cancelled*, exactly once, and saves it to its disk before it answers.

<p align="center" id="fig-prot">
  <img src="doc/images/paper/migration.svg" width="60%" alt="A migration">
</p>
<p align="center"><b>Figure 7:</b> A migration. The thick line shows where the VM runs. It never runs at two places.</p>

**Why it never runs twice.** The new host runs the VM only after the answer *moved*. The old host continues a VM that was sent completely only after the answer *cancelled*. The controller gives one of these answers per migration and repeats it for ever, also after a crash, because it was saved first. So at most one host can continue. The price is availability: if the controller fails within the few milliseconds of the change, the VM stands still until it is back. The old host therefore asks whether it is there just before the pause.

The disk image is protected by a lock on its file. The old host releases it before its last message, and the new one takes it.

<a id="sec-det"></a>

## 7 Finding Degraded Hosts

### 7.1 What is measured

Nothing is installed in a VM, and nobody looks into its memory. For each VM, the host reports the time that it ran and the time that it waited for a processor, its disk requests and their duration, its packets, and the part of its memory that was swapped out. For itself, the host times a small read of its disk five times per second and a ping to other hosts ten times per second, and reads the pressure on processors and memory from Linux.

### 7.2 From signal to verdict

Let $x_h$ be a signal of host $h$, such as the time for a small read, and $m$ the median of the other hosts. The signal is abnormal if

```math
x_h > 3\,m + c,
```

where $c$ is 3 ms for the disk and 1 ms for the network. Lost packets, memory and processors have limits of their own. An abnormal signal is not enough. The host is *degraded* only if at least half of its VMs that need this resource are slow, and if this holds in three of the last five seconds. Table [1](#tab-verdict) lists the other verdicts. They matter, because in most of them a move would not help.

<div align="center" id="tab-verdict">

**Table 1:** Verdicts, and what the automatic mode does.

| Verdict | Seen | Action |
|:---|:---|:---|
| Degraded | One host is far from the others, and its VMs are slow | Its VMs move away |
| Noisy VM | One VM takes most of the disk or processors | Limit it, then move it |
| VM problem | One VM is slow, all around it is fine | Report |
| Shared | Most hosts have the same problem | Report |
| Unsure | The host is slow, but no VM suffers | Keep watching |

</div>

### 7.3 Policy

A move is also a risk, so it is limited. At most two VMs leave a host at the same time, and at most three move in the cluster. The new host must be healthy and keep 20% of its memory and processors free. A moved VM stays for ten minutes. A degraded host is marked and receives no VMs until a person clears it. If two moves in a row did not help, the verdict was probably wrong, and the system stops and asks. By default it only gives advice. Moving VMs by itself has to be switched on.

<a id="sec-model"></a>

### 7.4 A model for the slowdown

The rules know that requests take longer, not what this means for the users of a VM. We trained a random forest &#91;[10](#ref-10)&#93; with 100 trees on 35 signals to estimate the *slowdown*: the 95th percentile of response times, divided by its value under the same load on healthy hosts. The data comes from 165 runs with Redis, Nginx and PostgreSQL, with 6.4 million measured response times. The trees run in C, in less than 10 microseconds.

<a id="sec-lab"></a>

## 8 The Fault Laboratory

A detector needs hosts whose fault is known. The laboratory builds up to eight hosts on one computer from parts of Linux: network namespaces and virtual cables of 1 Gbit/s, control groups for processors and memory, and an own device-mapper layer on each shared disk. Table [2](#tab-faults) lists the faults. The host always keeps answering. The exact time of each fault is recorded, and the measuring code never sees it. The VMs in it do simple work with disk, processor or memory, or they run real applications from a Debian image: Nginx, PostgreSQL, Redis, or a mixture. A VM can also start from a copy of any other disk image.

<div align="center" id="tab-faults">

**Table 2:** Faults of the laboratory.

| Fault | Mild | Medium | Severe |
|:---|---:|---:|---:|
| Disk delay, per request | 5 ms | 20 ms | 80 ms |
| Disk stall, every 5 s | 0.1 s | 0.5 s | 2 s |
| Packet loss, each direction | 0.5% | 2% | 8% |
| Network delay | 2 ms | 10 ms | 50 ms |
| Processor time left | 80% | 50% | 25% |
| Memory taken | 5% | 15% | 30% |

</div>

<a id="sec-eval"></a>

## 9 Evaluation

### 9.1 Setup

All results come from one laptop with a 13th generation Intel Core i7-13620H and Linux 6.8. Most were measured in the night of 28 December 2026, in three hours. After that night, the laboratory form was added, the commands were renamed, and the window got a new style. The regular tests and a shorter run of the fault test were repeated with that code, but not the long tests. Version 1.2 added real applications and copies of disk images to the laboratory, and did not change the code of the hypervisor, the migration or the detector. Unless noted, numbers are medians.

### 9.2 Speed and size

We compared vMostafa with QEMU &#91;[12](#ref-12)&#93; 8.2.2, with the same guest kernel, disk image, memory and processor cores. QEMU used direct I/O and `io_uring`. There were 30 rounds, each in random order. Figure [8](#fig-speed) shows the throughput. The target was 70% of QEMU for disks and 60% for the network. vMostafa reached 93 to 107% and 103 to 117%. For the disk, most differences are smaller than the spread between rounds, so the two are about equally fast. With `vhost`, where the kernel moves the packets, QEMU’s network is faster, up to 5,278 and 5,643 MB/s against our 4,705 and 4,686.

<p align="center" id="fig-speed">
  <img src="doc/images/paper/speed.svg" width="68%" alt="Throughput relative to QEMU’s standard machine">
</p>
<p align="center"><b>Figure 8:</b> Throughput relative to QEMU’s standard machine. Markers are medians of 30 rounds, lines the middle half.</p>

A VM needs 6.0 MB of memory besides that of its guest (Figure [9](#fig-size)). This is not a better design. vMostafa is small because it does much less: it has one processor per VM, and no graphics, USB or firmware. A desktop can still be used over the network (Figure [12](#fig-desk)).

<p align="center" id="fig-size">
  <img src="doc/images/paper/size.svg" width="66%" alt="Extra memory and time to start and stop Linux">
</p>
<p align="center"><b>Figure 9:</b> Extra memory and time to start and stop Linux.</p>

### 9.3 Migration

**Pause.** A VM with 512 MB that changed its memory all the time moved 30 times at 125 MB/s, the speed of gigabit Ethernet. A client that sent a packet each millisecond got no answer for 119.0 ms, and for at most 125.1 ms in 95% of the moves. The target was 300 ms.

**Correctness.** Four kinds of guests moved 75 times each: a counter, a program that verifies its memory, one that verifies its disk under load, and Linux with a file system. Nothing was missing, repeated or wrong.

**Failures.** At 12 points of a migration, the old host, the new host, the controller or the connection failed, 96 times in total. Two copies would have printed the same number twice. This never happened. 18 VMs were lost together with the host that they were on, as with any dead host.

### 9.4 Detection

Each of the six severe faults was injected four times into one of three hosts with six working VMs. All 24 were recognised, no other host was blamed, and the VMs left by themselves. Figure [10](#fig-det) shows the times: half within 5.3 s, the slowest after 9 s. Disk stalls and lost packets take longer, because they are rare events that must repeat before they count. In 1,350 s without a fault, nothing moved. A problem that all hosts shared caused no move either, and neither did a VM that was too small. The measurements cost 0.8% of one processor.

<p align="center" id="fig-det">
  <img src="doc/images/paper/detection.svg" width="68%" alt="Time until a severe fault was recognised, four injections each, rounded to seconds">
</p>
<p align="center"><b>Figure 10:</b> Time until a severe fault was recognised, four injections each, rounded to seconds.</p>

**Real applications.** One run with version 1.2 shows the whole chain with real applications. Three hosts had one VM each, with Nginx and PostgreSQL, and the disk of one host became slow by 80 ms. The host was called degraded after 5.1 s, and its VM ran on another host 8.4 s after the fault. A client asked Nginx twice per second. All 70 requests were answered, also during the move, the slowest in 0.26 s. PostgreSQL went on without a restart. With disk stalls, network delay and lost packets, the VMs left after 8, 6 and 12 s. With less processor time or memory, nobody left, because these applications need little of both. These are single runs, so they show that it works, not how long it usually takes.

### 9.5 What faults do to applications

Figure [11](#fig-apps) shows how much severe faults slowed real applications. The clients sent requests at fixed times, so requests queue up when a VM falls behind, and very large values mean that it no longer kept up. The same fault can stop one application and leave another untouched. Redis wrote to its disk in the background, so a slow disk did not matter. PostgreSQL waited for the disk after each change and became more than 200 times slower. Taking memory hurt nobody, because the applications did not need the part that was gone. Of 100 faults in the data, 39 slowed no application down. This supports the second condition of the detector: a slow host alone is no reason to move.

<p align="center" id="fig-apps">
  <img src="doc/images/paper/applications.svg" width="68%" alt="Slowdown of the 95th percentile of response times during severe faults, on the degraded host">
</p>
<p align="center"><b>Figure 11:</b> Slowdown of the 95th percentile of response times during severe faults, on the degraded host. Median of 4 to 6 runs per cell. “None” means below 1.5 times.</p>

### 9.6 Rules against the model

Table [3](#tab-ml) compares both on 33 runs that the model had never seen. The model is clearly better at saying whether a VM is slow right now. For the question that matters for a move, which host is degraded, it changed nothing. A degraded host shows itself in its own signals, and comparing them is enough. With applications that it had not seen, the model was much worse: F1 was 0.81 for Nginx, 0.57 for Redis, and 0.30 for PostgreSQL. So the rules decide, and the model only informs. The data has only 12 harmful host faults in these runs, too few to rank methods that are close to each other.

<div align="center" id="tab-ml">

**Table 3:** Rules and model on unseen runs (F1, higher is better).

| Question | Rules | With model |
|:---|---:|---:|
| Is this VM slow, in this second? | 0.61 | **0.83** |
| Is this host degraded, in this run? | 0.96 | 0.96 |
| Is a VM of an unknown app slow? (mean) | – | 0.56 |

</div>

### 9.7 Robustness

Table [4](#tab-rob) summarises the long tests. The device attacks ran on a build that stops at the first memory error. The last row had everything at once: random faults, moves by hand and moves by the system.

<div align="center" id="tab-rob">

**Table 4:** Long tests. None of them found an error.

| Test | Extent |
|:---|:---|
| Disk | 20 GB of mixed requests, every block compared |
| Killed while writing | 200 times, all 21,872 confirmed blocks were there |
| Network | 1.5 TB of TCP and 7.6 million UDP packets |
| Attacks | 3.6 million on the disk and 2.9 million on the network card |
| Snapshots | 75 for each of four guests; 750 damaged files, all refused |
| Eight VMs | 12 minutes, no process grew |
| Everything | 31 minutes, 51 faults, 60 moves |

</div>

### 9.8 Goals that were missed

The design set 47 tests before any code existed. Table [5](#tab-miss) lists what was not reached. Many other tests passed with less time or fewer repeats than planned. The [final report](doc/final-report.md) in the repository lists all of them &#91;[11](#ref-11)&#93;.

<div align="center" id="tab-miss">

**Table 5:** Goals that were missed or not tested as planned.

| Goal | Result |
|:---|:---|
| Model better than simpler methods by 0.05 (F1) | The same as the rules |
| F1 of 0.70 for unknown applications | 0.56 |
| 1,000 moves in a row | 75 for each guest |
| At most one needless move in 24 hours | None in 22 minutes |
| 72 hours of everything together | 31 minutes |
| Up to four processors per VM | One |
| At least two physical computers | Not done |

</div>

## 10 Lessons

**The rare moment must be forced.** In one failure test, one VM of 89 moved without an error and then did nothing any more. A timer signals the guest with a pulse of about a microsecond, and the VM had been saved in the middle of it. On the new host, the line was already high, so no later pulse was noticed. The bug could only be fixed reliably after a test put a VM into exactly this moment: without the change, two of three VMs stopped, with it none did.

**A detector can fool itself.** A large VM that moved filled the network cable. Its host then looked degraded, so two more VMs moved for nothing. Now a network problem does not count while a VM is moving, unless it was there before.

**Waiting is expensive.** The first version reached only 60% of QEMU’s speed for random writes. The virtual processor waited for a lock held by the disk thread, and each request caused a signal. With fewer signals, no waiting, and a short time of looking for more work before falling asleep, it reached 99% in the next comparison.

**Simple methods deserve a fair test.** We expected the model to win, and planned the project around it. Comparing it with rules on the same recorded data showed that it was not needed for the decision.

## 11 Limitations

- **One laptop.** All hosts were simulated. Real networks, switches and clocks behave less regularly, and shared storage was never tested.
- **Short tests.** Slow leaks and rare false alarms may not have shown up.
- **Shared disks are required,** and VMs of a host that died completely are not started elsewhere.
- **One controller.** Without it, VMs go on, but none can start or move.
- **Mild faults** such as 0.5% lost packets are too close to normal and are often not found.
- **Memory.** Memory faults do not always lead to a move. With one processor per host and VMs that work with memory, a VM left in only one of 7 tries. The host was called degraded, but the controller found no other host with enough room. The cause is not proven.
- **Security.** All hosts share one key, and a VM process can still open the files of its user. Nobody outside the project has reviewed the code.

vMostafa is therefore made for learning and experiments, not for real servers.

## 12 Related Work

**Hypervisors.** QEMU &#91;[12](#ref-12)&#93; supports many processors and devices. Firecracker &#91;[13](#ref-13)&#93; showed that a small VMM on KVM is enough for serverless workloads. vMostafa shares that idea, but adds live migration and a detector.

**Migration.** Clark et al. introduced the pre-copy method that we use &#91;[5](#ref-5)&#93;. Our protocol differs in who decides at the end: a third program with a journal, instead of the two hosts alone.

**Degraded components.** Fail-stutter fault tolerance argued early that components can be slow without having failed &#91;[14](#ref-14)&#93;. Gray failure &#91;[1](#ref-1)&#93; stresses that different observers see different things. Our second condition, that VMs must suffer, follows this view. Narya predicts host failures in Azure with rules and learning, and chooses between several actions &#91;[15](#ref-15)&#93;. It works at a much larger scale and before a failure. vMostafa reacts to a host that is already slow.

**Stragglers.** MapReduce starts backup copies of slow tasks &#91;[3](#ref-3)&#93;, and LATE improves which ones to choose &#91;[16](#ref-16)&#93;. These systems work inside one framework and repeat work. Moving the VM helps any program in it, but only if the cause is the host. A task that is slow because it received more data is not helped.

## 13 Conclusion

A small system can find a degraded host from outside its VMs and move them away while they run. In our laboratory, a severe fault was recognised within seconds, a moving VM was silent for about 0.12 s, and no injected failure ever led to two running copies. The most useful idea was not the learned model, but a comparison between hosts together with the question whether any VM suffers. The most important next step is a test between physical computers, followed by runs of days instead of minutes.

<a id="licence"></a>

## Licence and Availability

Code, tests and documentation are available under the [Apache 2.0 licence](LICENSE) &#91;[11](#ref-11)&#93;. The Linux kernel and the programs that run inside a VM have licences of their own. This paper describes version 1.2.

## Acknowledgements

An AI assistant (Claude, by Anthropic) wrote and debugged a large part of the code, tests and text of this project under the direction of the author, who ran the measurements on his laptop.

## References

<a id="ref-1"></a>
&#91;1&#93; P. Huang, C. Guo, L. Zhou, J. R. Lorch, Y. Dang, M. Chintalapati, and R. Yao. Gray failure: The Achilles’ heel of cloud-scale systems. In *HotOS*, pages 150–155, 2017.

<a id="ref-2"></a>
&#91;2&#93; H. S. Gunawi et al. Fail-slow at scale: Evidence of hardware performance faults in large production systems. In *USENIX FAST*, 2018.

<a id="ref-3"></a>
&#91;3&#93; J. Dean and S. Ghemawat. MapReduce: Simplified data processing on large clusters. In *OSDI*, 2004.

<a id="ref-4"></a>
&#91;4&#93; J. Dean and L. A. Barroso. The tail at scale. *Communications of the ACM*, 56(2):74–80, 2013.

<a id="ref-5"></a>
&#91;5&#93; C. Clark, K. Fraser, S. Hand, J. G. Hansen, E. Jul, C. Limpach, I. Pratt, and A. Warfield. Live migration of virtual machines. In *USENIX NSDI*, 2005.

<a id="ref-6"></a>
&#91;6&#93; G. J. Popek and R. P. Goldberg. Formal requirements for virtualizable third generation architectures. *Communications of the ACM*, 17(7):412–421, 1974.

<a id="ref-7"></a>
&#91;7&#93; A. Kivity, Y. Kamay, D. Laor, U. Lublin, and A. Liguori. kvm: the Linux virtual machine monitor. In *Linux Symposium*, 2007.

<a id="ref-8"></a>
&#91;8&#93; R. Russell. virtio: Towards a de-facto standard for virtual I/O devices. *ACM SIGOPS Operating Systems Review*, 42(5):95–103, 2008.

<a id="ref-9"></a>
&#91;9&#93; E. Rescorla. The Transport Layer Security (TLS) protocol version 1.3. RFC 8446, 2018.

<a id="ref-10"></a>
&#91;10&#93; L. Breiman. Random forests. *Machine Learning*, 45:5–32, 2001.

<a id="ref-11"></a>
&#91;11&#93; M. Mostafa. vMostafa. <https://github.com/moudzx/vMostafa>, 2026.

<a id="ref-12"></a>
&#91;12&#93; F. Bellard. QEMU, a fast and portable dynamic translator. In *USENIX Annual Technical Conference, FREENIX Track*, 2005.

<a id="ref-13"></a>
&#91;13&#93; A. Agache et al. Firecracker: Lightweight virtualization for serverless applications. In *USENIX NSDI*, pages 419–434, 2020.

<a id="ref-14"></a>
&#91;14&#93; R. H. Arpaci-Dusseau and A. C. Arpaci-Dusseau. Fail-stutter fault tolerance. In *HotOS*, 2001.

<a id="ref-15"></a>
&#91;15&#93; S. Levy et al. Predictive and adaptive failure mitigation to avert production cloud VM interruptions. In *USENIX OSDI*, 2020.

<a id="ref-16"></a>
&#91;16&#93; M. Zaharia, A. Konwinski, A. D. Joseph, R. Katz, and I. Stoica. Improving MapReduce performance in heterogeneous environments. In *USENIX OSDI*, 2008.

<a id="sec-demo"></a>

## A A Demonstration in Five Minutes

This order shows the idea of the project without slides. Close other programs first, and try it once before.

1. **The problem** (30 s). A dead host is easy to notice, a slow one is not.
2. **A healthy cluster** (1 min). Start `vmostafa-gui`, press *Set up a lab*, keep the values, and start it. Show the three hosts and their VMs.
3. **The fault** (1 min). After 30 s, `lab1` gets slow disks. Point out that it still answers. After some seconds, the window says that it is sick, and why.
4. **The rescue** (30 s). Both VMs move to other hosts and keep running. The one that suffers most goes first.
5. **The counter-example** (1 min). Press *Heal* at `lab1` and take its mark away. Then slow down the disks of *all* hosts: `vmostafa fault inject all disk-delay severe`. Nothing should move, because moving would not help.
6. **The numbers** (1 min). Show Figures [8](#fig-speed) and [10](#fig-det), and say what was not tested: real computers.

## B Commands

Table [6](#tab-cmd) lists the most important commands. The repository has [all of them](doc/commands.md), with their options.

<div align="center" id="tab-cmd">

**Table 6:** Main commands, after `vmostafa`.

| Command | Purpose |
|:---|:---|
| `run --name N` | Create a VM and start it |
| `list`, `show N` | All VMs, or one in detail |
| `console N` | Its text console |
| `pause`, `resume N` | Freeze it and go on |
| `limit N PERCENT` | Limit its processor time |
| `stop`, `start`, `delete N` | Turn it off or on, or forget it |
| `snapshot N FILE` | Save it while it runs |
| `restore FILE` | Continue it later |
| `hosts` | All hosts and their health |
| `migrate N --to HOST` | Move a running VM |
| `mode off\|advise\|auto` | What to do about degraded hosts |
| `why HOST` | Explain a verdict |
| `clear HOST` | A host is healthy again |
| `lab setup`, `lab down` | Start or stop a laboratory |
| `fault inject`, `clear` | Degrade a host, or heal it |
| `network up` | Prepare the network (root) |

</div>

## C How It Was Built

The project grew in versions that each worked on their own (Table [7](#tab-hist)). Each added its own tests, and all earlier ones had to pass again. Table [8](#tab-size) shows how large the parts are today.

<div align="center" id="tab-hist">

**Table 7:** Versions of the project.

| Version | Content |
|:---|:---|
| v0.1 | First instructions, the test operating system, and Linux |
| v0.2 | Virtual disk and network, several VMs, commands |
| v0.3 | Snapshots and live migration |
| v0.4 | Fault laboratory, rules and automatic moves |
| v0.5 | Slowdown model, dashboard, encryption, limited VM processes |
| v1.0 | Window, laboratory form, long tests |
| v1.1 | New style of the window, tutorial |
| v1.2 | Real applications and own images in the laboratory |

</div>

<div align="center" id="tab-size">

**Table 8:** Lines of the parts, rounded.

| Part | Lines |
|:---|---:|
| Hypervisor | 8,000 |
| Commands, controller, dashboard | 7,400 |
| Page of the window (HTML) | 1,600 |
| Fault laboratory and its setup | 3,500 |
| Rules, policy and model | 1,900 |
| Shared code | 1,300 |
| Window | 250 |
| Test operating system | 2,500 |
| Tests, and tools for the model | 11,100 |

</div>

## D A Desktop in a VM

A VM has no graphics card, but it can still run a desktop and show it over the network (Figure [12](#fig-desk)). XFCE draws on a virtual screen inside the VM, and a web page shows that screen, so the laptop needs only a browser. The VM is a copy of the supplied Debian with 3 GB of memory and one processor, the most that vMostafa gives a VM. This is a demonstration. Its speed was not measured.

<p align="center" id="fig-desk">
  <img src="doc/images/desktop.png" width="86%" alt="An XFCE desktop in a VM with Debian">
</p>
<p align="center"><b>Figure 12:</b> XFCE in a VM with Debian 12, on the laptop, seen over the network.</p>
