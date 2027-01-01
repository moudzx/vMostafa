# Changes

## v1.2: real apps in the lab (1 January 2027)

- The window has a checkbox that turns the network for VMs on or off. The desktop asks for
  the password.
- Real apps in the lab: Nginx, PostgreSQL, Redis, Nginx with PostgreSQL, or a different one
  for each VM. In **Set up a lab**, or with `vmostafa lab setup --work`.
- In **New VM**, Linux can start from a disk of the lab, or from a copy of any image file.
  The copy can be stopped, and the image itself never changes.
- The window refuses to start Linux from a disk when there is none, and a path that is too
  long. Before, it created a VM without the disk.

- The [paper](doc/paper.pdf) and the README describe this version. Both have a new drawing of
  how a VM runs.
- A [presentation](doc/presentation.pdf) of the project, and [charts](ml/vis/README.md) of the
  machine learning results.

## v1.1: a new style (30 December 2026)

**New**

- The window is black, white and purple now, with the font of a printed paper and the
  logo at the top. It does not follow the dark mode of the desktop any more.
- The supplied Linux greets with the name of its VM, and says how to leave the console.
- A short [README](README.md), a [tutorial](doc/tutorial.md) of its own, and new
  pictures.

**Changed**

- In the lab, the VMs that compute take short breaks now, and have no CPU limit. Before,
  they always wanted more than their limit, so healthy hosts were shown with a
  "VM problem".

## v1.0.1: logo and paper (29 December 2026)

- A logo, and the [paper](doc/paper.pdf) about the project
- The tutorial says now that all VMs leave a sick host, not only the one that suffers.

## v1.0: a window, and the final tests (29 December 2026)

Three hours of long tests found no failure. What was reached and what was not is in
the [final report](doc/final-report.md).

**New**

- The project is called **vMostafa** now, and its commands are `vmostafa`,
  `vmostafa-run` and `vmostafa-gui`. Until v0.5, they were `vmm`, `vmm-run` and
  `vmm-gui`. The folders keep their names, such as `~/.local/share/vmm`, so all
  VMs, snapshots and clusters still work.
