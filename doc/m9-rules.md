# Milestone 9: Rules and automatic moves

**Goal:** recognise a host that is sick but not dead, explain why, and move its
VMs away before anybody has to do it by hand. Without machine learning, so that
every decision can be checked.

This completes the plan for v0.4.

## Try it

```bash
sudo ./vmm lab up
./vmm lab disk web --size 256M
./vmm --host lab1 run --name web --disk ~/.local/share/vmm-lab/disks/web
./vmm mode auto
./vmm watch                                      # leave this open

# in a second terminal: give the VM something to do
./vmm --host lab1 console web
while true; do dd if=/dev/vda of=/dev/null bs=4k count=1 iflag=direct; sleep 0.2; done

# in a third one
./vmm fault inject lab1 disk-delay severe
./vmm why lab1
./vmm hosts                                      # web is somewhere else now
./vmm fault clear
./vmm clear lab1                                 # lab1 may get VMs again
```

After some seconds, `vmm watch` shows something like this:

```text
alert     lab1: sick: a small read from its disk takes 87.6 ms. Normal is 1.2 ms; 2 of its 2 VMs that use the disk are slow
marked    lab1: it gets no more VMs. If it is healthy again: vmm clear lab1
move      lab1/web: to lab2, because its host is sick
moved     lab1/web: it runs on lab2 now
```

(From the emulated test machine. On a real computer, a healthy disk is faster.)

## Commands

| Command | Purpose |
|---|---|
| `vmm mode` | Show or change what happens: `off`, `advise` (default) or `auto` |
| `vmm watch` | Follow all verdicts, moves and problems. `--all`: from the beginning. `--once`: do not wait for more. `--json`: for programs. |
| `vmm why HOST` | The verdict, its evidence and the latest measurements. `--raw`: only the numbers. |
| `vmm clear HOST` | A host that was marked as sick is healthy again |
| `vmm limit NAME PERCENT` | Change how much of a processor a running VM may use |
| `vmm hosts` | Has a new column, `HEALTH` |

If this computer has no cluster of its own but a lab is running, these commands
ask the lab.

## From measurement to move

```text
 each host                              controller
 +-----------------------------+        +--------------------------------------+
 | 10 times per second: sample |  once  | rules:  compare the hosts            |
 | its VMs and itself          | -----> |         -> a verdict for each        |
 |                             |  per   | policy: may a VM move, and where to? |
 | vmm migrate, vmm limit      | <----- |         -> orders, events            |
 +-----------------------------+ second +--------------------------------------+
```

### What is measured

Everything comes from outside. Nothing looks into a VM: not at its memory, not
at its packets, and no program has to be installed in it.

| Of each VM | From |
|---|---|
| Time that it ran, and time that it wanted to run but had to wait | Linux scheduler |
| Disk requests, how long they took, and how long the current one has been waiting | Our virtual disk |
| Packets, and whether it still takes them | Our virtual network card |
| Memory that Linux has moved to the swap space | Linux |
| VM exits, and time that it was held by its own limit | The VM process |

| Of each host | From |
|---|---|
| How long a read of 4 KB takes | A small test of our own, five times per second |
| How long an answer from other hosts takes, and how many get lost | A ping to each host, ten times per second. The kernel answers it, so busy processors do not change the result. |
| Processors in use, waiting for processors, waiting for memory | Linux (`/proc` or the control group) |

Each VM process keeps its counters in a small file that the measuring process
has in its memory, too. So measuring costs the VM nothing, and works even while
its disk stands still.

In the lab, a host is only a part of the computer. The lab tells it how many
processors and how much memory it was promised. It does not tell anybody about
faults, and the measurements never look at the settings that a fault changes.

### The verdict

| What is seen | Verdict | What happens in mode `auto` |
|---|---|---|
| One signal of a host is far from the median of the other hosts, **and** at least half of its VMs that need this resource are slow | Sick | Its VMs move away |
| The host's disk is slow because one VM reads or writes most of the data. Or its processors are full, and one VM wants much more than all others. | Noisy neighbour | After 20 seconds, this VM gets a limit. If that is not enough after 30 more, it moves. |
| All processors are busy, but nobody stands out | Full | You are told |
| One VM is slow or stuck, and everything around it is fine | VM problem | You are told |
| Most hosts have the same problem | Shared problem | You are told. Moving would not help. |
| The host is slow, but no VM suffers | Unsure | It keeps watching |

"Far" means three times the normal value **and** a certain amount more:

