# Getting started

From the download to a VM that leaves a sick host by itself. It takes about half
an hour, and most of that is one build that runs alone. You need a computer with
Linux and a terminal. You do not need to know anything about hypervisors.

If something in this guide does not work or is not clear, that is a mistake of
the guide. Please [report it](https://github.com/moudzx/vmm/issues).

## 1. Is this computer suitable?

```bash
ls -l /dev/kvm
```

If the file is there, go on. If not, switch on "virtualization" (VT-x or AMD-V)
in the BIOS. Inside another VM, it usually does not work.

It is written for Ubuntu 24.04 and Linux Mint 22. On other systems, the packages in
step 2 may have other names.

## 2. Install and build

```bash
sudo apt install git build-essential e2fsprogs cpio flex bison bc libelf-dev \
                 libssl-dev busybox-static iptables
sudo apt install libwebkit2gtk-4.1-dev      # only for the window
git clone https://github.com/moudzx/vmm
cd vmm
make
make guest                                  # some minutes, only once
```

`make guest` downloads and builds the small Linux that runs in the VMs.

**Permission denied for `/dev/kvm`?** Run `sudo usermod -aG kvm $USER`, then log
out and in again.

## 3. Your first VM

```bash
./vmm run --name first --no-net
./vmm console first
```

Press Enter. You are in a Linux of its own. Try `uname -a`, or `ls /`. To leave
it, press **Ctrl-A, then D**. The VM goes on.

```bash
./vmm list
./vmm snapshot first first.snap --stop      # save it, and turn it off
./vmm restore first.snap --name second      # it continues where it was
./vmm stop second
./vmm delete second --yes
./vmm delete first --yes
```

To see all this in a window instead, start `./vmm-gui`.

## 4. Three hosts on one computer

`vmm` is about computers that are sick but not dead: they still answer, but
everything on them is slow. To try that without breaking anything, the lab
simulates several hosts.

**The easy way:** start `./vmm-gui`, press **Set up a lab**, and then **Start the
lab**. After the password, three hosts with busy VMs appear. After 30 seconds,
`lab1` gets slow disks, and the VM that needs its disk leaves by itself. Everything
can be changed in the form. **Stop the lab** removes it again.

**At the terminal**, step by step:

```bash
sudo ./vmm lab up
```

Now a VM on `lab1`. It writes to its disk all the time and checks what it reads:

```bash
./vmm lab disk shop --size 128M
./vmm --host lab1 run --name shop --kernel build/testos.bin \
      --disk ~/.local/share/vmm-lab/disks/shop --cmd "io_verify 64 100000000"
```

Move it to another host, while it runs:

```bash
./vmm --host lab1 migrate shop --to lab2
./vmm --host lab1 hosts
```

## 5. Make a host sick

Start the window, or `./vmm dashboard` for a browser, and put it beside the
terminal:

```bash
./vmm-gui &
```

Allow `vmm` to move VMs by itself. Then give `lab2` a very slow disk:

```bash
./vmm --host lab1 mode auto
sleep 15
./vmm fault inject lab2 disk-delay severe
```

After about five seconds, `lab2` is sick, and the window says why. Then `shop`
leaves for another host by itself.

```bash
./vmm --host lab1 watch --once              # what happened, and why
./vmm --host lab1 why lab2
```

`lab2` keeps its mark, so that no VM goes back. When its disk is well again, say
so:

```bash
./vmm fault clear
./vmm --host lab1 clear lab2
```

## 6. Clean up

```bash
./vmm lab down
rm ~/.local/share/vmm-lab/disks/shop
```

## Where to go from here

| You want to | Read |
|---|---|
| Know all commands | [README](../README.md) |
| Run a complete Debian with a web server | [README, "A complete Debian"](../README.md#a-complete-debian) |
| Know how `vmm` recognises a sick host | [Milestone 9](m9-rules.md) |
| Know how a running VM moves | [Milestone 7](m7-live-migration.md) |
| Know what was tested, and what was not | [Final report](final-report.md) |
