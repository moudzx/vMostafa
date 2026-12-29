#!/usr/bin/env python3
"""
T6.5: the whole system for a long time. Three hosts in the lab, six VMs that
check their own data, encrypted connections and automatic moves. Meanwhile,
hosts get sick at random, and VMs are moved by hand. Needs root for the lab:

    sudo python3 tests/endurance.py [MINUTES] [SEED]      (default 60)

At the end, every VM must exist exactly once and still make progress, no data
may be wrong, and no service may need more and more memory.
"""
import json
import os
import random
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

os.chdir(os.path.dirname(os.path.abspath(__file__)) + "/..")
minutes = float(sys.argv[1]) if len(sys.argv) > 1 else 60
seed = int(sys.argv[2]) if len(sys.argv) > 2 else random.randrange(10000)
r = random.Random(seed)
if os.getuid() != 0:
    sys.exit("FAIL  this needs root rights: sudo python3 tests/endurance.py")
if os.path.exists("/sys/fs/cgroup/vmm-lab"):
    sys.exit("FAIL  a lab is running. First: ./vmostafa lab down")
work = os.path.abspath(tempfile.mkdtemp(prefix="endurance.", dir="build"))
os.environ["VMM_LAB_HOME"] = work + "/lab"
HOSTS = ["lab1", "lab2", "lab3"]
FAULTS = ["disk-delay", "disk-stall", "net-delay", "packet-loss", "cpu",
          "memory"]
problems, counts = [], {}
progress = {}                                # VM: the last number it printed
VMS = {
    "count1": "counter 0 50", "count2": "counter 0 50",
    "memory1": "memcheck 64 20 0", "memory2": "memcheck 128 40 0",
    "disk1": "io_verify 32 100000000 1", "disk2": "io_verify 32 100000000 2",
}


def vmm(*words, timeout=900):
    # A file, not a pipe: services in the background would keep a pipe open.
    with open(work + "/output", "w+") as f:
        p = subprocess.run(["./vmostafa", *words], stdin=subprocess.DEVNULL,
                           stdout=f, stderr=f, timeout=timeout)
        f.seek(0)
        return p.returncode, f.read()


def count(what):
    counts[what] = counts.get(what, 0) + 1


def problem(text):
    problems.append(text)
    print(f"FAIL  {time.strftime('%T')} {text}", flush=True)


def places():
    """{vm: [hosts that run it]}, asked of the hosts themselves."""
    found = {vm: [] for vm in VMS}
    for h in HOSTS:
        try:
            vms = json.loads(vmm("--host", h, "list", "--json")[1])
        except ValueError:
            vms = []
        for v in vms:
            if v.get("name") in found and v.get("state") in ("running",
                                                             "paused"):
                found[v["name"]].append(h)
    return found


def check(patience=120):
    """Each VM runs exactly once, goes on, and has seen no wrong data."""
    end = time.time() + patience
    late = dict(VMS)
    while late and time.time() < end:
        where = places()
        for vm in list(late):
            if len(where[vm]) != 1:
                continue
            log = vmm("--host", where[vm][0], "log", vm)[1]
            if re.search(r"WRONG|[1-9]\d* wrong|error|failed", log):
                problem(f"{vm}: {log.strip()[-200:]}")
                return
            # What must change: the text, or for a disk the bytes written. After
            # a move, both start again.
            now = (where[vm][0], len(log))
            if vm.startswith("disk"):
                show = vmm("--host", where[vm][0], "show", vm, "--json")[1]
                now += tuple(re.findall(r'"disk_written_bytes": (\d+)', show))
            if progress.get(vm) not in (None, now) and \
                    progress[vm][0] == now[0]:
                late.pop(vm)
            progress[vm] = now
        time.sleep(1)
    for vm in late:
        problem(f"{vm} runs at {places()[vm]} and does not go on")


def service_memory():
    """KB of the controller and the hosts, without VMs"""
    total = 0
    for h in HOSTS:
        with open(f"/sys/fs/cgroup/vmm-lab/{h}/cgroup.procs") as f:
            for pid in f.read().split():
                try:
                    if "vmostafa-run" in os.readlink(f"/proc/{pid}/exe"):
                        continue
                    text = open(f"/proc/{pid}/smaps_rollup").read()
                    total += int(re.search(r"Pss_Anon:\s+(\d+)", text)[1])
                except (OSError, TypeError):
                    pass
    return total


def a_fault():
    host, fault = r.choice(HOSTS), r.choice(FAULTS)
    level = r.choice(["mild", "medium", "severe"])
    vmm("fault", "inject", host, fault, level)
    time.sleep(r.uniform(8, 40))
    vmm("fault", "clear")
    count(f"fault {fault}")


