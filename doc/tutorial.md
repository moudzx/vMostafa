# Tutorial

From the first VM to a sick host, in about 30 minutes. First, [install](../README.md#install)
vMostafa.

- [1. The window](#1-the-window)
- [2. The terminal](#2-the-terminal)
- [3. Snapshots](#3-snapshots)
- [4. A VM with a disk and a website](#4-a-vm-with-a-disk-and-a-website)
- [5. A complete Debian](#5-a-complete-debian)
- [6. A host gets sick](#6-a-host-gets-sick)
- [If something does not work](#if-something-does-not-work)

## 1. The window

```bash
vmostafa-gui
```

![The window, with two running VMs and a snapshot](images/gui.png)

1. Press **New VM**, give it the name `first`, and create it.
2. Press **Console**, and then Enter. You are in a Linux of its own. Try `uname -a`, or
   `ls /`.
3. Close the console. The VM goes on.
4. Press the **name** of the VM. Here you can pause it, limit its processor, save a
   snapshot, stop it, and delete it.

`CPU` is what the VM uses at the moment, and `Memory` is the most that it may use.

## 2. The terminal

Everything in the window has a command, too:

```bash
vmostafa run --name demo --no-net     # create a VM and start it
vmostafa list                         # all VMs
vmostafa show demo                    # all about one VM
vmostafa console demo                 # go inside
```

The VM greets you with its name, and says how to leave: **Ctrl-A, then D**. It goes on
running. `exit` or `poweroff` would turn it off.

```bash
vmostafa pause demo                   # freeze it. Its memory stays
vmostafa resume demo
vmostafa limit demo 50                # at most half of one processor
vmostafa stop demo                    # turn it off. Its memory is lost
vmostafa start demo
```

In `vmostafa list`, the column `CPU` is this limit, not what the VM uses.

`--no-net` means that the VM has no network card. Without it, the network has to be
prepared first, see [part 4](#4-a-vm-with-a-disk-and-a-website).

## 3. Snapshots

A snapshot saves a VM with everything that is open in it. Later, it goes on exactly there:

```bash
vmostafa snapshot demo demo.snap --stop       # save it and turn it off
vmostafa restore demo.snap --name copy        # it goes on
```

| | The VM | Its disks | Good for |
|---|---|---|---|
| `snapshot NAME FILE` | goes on | are copied | Going back after a mistake, and copies |
| `snapshot NAME FILE --stop` | turns off | are not copied | Going on later |

A VM with a network remembers its address, and two VMs cannot have the same. So delete the
old one first, or restore with `--no-net`.

Clean up:

```bash
vmostafa stop copy
vmostafa delete copy --yes
vmostafa delete demo --yes            # disk images are kept, unless you add --disks
rm demo.snap
```

## 4. A VM with a disk and a website

```bash
sudo vmostafa network up              # once after each start of the computer
truncate -s 256M web.img              # an empty file of 256 MB
/usr/sbin/mkfs.ext4 -q web.img        # make it a disk. This erases what is on it
vmostafa run --name web --disk web.img --console
```

The last command prints the address of the VM, such as `10.77.0.11`, and opens its
console. The disk is the folder `/disk`, and what is there is kept after a restart:

```bash
mkdir -p /disk/www
echo "<h1>Hello from my own VM</h1>" > /disk/www/index.html
httpd -h /disk/www
```

Now open `http://10.77.0.11` in your browser. VMs reach each other, your computer and the
internet. Other computers cannot reach them.

A disk is chosen when a VM is created. To give one to a VM that exists, delete the VM and
create it again.

## 5. A complete Debian

In the folder of the project:

```bash
sudo apt install debootstrap debian-archive-keyring
make debian                           # once: with Redis, Nginx and PostgreSQL
vmostafa run --name debian --image guest/out/debian.img --mem 1G --console
```

`--image` is a disk that the VM starts from. `--disk` is only more space for files.

The console logs you in as root. `apt update && apt install htop` works as on any Debian,
and its web server answers at the address of the VM. To turn it off, type `poweroff`. Each
VM needs its own copy of the image. `make debian DISTRO=ubuntu` makes an Ubuntu.

## 6. A host gets sick

The lab simulates several hosts on your computer, so nothing real has to break.

1. In the window, press **Set up a lab**:

   ![The form for a new lab](images/lab-setup.png)

2. Keep the values: 3 hosts with 2 VMs each. `lab1` gets slow disks after 30 seconds, and
   the VMs of a sick host move. The form refuses what your computer cannot do.
3. Press **Start the lab**, and type your password. Only root can create simulated hosts.
4. Wait. About five seconds after its disk has become slow, `lab1` is sick, and the
   window says why. Then all its VMs leave for other hosts by themselves, while they run:

   ![lab1 is sick, and its VMs are moving](images/dashboard.png)

5. Press **Make it sick** at another host, and try something else.
6. Press **Stop the lab**. This also deletes the VMs that the form has made.

On each host, one VM reads from its disk all the time, and the other one only computes. So
the second one never has disk requests, and does not feel a slow disk.

**With real apps:** under **The VMs work with**, choose for example **Web and database**.
Each VM is then a Debian with Nginx and PostgreSQL, which needs `make debian` once, see
[part 5](#5-a-complete-debian). The start takes some seconds longer, and both go on while
their VM moves.

**Your own image on a host of the lab:** press **New VM**, choose a host under **Where**,
and as the disk **A copy of an image file**. Give the full path of the image, and at least
512 MB of memory. The lab gets a copy, and your image does not change.

**The same at the terminal:**

```bash
vmostafa lab setup --hosts 3 --vms 2 --sick lab1:disk-delay:severe --after 30 --for 120
vmostafa --host lab1 hosts            # where is each VM?
vmostafa --host lab1 why lab1         # why is it sick?
vmostafa --host lab1 watch --once     # what has happened?
vmostafa lab down --demo
```

**What the window can say about a host:**

| Verdict | Meaning |
|---|---|
| Healthy | Nothing stands out |
| Sick | It is much slower than the others, and its VMs suffer |
| Was sick | It gets no VMs until you press **It is healthy again** |
| Noisy neighbour | One VM takes too much from the others |
| VM problem | The host is fine, but one VM is not. For example, it needs more than its limit. |
| Shared problem | Most hosts have the same problem, so moving would not help |
| Full, unsure | All its processors are busy, or it is slow and no VM suffers |

There are commands for real hosts, too, but nobody has tried them between real computers
yet: [Several computers](several-computers.md).

## If something does not work

| Problem | Solution |
|---|---|
| `/dev/kvm`: permission denied | `sudo usermod -aG kvm $USER`, then log out and in again |
| There is no `vmostafa-gui` | Install `libwebkit2gtk-4.1-dev`, and run `make` again. Or use `vmostafa dashboard` and a browser. |
| A VM has no network | Tick **Network** in the window, or run `sudo vmostafa network up`. Then stop and start the VM. |
| "A lab is already running" | `vmostafa lab down` |
| A VM does not react | `vmostafa log NAME` shows what it printed. `vmostafa stop NAME --force` turns it off. |
| A host is healthy again, but gets no VMs | `vmostafa clear HOST` takes its mark away |
| `vmostafa`: command not found | `sudo make install`. Until then, write `./vmostafa` in the folder of the project. |
| "Another VM has the address of this one" | Delete the VM that the snapshot came from, or add `--no-net` |
| Something else | `vmostafa help`, or [report it](https://github.com/moudzx/vMostafa/issues) |
