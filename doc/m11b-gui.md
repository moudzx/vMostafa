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
| Somebody clicks too fast | Deleting and turning off by force ask first, and "Cancel" is selected |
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
- `sudo vmm network up` and `sudo vmm lab up` still need the terminal.
- VMs of other real hosts can be seen, but not managed. That would need new
  orders from the controller.
- A new VM gets the supplied Linux, or an image. Other kernels need `vmm run`.
- The console has 80 columns and 24 lines, and only 8 colours. Only one console
  can be open for each VM.
- The size of a disk cannot be changed later.
- Whoever takes over the browser part can stop and delete the VMs of this user.