def a_move():
    where = places()
    vm = r.choice(list(VMS))
    if len(where[vm]) != 1:
        return
    to = r.choice([h for h in HOSTS if h != where[vm][0]])
    code, text = vmm("--host", where[vm][0], "migrate", vm, "--to", to,
                     "--at-most", "3000")
    # A sick host refuses, and that is right.
    count("moved by hand" if code == 0 else "refused by hand")


def stop(*_):
    raise KeyboardInterrupt


signal.signal(signal.SIGTERM, stop)
start = time.time()
try:
    os.makedirs(work + "/lab/controller")
    with open(work + "/lab/controller/limits.json", "w") as f:
        json.dump(dict(stay_s=20), f)
    uid, gid = int(os.environ.get("SUDO_UID", 0)), int(os.environ.get(
        "SUDO_GID", 0))
    for folder, names, files in os.walk(work):
        for name in [folder] + [os.path.join(folder, f) for f in files]:
            os.chown(name, uid, gid)
    code, text = vmm("lab", "up")
    if code:
        sys.exit("FAIL  the lab: " + text)
    print("      the lab is up", flush=True)
    for i, (vm, command) in enumerate(VMS.items()):
        words = ["--host", HOSTS[i % 3], "run", "--name", vm, "--no-net",
                 "--kernel", "build/testos.bin", "--mem", "192M", "--cmd",
                 command]
        if vm.startswith("disk"):
            vmm("lab", "disk", vm, "--size", "64M")
            words += ["--disk", f"{work}/lab/disks/{vm}"]
        code, text = vmm(*words)
        if code:
            sys.exit(f"FAIL  {vm}: {text}")
        print(f"      {vm} runs on {HOSTS[i % 3]}", flush=True)
    vmm("--host", "lab1", "mode", "auto")
    time.sleep(5)
    check()
    print(f"      {minutes:.0f} minutes, seed {seed}", flush=True)
    memory, said = [], time.time()
    while time.time() - start < minutes * 60 and len(problems) < 5:
        r.choices([a_fault, a_move], [2, 1])[0]()
        time.sleep(r.uniform(2, 10))
        for h in HOSTS:
            vmm("--host", "lab1", "clear", h)
        vmm("--host", "lab1", "mode", "auto")
        check()
        memory.append(service_memory())
        if time.time() - said > 1800:
            said = time.time()
            print(f"      after {(said - start) / 60:.0f} minutes: {counts}, "
                  f"services need {memory[-1] // 1024} MB", flush=True)
    events = open(work + "/lab/controller/events.log").read()
    counts["moved by themselves"] = events.count('"type": "moved"')
    # The first part does not count: every program first asks for memory that
    # it then keeps.
    part = max(1, len(memory) // 5)
    early = sorted(memory[part:2 * part + 1])[-1] if memory else 0
    late = sorted(memory[-part:])[len(memory[-part:]) // 2] if memory else 0
    if late > early * 1.1 + 1024:
        problem(f"the services grew from {early} to {late} KB")
    print("INFO  " + ", ".join(f"{v} x {k}" for k, v in sorted(counts.items())))
    print(f"INFO  the services need {late // 1024} MB together")
except KeyboardInterrupt:
    print("Stopped")
    problems.append("stopped")
finally:
    if problems:
        keep = os.path.abspath("build/endurance-failed")
        subprocess.run(f"mkdir -p {keep}; cp {work}/lab/controller/*.log "
                       f"{work}/lab/controller/log {keep}/ 2>/dev/null; for h "
                       f"in lab1 lab2 lab3; do cp {work}/lab/$h/host.log "
                       f"{keep}/$h.log; done 2>/dev/null", shell=True)
        for h in HOSTS:                      # why a VM has stopped, too
            for vm in VMS:
                for name in ("messages.log", "console.log"):
                    path = f"{work}/lab/{h}/{vm}/{name}"
                    if os.path.exists(path):
                        text = open(path, errors="replace").read()[-20000:]
                        with open(f"{keep}/{h}-{vm}-{name}", "w") as f:
                            f.write(text)
        print(f"      the logs are in {keep}")
    vmm("lab", "down", "--force")
    shutil.rmtree(work, ignore_errors=True)
print("FAIL  endurance" if problems else
      f"PASS  {(time.time() - start) / 60:.0f} minutes with faults and moves: "
      "every VM runs exactly once, and no data is wrong")
sys.exit(1 if problems else 0)
