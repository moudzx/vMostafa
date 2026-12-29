# How it works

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

## The parts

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

The exact rules are in [milestone 9](milestones.md#milestone-9-rules-and-automatic-moves).

## Compared with QEMU

Both ran the same Linux on the same laptop. This is QEMU 8.2 without `vhost`:

| | vMostafa | QEMU |
|---|---|---|
| Random reads, 4 KB (per second) | 74,050 | 74,676 |
| Network, VM to host (MB/s) | 4,705 | 4,590 |
| Extra memory per VM (MB) | 6.0 | 42.9 |
| Start and stop Linux (ms) | 196 | 219 |

It needs less memory because it does much less: one processor per VM, only Linux
guests, no graphics and no USB. QEMU's network is faster if the kernel helps it
(`vhost`). [All numbers](final-report.md#compared-with-qemu)
