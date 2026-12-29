# vMostafa: Final report for v1.0

What did this project promise, what does it do, and what is missing? The
promises are the requirements and tests in the
[design document](design-document.pdf), which was written before the code. There,
the project and its command still have their old name, "vmm".

All numbers come from one laptop (13th Gen Intel Core i7-13620H, Linux 6.8).
Most of them were measured in the night of 28 December 2026, in three hours. The
tests of milestones 1 to 3 ran some hours earlier.

**What was added after that night:** a form that sets up a complete lab, a
controller that can run on a host of the lab, faults that begin later, and the
new name. In the process of a VM, only its name in the messages changed. On 29
December, `make test`, `make test-lab` and the tests of the form passed with the
final version. The long tests were not repeated.

## In short

- **All 42 "Must" requirements for features are built and tested**, many of them
  with fewer repeats than planned. One of the two "Should" is missing: more than
  one processor per VM. The only "Could", QEMU as a second hypervisor under the
  same detector, was planned for v1.1 and is not built.
- **Of the 9 quality requirements, 6 were reached.** Three need tests that run
  much longer than these did: 1,000 moves in a row, 24 hours without a needless
  move, and 72 hours for the whole system. In the shorter tests, nothing failed.
- **Machine learning was not needed to find sick hosts.** The rules were as good.
- **It was never tried between real computers.** All hosts were simulated on one
  laptop. So it is a working system for learning and experiments, not one for
  real servers.

## Quality

| Requirement | Goal | Result | |
|---|---|---|---|
| Startup | Linux starts within 1 s | 95% of 30 starts within 0.2 s | Reached |
| Memory | At most 15 MB more per VM | 6.0 MB | Reached |
| Disk speed | 70% of a tuned QEMU | 93% to 107% | Reached |
| Network speed | 60% of a tuned QEMU | 103% and 117% | Reached |
| Pause of a move | 95% within 300 ms | 95% within 125 ms | Reached |
| 1,000 moves in a row | None lost or wrong | 75 moves for each of four VMs, none lost or wrong | Not tested so long |
| Cost of measuring | At most 2% of a processor | 0.8% | Reached |
| Time to recognise a sick host | Half within 10 s with rules, 5 s with ML | Rules: 5.3 s. ML did not make it faster. | Rules: reached |
| False alarms | At most 1 needless move in 24 hours | None in 22 minutes | Not tested so long |
| 72 hours of everything | No crash, no wrong data | 31 minutes with 51 faults and 60 moves, nothing wrong | Not tested so long |

## Compared with QEMU

The same kernel, disk image, memory and processor. 30 rounds in random order, the
median of each. QEMU 8.2.2 was tuned with direct I/O and `io_uring`.

| | vMostafa | QEMU | QEMU microvm |
|---|---|---|---|
| Random reads, 4 KB (per second) | 74,050 | 74,676 | 73,602 |
| Random writes, 4 KB (per second) | 179,862 | 168,264 | 156,913 |
| Reading in order (MB/s) | 412 | 436 | 442 |
| Writing in order (MB/s) | 846 | 863 | 860 |
| Network, VM to host (MB/s) | 4,705 | 4,590 | 3,730 |
| Network, host to VM (MB/s) | 4,686 | 3,990 | 2,292 |
| Extra memory per VM (MB) | **6.0** | 42.9 | 40.1 |
| Start and stop Linux (ms) | 196 | 219 | 202 |

**How to read this fairly:**

- With help from the kernel of the host (`vhost`), QEMU's network is faster:
  up to 5,278 and 5,643 MB/s. `vmostafa` does not use that help.
- Most differences of the disk are smaller than the spread between rounds. So
  `vmostafa` is about as fast as QEMU, not faster.
- `vmostafa` is small because it does much less. QEMU supports other processors,
  Windows, graphics, USB, many disks and formats, and several processors per VM.

Before the tests, the design document predicted: a win at the start and in
memory, a tie for the processor, and a loss for disk and network. Disk and
network did better than that. The processor speed was not compared.

## Finding sick hosts

| | Result |
|---|---|
| Severe faults in the lab, 6 kinds, 4 times each | 24 of 24 recognised, and the VMs left by themselves |
| Time until then | Half within 5.3 s, the slowest after 9 s |
| 22 minutes without a fault | Nothing moved |
| All hosts have the same problem | Nothing moved |
| A VM that is itself too small | Reported, not moved |

**Machine learning.** A model learned from 6.4 million real requests to Redis,
Nginx and PostgreSQL. It was tested with runs that it had never seen:

| Question | Rules | With the model |
|---|---|---|
| Which host is sick? (F1) | 0.96 | 0.96 |
| Which VM is slow right now? (F1) | 0.61 | **0.83** |

