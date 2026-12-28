# Milestone 7: Live migration

**Goal:** move a running VM to another host while its programs keep working,
and never have two copies of it running, whatever fails.

## Try it

One computer can play two hosts. Each host has its own folder for its VMs.

```bash
sudo ./vmm network up
./vmm controller start
./vmm host start --name A
VMM_HOME=~/hostB ./vmm host start --name B

truncate -s 256M web.img && /usr/sbin/mkfs.ext4 -q web.img
./vmm run --name web --disk web.img
ping 10.77.0.11                       # in another terminal. Let it run

./vmm migrate web --to B
./vmm hosts
VMM_HOME=~/hostB ./vmm list           # web is here now
VMM_HOME=~/hostB ./vmm migrate web --to A
```

Use the address that `vmm run` prints. The ping goes on during both moves.

## What changed since milestone 6

| | Milestone 6 | Milestone 7 |
|---|---|---|
| Moving a VM | Save, copy the file, restore | One command |
| The VM stands still | While everything is written | Only for the last step |
| Hosts | One | Several, with one controller |
| Console history | Stays on the host | Moves with the VM |

| New command | Purpose |
|---|---|
| `vmm controller start` | Start the service that remembers where each VM is |
| `vmm host start --name NAME` | Let this host send and receive VMs |
| `vmm hosts` | Show all hosts, and which VMs they have |
| `vmm migrate NAME --to HOST` | Move a running VM |
| `vmm migrate NAME --cancel` | Stop a migration that is going on |

`migrate` has three options. `--pause MS` is the longest pause that is fine
(default 200). `--at-most MS` accepts a longer one, but only if the VM is so busy
that it does not get shorter. `--speed MB` limits the speed, so that a migration does not fill
the network.

After each start of the computer, start the controller and the hosts again.
Once a host has a cluster, `vmm run`, `vmm start` and `vmm delete` ask the
controller too, so they need it. VMs that already run do not. To try this
without changing your own VMs, set `VMM_HOME` to another folder for host A as
well.

**The hosts need the same disks.** Only memory is sent, not the disk image. On
one computer, that is always so. Several computers need a shared file system
that supports locks and direct access. This was not tested yet.

## How it works

A VM with 1 GB of memory cannot stand still until 1 GB is sent. So the memory
is sent while the VM runs:

1. **Round 0:** send all memory. Meanwhile, the VM changes some of it.
2. **Next rounds:** send what changed during the round before. Each one is
   shorter, so less can change.
3. **Pause:** when the rest takes less than 200 ms, stop the VM. Send the
   last pages, the CPU and the devices.
4. **Go:** the new host continues the VM, and tells the network where its
   address is now.

If the VM changes memory faster than it can be sent, this never ends. Then the
VM is slowed down, first by 20%, and at most by 90% of the processor time that
it used until then. If that does not help
within 30 rounds, the migration is given up, and the VM stays where it is.

### Finding changed memory

KVM remembers which pages the **guest** changes. It does not see what our own
programs write into the memory of the guest: data from the disk, packets, and
answers in the queues. They have to be noted separately. If one of them were
forgotten, the new host would have an old page, and nobody would notice until
much later.

### Never two copies

The hard part is the moment when the VM changes its owner. Imagine that the
connection breaks just after everything was sent:

- If the old host continues the VM, the new one may be running it too. Both
  would write to the same disk and destroy it.
- If neither continues it, the VM is lost.

Neither host can find out alone what the other one did. So a third program
decides: the **controller**. For each migration, it says either "moved" or
"cancelled", exactly once, and it writes that to its disk before it answers.

| Rule | |
|---|---|
| New host | Runs the VM only after the answer "moved" |
| Old host | Continues a VM that was sent completely only after "cancelled" |
| No answer | Ask again, and never guess |

Asking twice gives the same answer. Starting a stopped VM follows the same
rule: `vmm start` works only on the host that the VM belongs to.

| What fails | Before the decision | After it |
|---|---|---|
| New host | The VM continues on the old one | Lost, as when any host dies. It can be started again. |
| Old host | Lost, as when any host dies | No effect |
| Connection | Continues on the old host, or on the new one if it has everything | Continues on the new host |
| Controller | The VM waits, paused, until it is back | No effect |

The last line is the weak point: if the controller stops in the few
milliseconds of the change, the VM stands still until it is started again. So
the old host asks if the controller is there just before the pause.

### Disk and network

The right to use a disk is a lock on its file, and a network card is a cable
that only one program can hold. The old host lets go of both before the last
message, and the new one takes them. If the migration fails, the old host takes
them back. First it checks that nobody else has changed the disk.

## Safety

- Each cluster has a secret key, in the folder of the controller. Without it,
  nobody can ask the controller or send a VM.
- By default, everything listens on this computer only.
- **Nothing is encrypted yet.** The memory of a VM and the key can be read on
  the way. Use several computers only in a network that you trust. Encryption
  comes with milestone 11.

## Code

| File | Content |
|---|---|
| `core/migrate.c` | Both sides of a migration |
| `core/stream.c` | Messages with a number and a checksum |
| `core/fault.c` | Breaks something on purpose. Not in the normal program |
| `cli/controller.c` | The controller and its journal |
| `cli/host.c` | The service of each host, `vmm hosts` and `vmm migrate` |
| `cli/daemon.c` | Running a service in the background |
| `common/cluster.c` | Asking the controller |

## Tests

