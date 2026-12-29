#!/usr/bin/env python3
"""
T2.8: compare our hypervisor with QEMU, as Section 9.8 of the design says.

Run it with: make compare        (needs: sudo apt install qemu-system-x86)
    REPEATS=5     how often each one is measured (default 30)
    KINDS=vmm     only some of the names below, separated by commas

Every VM gets the same kernel, the same tiny system, the same disk image, the
same memory, one CPU, and the same cores of this computer. They are
measured in rounds: each round has every kind once, in random order. So if the
computer gets hot and slower after a while, it hits all of them the same. The result is the
median, never the best run.

What is compared:
    vmm              our hypervisor
    qemu             the standard machine (q35), tuned: direct I/O, io_uring
                     and a thread of its own for the disk
    microvm          QEMU's small machine, tuned in the same way
    qemu+vhost       as qemu, but the host's kernel handles the network
    microvm+vhost    as microvm, but with the same help
"""
import json
import os
import random
import re
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time

os.chdir(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
os.environ["PATH"] += ":/usr/sbin:/sbin"

REPEATS = int(os.environ.get("REPEATS") or 30)
SECONDS = float(os.environ.get("BENCH_SECONDS") or 2)
# Only to test this script on a computer without KVM
EMULATE = os.environ.get("BENCH_EMULATE") == "1"
MEMORY_MB = 512
DISK_MB = 1024
KERNEL, INITRD = "guest/out/bzImage", "guest/out/initramfs.cpio.gz"
TAP, MAC, ADDRESS = "vmm-tap1", "02:76:6d:00:00:0b", "10.77.0.11"
COMMAND = ("quiet vmm.name=bench ip=%s::10.77.0.1:255.255.255.0:bench:eth0:off"
           % ADDRESS)
QEMU = "qemu-system-x86_64"

MEASURES = [  # name, title, unit, higher is better
    ("random_read", "Random reads, 4 KB", "per second", True),
    ("random_write", "Random writes, 4 KB", "per second", True),
    ("read", "Reading in order", "MB/s", True),
    ("write", "Writing in order", "MB/s", True),
    ("to_host", "Network, VM to host", "MB/s", True),
    ("to_guest", "Network, host to VM", "MB/s", True),
    ("memory", "Extra memory per VM", "MB", False),
    ("start_stop", "Start and stop Linux", "ms", False),
]


def cores():
    """Four separate fast cores: three for the VM, one for the other side."""
    allowed = os.sched_getaffinity(0)
    try:  # laptops with two kinds of cores name the fast ones here
        text = open("/sys/devices/cpu_core/cpus").read().strip()
        fast = set()
        for part in text.split(","):
            first, _, last = part.partition("-")
            fast |= set(range(int(first), int(last or first) + 1))
        allowed &= fast
    except OSError:
        pass
    chosen = []
    for cpu in sorted(allowed):
        path = "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list"
        try:
            first = int(re.match(r"\d+", open(path % cpu).read()).group())
        except (OSError, AttributeError):
            first = cpu
        if first not in chosen and first in allowed:
            chosen.append(first)
    if len(chosen) < 4:
        return None, None
    return set(chosen[:3]), {chosen[3]}


def command_line(kind, tools, disk, network):
    """How to start one VM. "tools" and "disk" may be None."""
    if kind == "vmm":
        command = ["./vmostafa-run", "--kernel", KERNEL, "--initrd", INITRD,
                   "--mem", "%dM" % MEMORY_MB]
        if tools:
            command += ["--disk", tools + ",ro", "--disk", disk]
        if network:
            command += ["--net", "%s,%s" % (TAP, MAC)]
        return command + ["--cmd"]

    small = kind.startswith("microvm")
    bus = "device" if small else "pci"
    command = [QEMU, "-nodefaults", "-no-user-config", "-display", "none",
               "-serial", "stdio", "-no-reboot",
               "-accel", "tcg" if EMULATE else "kvm",
               "-cpu", "max" if EMULATE else "host",
               "-smp", "1", "-m", str(MEMORY_MB), "-kernel", KERNEL,
               "-initrd", INITRD]
    if small:
        command += ["-M", "microvm,acpi=off,isa-serial=on,rtc=off"]
    else:
        command += ["-M", "q35,usb=off,sata=off,smbus=off", "-vga", "none"]
    if tools:
        command += [
            "-object", "iothread,id=io",
            "-drive", "if=none,id=tools,format=raw,readonly=on,file=" + tools,
            "-device", "virtio-blk-%s,drive=tools" % bus,
            "-drive", "if=none,id=disk,format=raw,cache=none,aio=io_uring,"
                      "file=" + disk,
            "-device", "virtio-blk-%s,drive=disk,iothread=io,queue-size=256"
                       % bus,
        ]
    if network:
        command += [
            "-netdev", "tap,id=net,ifname=%s,script=no,downscript=no,vhost=%s"
                       % (TAP, "on" if kind.endswith("vhost") else "off"),
            "-device", "virtio-net-%s,netdev=net,mac=%s" % (bus, MAC),
        ]
    return command + ["-append"]


def append(kind, text):
    if kind == "vmm":
        return text                      # our hypervisor adds its own part
    # The small machine has no keyboard controller to restart it.
    restart = "t" if kind.startswith("microvm") else "k"
    return "console=ttyS0 reboot=%s panic=1 %s" % (restart, text)


def own_memory_mb(pid):
    """Memory of the process without the memory of the guest."""
    total = guest = size = 0
    for line in open("/proc/%d/smaps" % pid):
        if line.startswith("Size:"):
            size = int(line.split()[1])
        elif line.startswith("Rss:"):
            rss = int(line.split()[1])
            total += rss
            if size >= MEMORY_MB * 1024:
                guest += rss
    return (total - guest) / 1024


def run_once(kind, tools, disk, vm_cores, client_cores):
    """Start one VM, and measure everything in it."""
    command = command_line(kind, tools, disk, True)
    command.append(append(kind, COMMAND + " vmm.run=/disk/bench.sh"))
    pin = (lambda: os.sched_setaffinity(0, vm_cores)) if vm_cores else None
    output = tempfile.TemporaryFile()
    vm = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=output,
                          stderr=subprocess.STDOUT, preexec_fn=pin)

    def console():
        # Not read(): that would also move the place where the VM writes.
        return os.pread(output.fileno(), 1 << 20, 0).decode(errors="replace")

    try:
        end = time.time() + 120 + 20 * SECONDS
        while "bench: ready" not in console():
            if vm.poll() is not None or time.time() > end:
                raise RuntimeError(console()[-3000:])
            time.sleep(0.05)
        pin = ((lambda: os.sched_setaffinity(0, client_cores))
               if client_cores else None)
        client = subprocess.run(
            ["build/bench", "client", ADDRESS, str(SECONDS)],
            capture_output=True, text=True, preexec_fn=pin, timeout=200)
        if client.returncode:
            raise RuntimeError(client.stderr + console()[-2000:])
        text = console() + client.stdout
        result = {name: float(value) for name, value in
                  re.findall(r"bench: (\w+) (\d+)", text)}
        result["memory"] = own_memory_mb(vm.pid)
        return result
    finally:
        vm.send_signal(signal.SIGTERM)
        try:
            vm.wait(20)
        except subprocess.TimeoutExpired:
            vm.kill()
            vm.wait()
        output.close()