So the rules decide, and the model tells you how much each VM suffers. For an
app that it does not know, its numbers can be very wrong. The design document
wanted the model to win at the first question, and it did not. Details are in
[milestone 10](milestones.md#milestone-10-how-slow-is-a-vm).

## Every test of the design

"Shorter" means: everything passed, but with less time or fewer repeats than
planned. What was not reached or not done is written in bold.

| Test | Planned | Done |
|---|---|---|
| T1.1 Test OS | 100 runs | Reached |
| T1.2 Linux starts | 100 starts within 1 s | Shorter: 30, within 0.2 s |
| T1.3 Start and stop | 1,000 VMs | Shorter: 200 |
| T1.4 A crash does not hurt others | Five kinds of crash | Reached |
| T1.5 Damaged kernels | 50 files | Reached |
| T2.1 Disk | 100 GB | Shorter: 20 GB |
| T2.2 Killed while writing | 200 times | Reached: every saved block was there |
| T2.3 Network | 1 hour | Shorter: 12 minutes, 1.5 TB (30 minutes for v0.2) |
| T2.4 Debian with real programs | No errors | Reached for v0.2, not repeated since |
| T2.5 CPU limits | Within 10% | Reached: 19.9% and 60.1% instead of 20% and 60% |
| T2.6 Attacks on the devices | 1 hour each | Shorter: 24 minutes each, 6.5 million attacks |
| T2.7 Commands | All, also wrong ones | Reached |
| T2.8 Speed and size | See above | Reached |
| T2.9 Eight VMs | 24 hours | Shorter: 12 minutes (30 minutes for v0.2) |
| T3.1 Snapshots | 200 times | Shorter: 75 times for each of four VMs |
| T3.2 Damaged snapshots | 500 files | Reached: 750 |
| T3.3 Changing memory | 200 moves | Shorter: 75 |
| T3.4 Pause | 200 moves, 300 ms | Shorter: 30, within 125 ms |
| T3.5 Failures during a move | 1,200 cases | Shorter: 96, never two running copies |
| T3.6 Memory that changes too fast | Finish or give up cleanly | Reached |
| T3.7 Clients during moves | Redis and PostgreSQL, 100 moves | **Not done.** Only our own TCP test, 3 moves |
| T3.8 Many moves in a row | 1,000 | **Not done** |
| T4.1 Lab up and down | 100 times | Shorter: 20 times (for v0.4) |
| T4.2 Strength of the faults | Within 10% | Reached (for v0.4) |
| T4.3 Measurements | Within 5%, cost 2% | Reached: 39.9% instead of 39.8%, cost 0.8% |
| T4.4 Severe faults | 180 | Shorter: 24, all recognised |
| T4.5 False moves | 24 hours | Shorter: 22 minutes |
| T4.6 Which cause? | 50 of each | Shorter: thousands of invented situations, few in the lab |
| T4.7 Policy | Every rule | Reached |
| T5.1 The same data a week later | Within 10% | **Not done** |
| T5.2 Known apps | F1 0.85, error 20% | **Missed:** 0.83 and 34% |
| T5.3 Unknown apps | F1 0.70 | **Missed:** 0.56 |
| T5.4 Unknown faults | F1 0.65 | Reached, but by the rules alone. Too little memory could not be tested. |
| T5.5 Better than simpler methods | F1 0.05 higher | **Missed:** the same |
| T5.6 C and Python agree | Within 0.000001 | Reached |
| T5.7 Do people understand the reasons? | 10 people | **Not done** |
| T6.1 Dashboard | Events within 2 s, keyboard only | Reached. Nobody checked it in grey, but each state has a word and a shape. |
| T6.2 New users | 5 people | **Not done** |
| T6.3 Security | Strangers refused, no root | Reached, with a shared key instead of certificates |
| T6.4 Long attacks | 24 hours each | Shorter: 24 minutes each. The migration was not attacked in this way. |
| T6.5 Everything together | 72 hours | Shorter: 31 minutes |
| T6.6 Real computers | At least two | **Not done** |
| T6.7 Three complete Linux hosts | One with a slow disk | **Not done** |
| T6.8 QEMU with one command | All tables and graphs | `make compare` makes the tables. There are no graphs. |
| T6.9 Older snapshots, 4 processors | Restored | Older snapshots: reached. **Four processors: not built** |

## What differs from the plan

| Planned | Built | Why |
|---|---|---|
| Up to 4 processors per VM (a "Should") | 1 | It touches the interrupts, snapshots and the pause of a move. The time went into moves that never run a VM twice. |
| A certificate for each host | One key for the cluster | No extra step for the user. The price: whoever takes over one host can pretend to be any other. |
| Five apps, 2,400 long runs for the model | Three apps, 165 short runs | Two hours instead of several days |
| Machine learning decides | Rules decide | It was not better |
| A dashboard in the browser | That, and a window of its own | Wished during the project |

## Before anyone uses it for real

1. Try it between real computers, with real network cards and switches.
2. Let it run for days, not for hours.
3. Run each VM as a user of its own. If a guest breaks out now, it could read the
   files of the user who started it.
4. Give each host its own key.
5. Let somebody else look for mistakes in the security.

It also needs a disk that all hosts can reach, and it does not restart VMs of a
host that has died completely.

## Repeat it

```bash
make test                          # about 20 minutes
make test-lab                      # the lab, needs sudo
bash tests/labsetup.sh             # the form for a lab, needs sudo
HOURS=8 bash tests/overnight.sh    # the long tests. HOURS=3 was used here
make compare                       # only QEMU
```