- `vmostafa-gui`: a program with its own window. It creates, starts, stops, pauses,
  moves and deletes VMs, and shows their consoles and snapshots. In the lab, it
  makes hosts sick and heals them. It is optional and needs
  `libwebkit2gtk-4.1-dev`. `make menu` puts an icon into the menu. See
  [milestone 11b](doc/milestones.md#milestone-11b-a-window-for-vmostafa).
- **Set up a lab** in the window: hosts, processors, memory, VMs that have work to
  do, where the controller runs, and which host gets sick, of what and when.
  Values that this computer cannot do are refused with a reason. **Stop the lab**
  removes it. The desktop asks for the password. At the terminal: `vmostafa lab setup`
  and `vmostafa lab down --demo`.
- `vmostafa lab up --controller HOST` runs the controller on a host of the lab, and
  `vmostafa fault inject ... --after SECONDS` makes a host sick later.
- `vmostafa dashboard` shows the same page. It also works without a cluster now, with
  the VMs of this computer. `--port 0` takes any free port.
- `vmostafa migrate --progress` shows how far a move is, also without a terminal.
- New documentation: an overview with a [tutorial](doc/tutorial.md), all
  [commands](doc/commands.md), a guide for [several computers](doc/several-computers.md),
  and one file with [all milestones](doc/milestones.md).
- `tests/overnight.sh` plans all long tests for a number of hours, and
  `tests/upgrade.sh` continues snapshots of older versions.

**Changed**

- Whoever has the token of the dashboard can now stop and delete VMs. Before, it
  could only change the mode and clear a mark.
- In the lab, the dashboard does not run inside `lab1` any more. So a sick
  `lab1` does not make it slow.

## v0.5: a model, a dashboard, encryption (28 December 2026)

**New**

- `vmostafa why` estimates how many times slower each VM is than it should be. A
  model has learned this from 6.4 million real requests to Redis, Nginx and
  PostgreSQL. It only informs: for finding sick hosts, it was not better than
  the rules. See [milestone 10](doc/milestones.md#milestone-10-how-slow-is-a-vm).
- `vmostafa dashboard` shows all hosts, the reasons for each verdict and all events
  in a web browser.
- All connections between hosts are encrypted with TLS 1.3. Both sides must know
  the key of the cluster.
- The process of a VM has a list of system calls. It cannot start programs, get
  more rights, or touch other processes.
- The measurements contain how often a VM saves everything to its disk, and how
  long that takes. With `"record": 1` in `limits.json`, the controller keeps all
  of them in a file.

**Changed**

- `vmostafa` needs OpenSSL now: `sudo apt install libssl-dev`
- Hosts and controllers of older versions cannot talk to this one. Update all of
  them together. Snapshots of older versions still work.

## v0.4: sick hosts (28 December 2026)

`vmostafa` now notices when a host is sick but not dead, says why, and can move its
VMs away by itself.

**New**

- Sick hosts are recognised within seconds: slow or stalling disks, a slow or
  lossy network, too few processors, too little memory. `vmostafa mode` decides
  what happens then: nothing, advice (the default), or automatic moves.
- `vmostafa watch` follows all events, and `vmostafa why` explains a verdict.
- `vmostafa limit` changes the CPU limit of a running VM.
- `vmostafa migrate --at-most` accepts a longer pause, but only if the VM is too busy
  for a short one.
- `vmostafa lab` creates three simulated hosts on one computer, and `vmostafa fault`
  makes them sick in six different ways. `vmostafa --host lab1 ...` runs any command
  on one of them.

**Fixed**

- A VM that only calculates could not be moved. It hung at round 0.
- A VM that changes its memory faster than the network, but hardly uses its
  processor, could not be moved. Slowing it down had no effect.
- While a VM is moving, a slow host has 30 seconds instead of 10 to answer.

## v0.3.1: a VM could freeze (27 December 2026)

**Fixed**

- In rare cases, a VM did nothing any more after it had moved or was restored,
  because it had been saved in the middle of an interrupt. Everybody who uses
  v0.3 should update.

## v0.3: snapshots and live migration (27 December 2026)

A running VM can now be saved to a file, or moved to another host while its
programs and connections go on.

**New**

- `vmostafa snapshot` saves a running VM to a file, and `vmostafa restore` continues it.
  Damaged files, and disks that were changed in the meantime, are refused.
- `vmostafa migrate` moves a running VM to another host. A controller makes sure
  that it never runs twice, whatever fails on the way. New commands:
  `controller`, `host` and `hosts`.

**Fixed**

- `vmostafa network down` could refuse for up to a second after the last VM had
  ended.

**Measured** on a laptop with an Intel Core i7-13620H, between two hosts on that
laptop: a VM with 512 MB that changes 50 MB per second, moved at the speed of a
1 Gbit/s network, gave no answer for 115 ms in half of 30 moves, and for at most
180 ms in 95% of them.

**Known limits**

- Moving was tested only between hosts on one computer. Several computers need
  a shared file system for the disks.
- Snapshots and migrations are not encrypted. Use only a network you trust.
- Some long tests of the design document were not done, such as 1,000 moves in
  a row, and moving databases under load. See
  [milestone 7](doc/milestones.md#milestone-7-live-migration).
- After the update, run `sudo vmostafa network down` and `sudo vmostafa network up` once.

## v0.2: disk, network and commands (27 December 2026)

VMs are now useful for real work. A complete Debian with Redis, Nginx and
PostgreSQL runs in one.

**New**

- Virtual disks (virtio-blk) with direct access and `io_uring`. Saved data
  survives when the VM is killed.
- A virtual network card (virtio-net). VMs reach each other, the host and the
  internet. Other computers cannot connect to them.
- The `vmostafa` command: VMs run in the background and can be listed, paused,
  resumed, stopped, started again and deleted.
- `vmostafa stop` saves the disks and turns Linux off, even if its programs hang.
- A limit for the CPU time of a VM.
- `make debian` builds a disk image with Debian 12 or Ubuntu 24.04.
- The test OS has its own drivers for disk and network, and programs that
  attack both devices.

**Measured** on a laptop with an Intel Core i7-13620H, against QEMU 8.2.2
without vhost:

- Disk: 84% to 100% of QEMU's speed
- Network: 97% from the VM to the host, 119% in the other direction
- Extra memory per VM: 4.2 MB, compared with 41 to 43 MB

With vhost, QEMU has a faster network than we do. The details, and what was
not tested, are in [the release tests](doc/milestones.md#release-tests-for-v02).

**Known limits**

- One virtual CPU per VM, and at most 3 GB of memory
- Raw disk images only, IPv4 only, one network card
- After each start of the computer, run `sudo vmostafa network up` again
- Tested on Intel. AMD was tested only on an emulated processor.

## v0.1: boot Linux (26 December 2026)

- Boots an unmodified Linux kernel in about 100 ms, with a text console
- A small 64-bit test OS, written from scratch