def start_and_stop(kind, vm_cores):
    """How long until a VM has booted Linux and is gone again, in ms."""
    command = command_line(kind, None, None, False)
    command.append(append(kind, "quiet vmm.exit"))
    pin = (lambda: os.sched_setaffinity(0, vm_cores)) if vm_cores else None
    start = time.monotonic()
    done = subprocess.run(command, stdin=subprocess.DEVNULL,
                          capture_output=True, preexec_fn=pin, timeout=200)
    if done.returncode or b"is running" not in done.stdout:
        raise RuntimeError((done.stdout + done.stderr).decode()[-3000:])
    return (time.monotonic() - start) * 1000


def show(value):
    return "%.1f" % value if value < 100 else "{:,.0f}".format(value)


def main():
    if not shutil.which(QEMU):
        sys.exit("FAIL  QEMU is missing. Run: sudo apt install qemu-system-x86")
    kinds = ["vmm", "qemu", "microvm"]
    if os.access("/dev/vhost-net", os.R_OK | os.W_OK):
        kinds += ["qemu+vhost", "microvm+vhost"]
    else:
        print("INFO  /dev/vhost-net cannot be used here, so QEMU is measured "
              "only without it.\n      Try: sudo modprobe vhost_net")

    if os.environ.get("KINDS"):
        kinds = [k for k in kinds if k in os.environ["KINDS"].split(",")]

    work = tempfile.mkdtemp(prefix="compare.", dir="build")
    results = {kind: {name: [] for name, *_ in MEASURES} for kind in kinds}
    try:
        files = os.path.join(work, "files")
        os.mkdir(files)
        shutil.copy("build/bench", files)
        with open(os.path.join(files, "bench.sh"), "w") as f:
            f.write("/disk/bench guest /dev/vdb %s\n" % SECONDS)
        tools = os.path.join(work, "tools.img")
        disk = os.path.join(work, "disk.img")
        subprocess.run(["truncate", "-s", "16M", tools], check=True)
        subprocess.run(["mkfs.ext4", "-q", "-F", "-d", files, tools],
                       check=True)
        with open(disk, "wb") as f:       # real data, so nothing is a hole
            for _ in range(DISK_MB):
                f.write(os.urandom(1 << 20))
            os.fsync(f.fileno())

        vm_cores, client_cores = cores()
        jobs = []
        for _ in range(REPEATS):
            jobs += random.sample(kinds, len(kinds))
        print("Measuring %d VMs, about %d minutes..." % (
            len(jobs), max(1, round(len(jobs) * (6.3 * SECONDS + 3) / 60))),
            flush=True)
        for number, kind in enumerate(jobs, 1):
            for name, value in run_once(kind, tools, disk, vm_cores,
                                        client_cores).items():
                results[kind][name].append(value)
            results[kind]["start_stop"].append(start_and_stop(kind, vm_cores))
            if number % 10 == 0:
                print("  %d of %d" % (number, len(jobs)), flush=True)
    except RuntimeError as error:
        print("FAIL  a VM (%s) did not work:\n%s" % (kind, error))
        return 1
    finally:
        shutil.rmtree(work)

    version = subprocess.run([QEMU, "--version"], capture_output=True,
                             text=True).stdout.splitlines()[0]
    lines = ["%d rounds, each in random order, %s" % (REPEATS, version),
             "Median, and in brackets the middle half of all runs", ""]
    middle = {}
    for name, title, unit, _ in MEASURES:
        lines.append("%s (%s)" % (title, unit))
        for kind in kinds:
            values = results[kind][name]
            middle[kind, name] = statistics.median(values)
            low, _, high = (statistics.quantiles(values, n=4)
                            if len(values) > 1 else values * 3)
            lines.append("  %-14s %10s   (%s to %s)" % (
                kind, show(middle[kind, name]), show(low), show(high)))
        lines.append("")

    if not {"vmm", "qemu", "microvm"} <= set(kinds):
        print("\n".join(lines))
        return 0                             # nothing to compare

    # Did the computer slow down on the way?
    third = max(1, REPEATS // 3)
    speeds = [statistics.median(v[-third:]) / statistics.median(v[:third])
              for kind in kinds for v in [results[kind]["to_host"]]]
    change = statistics.median(speeds)
    if not 0.85 < change < 1.15:
        lines += ["NOTE  This computer ran at %d%% of its first speed at the "
                  "end, perhaps" % (100 * change),
                  "      because of heat. It hits all kinds the same.", ""]

    # The targets apply to the better one of the two QEMU machines.
    failed = 0
    lines.append("Targets, against the better QEMU without vhost")
    for name, title, _, _ in MEASURES[:6]:
        target = 60 if name.startswith("to_") else 70
        best = max(middle["qemu", name], middle["microvm", name])
        share = 100 * middle["vmm", name] / best
        ok = share >= target
        failed |= not ok
        lines.append("%s  %-22s %4.0f%% of QEMU, wanted %d%%" % (
            "PASS" if ok else "FAIL", title, share, target))
    ok = middle["vmm", "memory"] <= 15
    failed |= not ok
    lines.append("%s  %-22s %.1f MB, wanted at most 15 MB" % (
        "PASS" if ok else "FAIL", "Extra memory per VM",
        middle["vmm", "memory"]))
    text = "\n".join(lines)
    print("\n" + text)
    with open("build/compare.txt", "w") as f:
        f.write(text + "\n")
    with open("build/compare.json", "w") as f:
        json.dump(results, f, indent=1)
    print("\nSaved in build/compare.txt, all single values in "
          "build/compare.json")
    return 1 if failed else 0


sys.exit(main())