| Signal | Abnormal from | Which VM is slow |
|---|---|---|
| Disk | 3 × normal + 3 ms | Its own requests take as long |
| Disk stands still | Twice for more than 1 s, or three times for more than 75 ms, within 15 s each | One of its requests took that long |
| Network | 3 × normal + 1 ms | It uses the network |
| Lost answers | 0.7% more than normal, and at least 3 | It uses the network |
| Memory | Programs wait for it in 10% more of the time | A part of its memory is in the swap space |
| Processors | VMs wait in 25% more of the time, while less than 70% of the processors are in use | It takes 1.5 times as long as without waiting |

All of this must be so in 3 of the last 5 seconds. With fewer than three hosts,
there is no median. Then a host is compared with its own past.

The numbers are in `detect/rules.c`. To change some, write them into
`limits.json` in the folder of the controller, such as `{"stay_s": 60}`, and
start it again. The names are those in `struct limits` in `detect/detect.h`.

### The policy

A wrong move costs more than a late one. So:

- At most two VMs leave a host at the same time, and at most three move in the
  whole cluster. A host that lacks processors or memory moves one at a time.
- A VM that was moved automatically stays for ten minutes.
- The new host must be healthy. After the move, 20% of its memory and of its
  processors must still be free.
- The VM that suffers most goes first. If the network is sick, the smallest one
  does, because it has the best chance to arrive.
- A sick host is marked, and gets no VMs until a person runs `vmm clear`. Not
  even by hand: `vmm run` and `vmm migrate` refuse.
- After a move that failed, it waits 10 seconds, then 20, then 40, and so on.
- 15 seconds after each move, it checks if the VM still has the same problem.
  If two moves in a row did not help, the verdict was probably wrong. Then it
  stops and asks a person. `vmm mode auto` continues.

The mode, the marks and the ten minutes are in the controller's journal, so
they survive a crash. All events are in `events.log`, next to it.

### Orders can get lost

The controller cannot reach a host by itself. Its orders are part of the answer
to the next report. It repeats an order until the host reports that it has it,
and the host does the same order only once. The move itself is an ordinary
`vmm migrate` with all the safety of [milestone 7](m7-live-migration.md).

## Code

| File | Content |
|---|---|
| `detect/rules.c` | From measurements to verdicts |
| `detect/policy.c` | From verdicts to moves |
| `detect/measure.c` | The format of a report |
| `cli/measure.c` | The measuring process of each host |
| `cli/automation.c` | Reports, events and orders in the controller |
| `cli/events.c` | `vmm mode`, `watch`, `why` and `clear` |
| `common/counters.h` | What a VM process counts |

The code in `detect/` never looks at a clock, a file or a network. Everything is
given to it. So the same code runs in the controller and in a test that
simulates a whole day in a few seconds.

## Tests

```bash
make test                       # rules and policy, no root rights needed
make test-lab                   # in the lab, asks for your password
EPISODES=30 HEALTHY=86400 make test-lab       # as long as the design wants it
```

| Test | What it checks |
|---|---|
| Rules (`tests/ruletest.c`) | Thousands of invented situations: each kind of fault at three strengths, noisy neighbours, VM problems, shared problems, healthy days with changing load, and damaged reports. Whatever happens, the limits of the policy must hold. |
| Policy (`tests/policy.py`) | The real controller with three invented hosts: lost orders, failed moves, a crash of the controller, wrong reports and strangers |
| T4.3 | The measurements are compared with those of the VM process, and may use at most 2% of a processor |
| T4.4 | Severe faults in the lab. At least 90% must be recognised, half of them within 10 seconds, no other host may be blamed, and the VMs must leave by themselves. |
| T4.5 | Nothing may move while all hosts are healthy, not even while a busy VM is moved by hand |
| T4.6 | A problem of all hosts and a VM that is too small must not lead to a move |

### Results

| Machine | CPU | Result | Date |
|---|---|---|---|
| Laptop | 13th Gen Intel Core i7-13620H | Passed, see below | 28 December 2026 |
| Emulated machine (QEMU) | AMD EPYC model | Passed, once for each fault, with looser limits | 28 December 2026 |

| Severe fault | Laptop | Emulated machine |
|---|---|---|
| Disk delay | 6 s | 6 s |
| Disk that stands still | 8 s | 9 s |
| Network delay | 5 s | 5 s |
| Lost packets | 7 s | 6 s |
| Processors | 5 s | 6 s |
| Memory | 11 and 12 s | 6 s |

**On the laptop:**

- Half of the severe faults were recognised within 5.7 seconds. No other host
  was blamed, and the VMs left by themselves. The memory fault takes longer,
  because Linux first gives away what nobody needs.
- A VM with 512 MB that changed 100 MB per second left a host that lacked memory
  within 46 seconds. Moved by hand, it needed 33 seconds.
- For two minutes without a fault, nothing moved.
- A VM used 39.9% of a processor, and 39.9% were measured. The measurements cost
  0.2 to 0.7% of a processor, and no sample was missed.

