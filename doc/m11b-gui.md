# Milestone 11b: A window for vmm

**Goal:** do everything important without the terminal: create VMs, use them,
move them, and see a sick host.

```bash
sudo apt install libwebkit2gtk-4.1-dev     # once
make
./vmm-gui
make menu                                  # once: an icon in the menu
```

![The window, with a slow network on lab1](images/gui.png)

(The lab with three simulated hosts. The network of `lab1` is slow, but its VMs
do not use it, so `vmm` is unsure.)

## What it can do

| Where | What |
|---|---|
| New VM | Name, memory, CPU limit, network, and a disk: none, a new one, or an image that exists |
| Name of a VM | All about it. Pause, continue, stop, turn off by force, delete, change the CPU limit, save a snapshot, move it |
| Console | The text console, with colours and programs such as `vi`. Ctrl-A, then D leaves it, as at the terminal. |
| Snapshots | Continue one as a new VM, or delete it |
| Set up a lab, Stop the lab | A complete lab without the terminal, see below |
| A host of the lab | Make it sick, and heal it |
| Above the hosts | What is going on. A move shows how far it is, and can be stopped. |

What it shows depends on what is there:

| Situation | It shows | It manages |
|---|---|---|
| No cluster | The VMs of this computer | The same |
| The lab is running | Its hosts, and the VMs of this computer | All of them |
| This computer is a host of a cluster | All hosts | Only the VMs that are here |

It notices by itself when a lab starts or stops. The commands stay, and
`vmm dashboard` shows the same page in a browser.

## A lab with your own options

![The form for a new lab](images/lab-setup.png)

**Set up a lab** asks for everything that matters:

| Option | Possible |
|---|---|
| Hosts | 1 to 8 |
| Processors and memory of each host | As much as this computer has |
| Where the controller runs | Outside all hosts, where no fault reaches it, or on one of them |
| What the VMs do | Disk and network, processor, memory, a mixture, or nothing |
| For each host | How many VMs it has, whether it gets sick, of what, and how much |
| When it gets sick, and for how long | 0 to 3600 seconds, and 5 seconds to a day, or until you heal it |
| When a host is sick | Do nothing, give advice, or move its VMs |

**Start the lab** opens the password window of the desktop, because only root can
create hosts. `vmm` never sees the password. Then it starts the VMs and waits
until they are measured. The sickness comes later, so you can see how the
controller finds it.

**Stop the lab** deletes the VMs that the form has made. Your own VMs are kept.

Values that make no sense are explained while you type, and the lab cannot be
started. Examples:

| Value | Answer |
|---|---|
| 20 hosts | A lab has 1 to 8 hosts, but not '20' |
| 8 hosts with 4 GB on a computer with 16 GB | 8 hosts with 4 GB each are more than the memory of this computer |
| 16 VMs on a host with 2 GB | They need 2 GB, and 128 MB must stay free |
| More VMs than fit into the memory that is free right now | How much is free, and how much must stay free |

Other plans are possible, but not useful. They get a warning: one or two hosts,
half of the hosts sick, a fault that no VM can feel, no space for a VM that wants
to leave, or the controller on a host that will be sick.

At the terminal, the same is one command:

```bash
vmm lab setup --hosts 4 --vms 2,2,1,0 --controller lab4 \
              --sick lab1:disk-delay:severe --after 30 --for 120 --mode auto
vmm lab setup --hosts 8 --mem 4G --check      # only say what is wrong with it
vmm lab down --demo
```

All limits are in one place, `lab/setup.c`. The page only asks. So the page and
the terminal can never disagree.

**A controller on a host** suffers with it: its reports and orders become slow. If
that host is really gone, nobody moves VMs until it is back. VMs themselves go on.

## How it works

`vmm-gui` is a small program. It starts `vmm dashboard` on a free port, reads
the address with the token from it, and shows the page with WebKitGTK. When the
window closes, the dashboard ends. VMs, and moves that have begun, go on.

**The dashboard runs the normal commands**, such as `vmm stop web`, or
`vmm --host lab1 stop web`, each in a process of its own (`cli/jobs.c`). So:

- The rules of the commands count here too. For example, the controller still
  decides who may start a VM.
- The controller has not changed. It still cannot start, stop or delete a VM.
- The dashboard never waits. A host with a very slow network does not make the
  page slow. Before, the dashboard ran inside `lab1` and was as sick as `lab1`.

In the lab, it asks the controller from the place where the controller runs,
because no fault reaches that place.

## Security

The page can do more than before: whoever has the token can stop and delete the
VMs of this user. All the walls of [milestone 11](m11-dashboard-and-security.md)
stay: the token, the check of the name, the strict rules for the page, and no
HTML from text. New:

| Danger | What stops it |
|---|---|
| The page sends a wrong order | There is a fixed list of orders. Names have letters, digits, `-` and `_` only, and never begin with `-`. |
| It wants to run something else | No shell is involved. Texts from the page are single words of a command. |
| It wants to read or change files | Snapshots have names, not paths, and a folder of their own. A disk needs a full path to a normal file that ends in `.img`. |
| A VM writes something evil to its console | It becomes text in boxes. Its colours come from a fixed list. |
| It wants to become root | Only `vmm lab up` needs root rights, and the page cannot choose anything but the numbers in it. Each time, the desktop asks for the password. |
| Somebody clicks too fast | Stopping the lab, deleting and turning off by force ask first, and "Cancel" is selected |
| The window is led to another page | It opens only its own address |

## Where files are

In the folder of the VMs, `~/.local/share/vmm`:

| Folder | What |
|---|---|
| `.disks` | New disks that were made in the window |
| `.snapshots` | Snapshots that were made in the window, and the disks of VMs that were continued from them |

## Tests

```bash
make && bash tests/m11b.sh
```

They need no root rights. If a lab is running and empty, they use it too.

| Part | What it checks |
|---|---|
| `tests/gui.py` | 51 hostile orders. The life of a real VM, from creating it to deleting its disk. A cluster of two hosts on this computer. |
| `tests/gui.py --lab` | The same with hosts of the lab, and moves, progress, making a host sick and healing it |
| Both, with Playwright and Chrome | A real browser does it with the keyboard, and all dialogs have to fit on a phone |
| `bash tests/labsetup.sh` | The form: 72 impossible plans, 10 warnings, and a real browser. Then real labs, with a program in the place of the password window. It asks for your password once. |
| `vmm-gui --check` | The window loads the page, and leaves nothing behind |

### Results

On the laptop (13th Gen Intel Core i7-13620H), 28 December 2026:

- All of these tests passed, in the lab and without it, also with a real browser
  (Chrome without a window, version 161), and `tests/dashboard.py` too.
- `tests/gui.py` without a browser, and `tests/dashboard.py`, also passed with
  the checks for memory errors, but without the lab.
- Milestones 5, 6, 7 and 11 use code that was changed here. Their tests passed.
  In the following night, the long tests of milestones 4 to 9 passed too, see the
  [final report](final-report.md).
- With a network delay of 50 ms on `lab2`, the page got its answer in 0.03 s.

## Problems found

| Problem | Solution |
|---|---|
| In the console, Escape and the next key arrived together. `vi` took them for one special key. | Escape travels alone, with a short pause after it |
| "New VM" showed fields that did not belong there | `display` in the style had won against `hidden` |
| Closing the console left a question behind, and the browser reported an error | The page ends its question first |

## Limits

- **Not tested:** the window on Wayland, a cluster of several real computers, and
  VMs with a network outside of the lab, because that needs `sudo`. No person
  has worked with the window yet. The tests with the keyboard ran in Chrome, not
  in the window itself.
- `sudo vmm network up` still needs the terminal.
- In the form, a host gets one fault. "Make it sick" can add others later.
- VMs of other real hosts can be seen, but not managed. That would need new
  orders from the controller.
- A new VM gets the supplied Linux, or an image. Other kernels need `vmm run`.
- The console has 80 columns and 24 lines, and only 8 colours. Only one console
  can be open for each VM.
- The size of a disk cannot be changed later.
- Whoever takes over the browser part can stop and delete the VMs of this user.
