# Milestone 6: Snapshots

**Goal:** save a running VM to a file, and continue it later exactly where it
was. The programs inside do not notice.

Milestone 7 moves a running VM to another host. It sends the same data as a
snapshot, over the network instead of into a file.

## Try it

```bash
sudo ./vmm network up
truncate -s 256M web.img && /usr/sbin/mkfs.ext4 -q web.img
./vmm run --name web --disk web.img
./vmm console web                       # type: top    then Ctrl-A, D
./vmm snapshot web web.snap --stop      # save it and turn it off
./vmm list
./vmm restore web.snap
./vmm console web                       # top is still running
```

To save a VM and let it go on:

```bash
./vmm snapshot web later.snap                   # copies the disk too
./vmm restore later.snap --name copy --no-net   # a second VM from that moment
```

## The two kinds of snapshots

A guest remembers a lot about its disk. If it continues with a disk that was
changed in the meantime, it destroys its own file system. So the memory and
the disks always have to be from the same moment.

| | `vmm snapshot web FILE` | `vmm snapshot web FILE --stop` |
|---|---|---|
| Afterwards, the VM | goes on | is off |
| The disks | are copied to `FILE.disk1`, `FILE.disk2`, ... | stay where they are |
| Restore | with new disks, made from the copies | with the original disks |
| How often | as often as you want | until a disk changes |
| Good for | a backup, or a second VM | moving the computer, or restarting it |

Read-only disks are never copied. The VM is paused until everything is
written. With large disks, that can take many seconds.

`vmm restore` refuses when something does not fit:

- A disk was changed after the snapshot.
- The file is damaged, incomplete, or from a newer version.
- The CPU lacks features that the guest was using.
- Another VM has the address of this one. A guest keeps its address in its
  memory, so two copies cannot be in the network at the same time. Use
  `--no-net` for the second one: its network card has no cable then.

Files that exist are never replaced. A snapshot gets its final name only when
it is complete, so a crash never leaves half of one behind.

**A snapshot contains the whole memory of the guest, including passwords.**
Only your user can read the file. It is not encrypted.

## What has to be saved

| Part | Content |
|---|---|
| Memory | Every page that is not zero |
| CPU | Registers, vector registers, special registers, waiting interrupts |
| Interrupt chips and timer | What is waiting, and when the timer fires next |
| Clocks | The cycle counter and the clock of KVM |
| Serial port | Its settings, and typed characters that nobody has read yet |
| Disk and network card | Their settings, and the position in each queue |
| Features of the CPU | So the guest sees the same CPU afterwards |

### The right moment

1. The virtual CPU is paused. KVM first finishes an instruction that is
   talking to a device.
2. The devices finish the requests that they have started, and take no new
   ones. From now on, nothing changes the memory of the guest.
3. The disks are saved, and copied if needed.
4. The state is written.

Requests that the guest has made but the device has not taken are simply part
of the guest's memory. After a restore, the device looks at its queues and
finds them there.

### Time

A computer has several clocks, and they have to agree after a restore. If the
cycle counter jumps but the timer does not, the guest waits too long or not at
all.

Setting the cycle counter directly is not exact. KVM may assume that somebody
wants to synchronize several CPUs, and ignore the new value. So we change the
difference between the counters of the host and the guest instead.

For the guest, no time passes while it is saved. The time of day is therefore
wrong after a restore, until a program such as `chrony` or `ntpd` corrects it.

## The file

```text
header | section | section | ... | end
```

Each section has a type, a length, and two checksums: one over these fields
and one over the content. The end contains the number of sections and a
checksum over all of them. So a missing or repeated section is noticed too.
The checksum is CRC32C, which the CPU can calculate itself.

The hypervisor reads and checks the complete file before the guest runs.

Checksums find accidents, not attackers, because an attacker can calculate
them too. So every value is checked again before it is used. The positions in
the queues, for example, go through the same checks as those from a guest.

## Code

| File | Content |
|---|---|
| `common/saved.c` | The file format: sections and checksums |
| `core/state.c` | Saves and restores memory, CPU, clocks and interrupt chips |
| `core/virtio.c`, `core/serial.c`, `core/net.c` | Now also save their own state |
| `core/vm.c` | Now also checks if this CPU can run the saved guest |
| `core/control.c` | Now also the command `snapshot` |
| `cli/commands.c` | `vmm snapshot` and `vmm restore` |
| `tests/damage.c` | Damages saved files, and builds hostile ones |
| `tests/hostile.sh` | Gives hostile files to a build with memory checks |

## Tests

| Test | What it checks |
|---|---|
| T3.1 | 200 times: save a VM, end it, restore it. 50 times each with a counter, a memory check, a disk under heavy load, and Linux with a file system |
| T3.2 | 500 damaged files. All must be refused before the guest runs |
| Hostile files | 500 files with wrong content but correct checksums, on a build that notices every memory error |
| Copies | A VM and its copy go on separately, and both disks are correct |
| Safety | Changed disks and 15 wrong requests are refused |
| Network | A TCP connection survives restores, and no address is used twice |

Run them with `make test`, or only these with `bash tests/m6.sh`. `make fuzz`
now also attacks `restore`.

### Results

| Machine | CPU | Result | Date |
|---|---|---|---|
| Laptop | 13th Gen Intel Core i7-13620H | All tests passed | 27 December 2026 |
| Emulated machine (QEMU) | AMD EPYC model | Passed, with 80 instead of 200 restores and 150 instead of 500 files of each kind | 27 December 2026 |

All tests of milestones 1 to 5 also passed again on both machines, in the
emulated one with fewer repeats.

**On the laptop:**

- 200 restores: the counter went from 1 to 293 without a gap, 2,800 MB of
  memory had no wrong page, every disk block was correct, and Linux stayed
  healthy.
- All 500 damaged files were refused before the guest ran. Of the 500 hostile
  ones, 190 were refused. The others ran without a memory error.
- One TCP connection survived three restores. Then all its data had arrived.
- `make fuzz` for 5 minutes, with three VMs at once: 494,500 attacks on the
  disk, 396,000 on the network card and 454 hostile files, no memory error.

Linux started more slowly than before: 95 of 100 boots finished within 190 ms,
compared with 110 ms in milestone 5. The target is one second. Another VM was
probably running at the time, but the cause was not examined.

**What the emulated machine cannot test.** `make fuzz` now runs three VMs at
once, and there the guests of the disk and network attacks crashed. One at a
time, the same attacks all passed. The unchanged v0.2 fails there in the same
way with three VMs, and even the kernel of the emulated host crashed. On the
laptop, all three passed at once.

## Problems found on the way

**One second late.** `vmm network down` refuses while a VM uses the network.
It could also refuse right after the last VM had ended, because Linux updates
that information up to a second later. It now waits for a moment first. This
problem was already in v0.2.

## Limits

- The VM is paused while it is saved. Milestone 7 avoids that for the memory.
- Restoring needs a CPU of the same manufacturer with at least the same
  features.
- The time of day in the guest has to be corrected after a restore.
- A snapshot is not encrypted.
- Snapshots do not build on each other. Each one is complete.

## Next

Milestone 7 moves a running VM to another host, with a pause of less than a
second. See [all milestones](milestones.md).
