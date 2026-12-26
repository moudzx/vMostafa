# Milestone 5: Network and command line

**Goal:** run several VMs in the background, connect them to a network, and
control them all with one command.

## Try it

```bash
sudo ./vmm network up            # once after each start of the computer
./vmm run --name web             # prints the address of the VM
./vmm list
ping -c 3 10.77.0.11
./vmm console web                # leave it with Ctrl-A, then D
./vmm stop web
./vmm delete web
```

## What changed since milestone 4

| | Milestone 4 | Milestone 5 |
|---|---|---|
| Network | None | A virtio network card |
| Where a VM runs | In your terminal | In the background |
| Several VMs | One terminal for each | `vmm list`, `vmm stop NAME`, ... |
| Pause and resume | No | Yes |
| CPU limit | No | 1% to 100% of a core |
| Turning Linux off | From inside | Also from outside, with saved disks |

## How the network works

A **TAP** is a network card of the host whose cable ends in a program. For us,
that program is the hypervisor. A **bridge** connects several of them, like a
switch with cables.

```text
VM "web"  <-> vmm-tap1 --+
VM "db"   <-> vmm-tap2 --+-- bridge vmm0 --- your computer --- internet
                         |   10.77.0.1
```

VM number 1 has the address 10.77.0.11, number 2 has 10.77.0.12, and so on, up
to 32 VMs. A VM keeps its address as long as it exists. The hypervisor puts
the address on the kernel's command line, so no DHCP server is needed.

Only root may create network interfaces. `sudo vmm network up` does that once
and gives them to your user. The VMs then run **without root rights**.

| From | To | Allowed |
|---|---|---|
| VM | Other VMs, your computer, the internet | Yes |
| Your computer | VM | Yes |
| Other computers | VM | No, only answers to what the VM asked |

A VM can only send packets from its own hardware address, so it cannot
pretend to be another one.

### Why packets are up to 64 KB

A normal network packet holds 1,500 bytes. Handling each one costs time, no
matter how small it is. So the guest passes on up to 64 KB at once, and the
work of splitting them is left to real hardware, if they ever reach it.
Between VMs, nobody has to split them at all.

## How a VM is controlled

There is no central service. Each VM is one `vmm-run` process with its own
folder in `~/.local/share/vmm`:

| File | Content |
|---|---|
| `config.json` | What you asked for, so the VM can be started again |
| `lock` | Locked while the VM runs |
| `control` | A socket. It accepts commands such as `{"command": "pause"}` |
| `console.log` | What the guest printed, at most the last 4 to 8 MB |
| `messages.log` | What the hypervisor printed |
| `result.json` | How the VM ended |

The kernel releases a lock when a process ends, even after a crash. That is
how `vmm list` always knows which VMs are really running.

### Stopping a VM

Our VM has no power button. But Linux accepts commands to the kernel itself
over a serial console, after a special signal called a **break**.
`vmm stop` uses four of them:

1. Tell all programs to end.
2. Write everything to the disks.
3. Make the disks read-only.
4. Restart the computer, which ends the VM.

This works even if every program in the guest hangs. If the kernel itself does
not react, the VM is turned off by force after some seconds, and `vmm` says
so.

### Limiting CPU time

Time is divided into periods of 50 ms. With a limit of 20%, the virtual CPU
runs for 10 ms and then waits for the next period. If it runs a little too
long, the next period gets less. The limit is for the virtual CPU. The threads
for disk and network are not limited.

## Code

| File | Content |
|---|---|
| `core/net.c` | The network card |
| `core/control.c` | The control socket, the console, and stopping the guest |
| `core/vcpu.c` | Now also pause, resume and the CPU limit |
| `cli/` | The `vmm` command |
| `common/json.c` | The small part of JSON that we need |
| `testos/net.c` | A network driver with ARP and ping, written from the standard |
| `testos/abuse.c` | The hostile drivers for disk and network |
| `tests/netcheck.c` | Sends data between computers and compares all of it |

## Tests

Run them with `make test`. The network tests use a separate network inside
your computer, so they never touch the real one. Some systems allow that only
for root. Then the tests ask for your password.

| Test | What it checks |
|---|---|
| T2.7 | Every command, 23 wrong uses, and the exit code each time |
| T2.5 | Limits of 20% and 60% are kept, within a tenth |
| T2.3 | TCP and UDP between VMs, host and a pretend internet, all compared |
| T2.6 | A hostile network driver breaks the rules 4,000 times |
| Stopping | A file that was not saved is still there after `vmm stop` |
| Safety | The outside cannot connect to a VM, and `network down` cleans up |

The design document asks for one hour in two of them. Run these once before a
release:

```bash
NET_SECONDS=3600 bash tests/m5.sh    # T2.3
make fuzz MINUTES=60                 # T2.6, disk and network
```

### Results

| Machine | CPU | Result | Date |
|---|---|---|---|
| Laptop | 13th Gen Intel Core i7-13620H | All tests passed | 26 December 2026 |
| Emulated machine (QEMU) | AMD EPYC model | Passed, with fewer repeats and little data between two VMs | 26 December 2026 |

On the build with memory checks, one VM exchanged 3.1 GB of TCP and 78,000 UDP
packets with the host. Everything was correct, and nothing was dropped.

**On the laptop:**

- Two VMs exchanged 1,000 MB of TCP and 1,000 UDP packets. A VM and the host
  exchanged another 1,000 MB and 5,000 packets, and then four transfers at
  once. Everything was correct.
- VM and host reached 3,252 MB per second, counting both directions. This is
  one short run, and it is not compared with QEMU yet.
- VMs with limits of 20% and 60% used 19.9% and 60.0% of a CPU.
- 95 of 100 boots of Linux finished within 110 ms, as in milestone 4.

The two one-hour runs have not been done yet. They are planned for the release
of v0.2.

**What the emulated machine cannot test.** With two busy VMs, it breaks down:
guests crash, and once even the kernel of the emulated host crashed. This also
happens when no VM has a network card. The same traffic between two VMs works
on the laptop, so the emulator is the likely cause.

## Problems found on the way

**A question to the wrong place.** `vmm network down` must refuse while a VM
uses the network. It read that from files in `/sys`, which can belong to
another network than the one the program runs in. It now asks the kernel
directly.

**Mixed-up packets of one group.** A large packet needs several buffers of the
guest. All of them must become visible at the same time, or the guest could
see half a packet. The shared virtio code could only show one at a time, so it
got a new function for that.

## Limits

- One network card for each VM, IPv4 only
- The network has to be started again after each restart of the computer
- Settings of a VM cannot be changed. Delete it and create it again.
- No limit for disk and network speed

## Next

Before v0.2 is released, the long tests above and a comparison with QEMU are
due, and a real Debian system has to run in a VM. Then milestone 6 adds
snapshots. See [all milestones](milestones.md).
