# Milestone 8: Fault lab

**Goal:** several simulated hosts on one computer that can be made sick on
purpose, exactly as strongly as wanted, without touching the real computer.

Milestones 9 and 10 learn to recognise a sick host. For that, they need hosts
whose sickness is known.

## Try it

```bash
sudo ./vmm lab up
./vmm lab status

./vmm lab disk web --size 256M
./vmm --host lab1 run --name web --disk ~/.local/share/vmm-lab/disks/web
./vmm lab exec switch ping -c 3 10.77.0.11       # the address of web

./vmm fault inject lab1 net-delay severe
./vmm lab exec switch ping -c 3 10.77.0.11       # 50 ms slower
./vmm --host lab1 migrate web --to lab2          # leave the sick host
./vmm lab exec switch ping -c 3 10.77.0.11       # fast again

./vmm fault clear
./vmm lab down
```

Only `lab up` needs `sudo`. The VMs, and everything else in the lab, run
without root rights. Your own VMs and their network are not touched.

## Commands

| Command | Purpose |
|---|---|
| `sudo vmm lab up` | Create the hosts. Options: `--hosts 3 --cpus 2 --mem 2G` |
| `vmm lab status` | Show the hosts and their faults |
| `vmm lab disk NAME --size SIZE` | A new disk that all hosts can use. `--image FILE` takes an existing one. |
| `vmm --host lab1 COMMAND` | Any `vmm` command, on that host |
| `vmm lab exec HOST COMMAND` | Any program, on that host |
| `vmm fault` | Show all kinds of faults |
| `vmm fault inject HOST FAULT STRENGTH` | Make a host sick. `all` means every host. `--for 30` ends it after 30 seconds. |
| `vmm fault clear [HOST]` | Make it healthy again |
| `vmm lab down` | Stop all VMs and remove the lab. VMs and disks are there again after the next `lab up`. |

## The faults

| Fault | mild | medium | severe | What it is like |
|---|---|---|---|---|
| `disk-delay` | 5 ms | 20 ms | 80 ms | A dying disk that repeats each request |
| `disk-stall` | 100 ms | 500 ms | 2 s | Every 5 seconds, a disk does nothing at all |
| `packet-loss` | 0.5% | 2% | 8% | A bad cable |
| `net-delay` | 2 ms | 10 ms | 50 ms | An overloaded switch |
| `cpu` | 80% left | 50% left | 25% left | A processor that is too hot |
| `memory` | 5% taken | 15% taken | 30% taken | Too little memory, so Linux moves some of it to disk |

A number works too, such as `vmm fault inject lab1 disk-delay 12`. One host can
have several faults at once.

All of them have one thing in common: the host still answers. A simple check
such as "does it respond to a ping?" would call it healthy.

## How a host is simulated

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

### Nothing may stay behind

A forgotten fault would make a computer slow, and nobody would know why. So:

- Networks and their faults belong to processes. When these end, Linux removes
  everything.
- A second process does nothing but wait for the end of the first one. Then it
  removes the disk layers and the control groups, also after a crash.
- If both are killed, `sudo vmm lab down` or the next `lab up` cleans up.

### Rights

The service runs as root, and it takes orders from you. It accepts them only
from the user who called `sudo`, and the kernel tells it who that is. Programs
in the lab run with your rights, and cannot get more, not even with `sudo`.

### What really happened

`~/.local/share/vmm-lab/faults.log` has the exact time, host, kind and strength
of each fault. Milestone 9 compares its verdicts with this list.

## Changes outside the lab

- After a move, the new host forgets what its cache knows about the disk,
  because the old host has written to it. On one computer without the lab,
  both have the same cache, so this could not go wrong until now.
- A disk can be a block device when its VM moves.

## Code

| File | Content |
|---|---|
| `lab/service.c` | Creates the hosts, injects faults, cleans up |
| `lab/dm.c` | Disk layers, directly through the kernel's interface |
| `lab/commands.c` | `vmm lab`, `vmm fault` and `vmm --host` |
| `tests/labprobe.c` | Measures disk, network and processors, without knowing the faults |

## Tests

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

### Results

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

## Problems found on the way

**A VM that slept forever.** This was a bug of milestone 7, and the tests on the
laptop found it. It is fixed in v0.3.1. See
[milestone 7](m7-live-migration.md).

**A host that came too early.** On the laptop, the lab did not start at first.
The first host asked for the controller's key while the controller was still
saving it. In the emulated machine, saving takes no time, so nobody noticed.

**Tested only as root.** In the emulated machine, all tests had run as root. As
a normal user, `ping` was not allowed in the lab. The tests now also run as a
normal user there.

## Limits

- The faults are simulated. A real dying disk may behave less regularly.
- The memory fault needs swap space. Its limit is exact, but Linux often moves more
  to the disk than it has to.
- Linux rounds waits of more than about 50 ms up by as much as 8 ms. So a disk
  delay of 80 ms takes up to 88 ms.
- A busy laptop disturbs the measurements. Do not work on it during
  experiments.
- The VMs in the lab cannot reach the internet.
- Your browser cannot reach them either. Use `vmm lab exec switch curl ...`.
- One lab at a time

## Next

Milestone 9 measures every VM and host ten times per second, finds the sick
host with rules, and moves its VMs away. See [all milestones](milestones.md).
