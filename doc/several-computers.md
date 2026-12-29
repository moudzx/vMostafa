# Several computers

How to run vMostafa on real hosts that share a cluster.

**Nobody has tried this between real computers yet.** The same commands were tested with
several hosts on one computer, where everything is simpler. So use VMs that you can
afford to lose, and please [tell us](https://github.com/moudzx/vMostafa/issues) how it went.

## What you need

- At least two computers, better three. A sick host is found by comparing it with the
  others.
- Linux with KVM on each of them, and if possible the same kind of processor. A VM cannot
  move to a processor that lacks something that the VM uses.
- A network that you trust, with cables. Wi-Fi is slow, and its delays change a lot.
- Fixed addresses. Here, computer A is `192.168.1.10`, B is `192.168.1.11`, and C is
  `192.168.1.12`.
- The same user number on all of them. `id -u` shows it.

## 1. Install the same version everywhere

Follow the [installation](../README.md#installation) on each computer. Then:

```bash
sudo make install
sudo vmostafa network up
```

## 2. Share a folder for the disks

A move copies the memory of a VM, but not its disk. So all hosts need the same files at the
same place. Here, A shares a folder with NFS. **On A:**

```bash
sudo apt install nfs-kernel-server
sudo mkdir -p /srv/vmostafa && sudo chown $USER /srv/vmostafa
echo "/srv/vmostafa 192.168.1.0/24(rw,sync,no_subtree_check)" | sudo tee -a /etc/exports
sudo exportfs -ra
```

**On B and C:**

```bash
sudo apt install nfs-common
sudo mkdir -p /srv/vmostafa
sudo mount -t nfs4 192.168.1.10:/srv/vmostafa /srv/vmostafa
```

Whatever you use instead of NFS must support locks and direct access (`O_DIRECT`).

## 3. Start the controller and the first host

**On A:**

```bash
vmostafa controller start --listen 192.168.1.10:7700
vmostafa host start --name A --controller 192.168.1.10:7700 --listen 192.168.1.10
```

## 4. Let the others join

The key is the password of the cluster. Copy it only through SSH. **On B:**

```bash
scp 192.168.1.10:.local/share/vmm-controller/key ~/vmostafa.key
vmostafa host start --name B --controller 192.168.1.10:7700 \
                    --listen 192.168.1.11 --key ~/vmostafa.key
```

On C, do the same with the name `C` and `192.168.1.12`.

## 5. Move a VM

**On A:**

```bash
vmostafa hosts                                # all of them should be online
truncate -s 1G /srv/vmostafa/web.img
vmostafa run --name web --disk /srv/vmostafa/web.img
vmostafa migrate web --to B
vmostafa mode auto                            # from now on, VMs leave sick hosts
```

To see everything, start `vmostafa-gui` on any of them. It manages only the VMs of the
computer where it runs.

## After a restart of a computer

```bash
sudo vmostafa network up
sudo mount -t nfs4 192.168.1.10:/srv/vmostafa /srv/vmostafa      # on B and C
vmostafa controller start --listen 192.168.1.10:7700             # on A
vmostafa host start                                              # on all of them
```

## What to know before

- **The network of a VM.** Each computer has its own network for VMs. After a move, a VM
  should still reach the internet, but its open connections break, and VMs on different
  computers cannot reach each other. In the lab, all hosts share one switch, so there it
  works.
- **Computer A is important.** It has the controller and the disks. Without the controller,
  VMs go on, but none can start or move. Without the disks, all VMs stand still or fail.
- **A host that dies completely** takes its VMs with it. They are not started elsewhere,
  because nobody can be sure that they do not run any more.
- **A firewall** must let the computers reach each other on all ports. The controller uses
  port 7700, and each host takes a new port when it starts.
- **One key for all.** Whoever has the key of the cluster can pretend to be any of its
  hosts. All connections are encrypted.
- **32 VMs** at most in one cluster.