| Test | What it checks |
|---|---|
| T3.3 | A counter, changing memory, a busy disk and Linux, 50 moves each |
| T3.4 | A client sends a packet each millisecond while a VM with 512 MB moves, at the speed of a 1 Gbit/s network. How long is there no answer? |
| T3.5 | At each of 12 points of a migration, the old host, the new host, the controller or the connection fails. Everything that any copy prints is recorded: two copies would print the same number twice |
| T3.5 | 8 unsuitable hosts: offline, too little memory, another CPU, another disk, ... |
| T3.6 | A VM that changes memory as fast as it can |
| Network | A TCP connection survives moves, and all data is correct |

Run them with `make test`, or only these with `bash tests/m7.sh`. By default,
each failure is tried twice at each point, 96 in total. The design document
asks for 25 times. To run the longer version:

```bash
FAULTS=25 MOVES=200 bash tests/m7.sh
```

### Results

| Machine | CPU | Result | Date |
|---|---|---|---|
| Laptop | 13th Gen Intel Core i7-13620H | All tests passed | 27 December 2026 |
| Emulated machine (QEMU) | AMD EPYC model | Passed, with 4 to 8 moves instead of 50, except for the two notes below | 27 December 2026 |

**On the laptop:**

- 200 moves of four kinds of VMs: the counter had no gap, 10,800 MB of memory
  had no wrong page, every disk block was correct, and Linux stayed healthy.
- **The pause:** a VM with 512 MB that changed 50 MB per second moved 30 times
  at the speed of a 1 Gbit/s network. A client was without an answer for 115 ms
  in half of the moves, and for at most 180 ms in 95% of them. The target is
  300 ms. What `vmm migrate` reports was at most 8 ms away from that.
- 96 failures at 12 points: never two running copies. 18 VMs were lost with
  their host, as expected.
- A VM that changed 3,985 MB per second was slowed down, but still could not
  move within 200 ms. It stayed, and was as fast as before afterwards. With a
  longer pause, it moved. Since v0.4 it moves without that.
- An idle VM was paused for 10 ms and 6 ms. A ping every 200 ms lost none of
  60 packets during both moves.

All tests of milestones 1 to 6 passed again too. 95 of 100 boots of Linux
finished within 140 ms. It was 190 ms with milestone 6, and 110 ms with
milestone 5. The cause of these differences was not examined.

**Not done.** The design document asks for more before v0.3: each failure 25
times instead of twice, the pause and changing memory over 200 moves instead of
30 and 50, 1,000 moves in a row, and moving a VM with Redis and PostgreSQL 100
times while clients use them. v0.3 was released without these tests.

**In the emulated machine:**

- 288 failures at 12 points, 6 times each: never two running copies. 54 VMs
  were lost together with their host, as expected. All others went on.
- On the build with memory checks, all moves passed without a memory error.
- The pause cannot be judged there. Up to three busy programs share two slow
  CPUs, and a client waited between 170 and 800 ms.

With several busy programs, guests also crash in this machine. That is not
caused by this milestone: in the same test with four connections at once, v0.2
failed in 7 of 43 runs, and this version in 3 of 43. Once, a guest crashed right
after it had moved, with addresses of the host's kernel in its registers. On
the laptop, no guest crashed.

## Problems found on the way

**A lock that was held for a moment longer.** The connection broke right after
everything was sent, and the controller said "cancelled". But the new host
still had the disk for some milliseconds, until it had asked too. The old host
found the disk in use and stopped the VM, which was then lost. It now waits.
The test with 12 points found this.

**No answer while arriving.** While the memory of a VM arrived, its process
took no commands. `vmm list` on that host waited for five seconds.

**A cable that nobody noticed.** On one computer, both copies of a VM used the
same TAP, one after the other. Linux can take up to a second to notice that a
cable is plugged in again. Now each VM has two, and the new copy is connected
before the pause begins.

**A number below zero.** The controller used the number of a migration to find
it in a table before it checked the number. The build with memory checks found
this.

**A VM that slept forever.** Found after v0.3 was released, and fixed in v0.3.1.
On the laptop, one of 89 VMs in the failure test moved correctly and then did
nothing any more. A timer interrupts the guest with a short pulse: a line goes
up, and down again a microsecond later. The VM had been saved exactly between
the two. On the new host, the line was up already, so the next pulse was not
noticed, and KVM's timer waited forever for an answer. This could also happen
after `vmm restore`. All these lines start low now. A new test puts the VM into
exactly this moment. Without the change, 2 of 3 VMs stopped. With it, none did.
Then 700 quick moves in the emulated machine and 240 failures on the laptop went
well.

**Slower than what?** Found with v0.3.1. A VM could be slowed down to 20% of a
processor. But a VM can change 100 MB per second with only 3% of a processor.
So nothing changed for it, and it could never move. A sick host in
[milestone 9](m9-rules.md) showed that. Now it is slowed down compared with what
it used before.

**Hypercalls.** The results that the hypervisor writes for the test OS were
almost forgotten in the list of changed pages.

## Limits

- After an update from an older version, run `sudo vmm network down` and `up`
  once. Otherwise each VM has only one TAP, and the pause is longer.
- Not tested with several real computers, or with a shared file system.
- The hosts need the same kernel files and disk images at the same paths.
- All VMs of a cluster together have 32 addresses.
- If the disk of the controller is lost, nobody knows any more which host owns
  a VM. Keep a copy of its folder, `~/.local/share/vmm-controller`.
- Nothing starts the controller again by itself after a crash.

## Next

Milestone 8 builds a fault lab: simulated hosts that can be made sick on
purpose. See [all milestones](milestones.md).