These are results of several runs on the same day. The first ones found the
mistakes described below. Five faults passed in the last complete run. The
memory fault passed after one more fix, together with all of milestone 7.

**Not done.** The design document asks for each fault 30 times, 24 hours without
a fault, and 50 times each kind of cause. Here, each severe fault was tried only
once per run, and the time without a fault was two minutes. The command for the
long test is above.

**In the emulated machine,** it was only tested that the memory fault is
recognised, because moving a VM out of the swap space takes too long there. VMs
also crash in this machine, and its own Linux did several times. This version
made it worse, so it was examined: the VM process of v0.3.1, without any change,
crashed in 6 of 10 rounds when the new measuring program ran beside it, although
that program did not touch the VM. v0.3.1 alone crashed there too. On the
laptop, no guest crashed.

In invented situations, all severe faults were recognised, half of them within 4
to 6 seconds. Of the mild ones, small packet loss and slightly fewer processors
were almost never recognised. In 32 invented days with healthy hosts and
changing load, one VM moved: it was really a noisy one.

## Problems found on the way

**A VM that could not leave.** A VM that only calculates never gives its
processor back by itself. While it runs, KVM lets nobody else ask it anything.
The code for moving asked for the speed of its clock, and waited forever. So
since v0.3, such a VM could not move. Now this is
asked before the guest starts. Nobody had noticed, because all test programs
printed something now and then.

**Traces of a busy VM.** After a noisy VM had got its limit, its host looked sick
for some seconds: the noise was gone, but the last measurements were still bad.
So all VMs moved. Now a new verdict also needs that it is true right now. The
invented hosts found this within minutes.

**Every disk pauses sometimes.** In one of the first healthy days, two short
pauses within 15 seconds made VMs move. Now short pauses count from the third
one on, and only pauses of more than a second from the second.

**A mark that came back.** After `vmm clear`, the host was marked again at once,
because the controller still remembered the old seconds. Now it looks at the
host with fresh eyes.

**It fooled itself.** On the laptop, a VM that changes a lot of memory moved, and
filled the network cable. So answers from other hosts took 28 ms instead of
0.5, the host looked sick, and two more VMs had to leave for nothing. Now a
problem of the network does not count while a VM is moving and for some seconds
after, unless it was there before. The same holds for the disk of a host that
moves or saves a VM. In simulated time, with one such move per hour, healthy VMs
had moved 6 to 9 times per day. Now it is about one in several days.

**302 of 300 milliseconds.** The same VM could not leave its sick host, because
it changed its memory so fast that the pause would have been 302 ms, and more in
the next try. The real reason was a mistake in milestone 7: slowing this VM down
had no effect. See [there](m7-live-migration.md). Besides, automatic moves now accept up to 2 seconds if it does not get shorter
(`vmm migrate --at-most 2000`). Staying would be worse.

**Memory that nobody misses.** The first test on the laptop took 30% of the
memory of a host with one busy VM and five idle ones. Linux took it from the
idle ones, nobody suffered, and the verdict was "healthy". That was right, and
the test was wrong.

**Swapped memory is hard to see.** KVM brings memory back in the background, and
Linux does not count that for the VM. So the number of page faults was almost
zero. The size of the swapped memory shows it.

**A patient receiver.** The new host gave up after 10 silent seconds. But a sick
host is slow, and it is exactly the one that VMs want to leave. While the VM
still runs, both sides wait for 30 seconds now.

## Limits of this milestone

- **Mild faults are not always found.** 0.5% lost packets or 80% of the
  processors left are too close to normal. The machine learning in milestone 10
  gets the same measurements, and has to do better.
- **From outside, nobody sees how long a program waits for the network.** If the
  network of a host is sick, every VM that uses it counts as slow.
- **A slowdown is not measured, only noticed.** The rules know that requests
  take longer. They do not know what this means for the program in the VM.
  Milestone 10 is about that.
- **A bad network makes moving slow.** With 8% lost packets in each direction,
  25 MB took between 20 and 60 seconds in the emulated machine. A large VM would
  take hours, and gives up after ten minutes. Linux 6.15 and later wait less
  before they repeat a packet, and vmm uses that.
- **A noisy neighbour rarely exists here.** Each VM has one processor, and Linux
  shares them fairly. The test in the lab does not cover this case. Only the
  invented hosts do.
- **While a VM moves, a new problem of the network is not noticed.** It is found
  some seconds after the move.
- **A dead host is only reported.** Its VMs are not started elsewhere, because
  nobody can be sure that they do not run any more.
- Two hosts on one computer, as in the example of milestone 7, have the same
  address. So their network is not measured.
