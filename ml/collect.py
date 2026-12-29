#!/usr/bin/env python3
"""
Collects the data from which the model learns, in the fault lab.

    collect.py FOLDER [--runs N] [--trial]

Six VMs run on three hosts, two on each: Redis, Nginx and PostgreSQL, twice.
A client measures their real response times all the time. One run takes about
45 seconds:

    12 s   everything is healthy, with a new random load for each VM
    20 s   something is wrong. The first 5 seconds do not count.
     8 s   healthy again, so that nothing of it is left

So each VM has a healthy response time for exactly the same load, a minute
earlier. The slowdown is the one divided by the other.

It writes, into FOLDER:
    runs.jsonl        what was done in each run, and when
    load-N.txt        the response times, one line per second and VM
    reports-N.log     what the hosts measured (written by the controller)

It can be stopped at any time. Started again, it goes on with the next run,
and with a new number N. The lab must be running, with VMM_LAB_HOME set, but
without any VMs. ml/run.sh does all of that.
"""
import argparse
import hashlib
import json
import math
import os
import random
import re
import shutil
import statistics
import subprocess
import sys
import time

os.chdir(os.path.dirname(os.path.abspath(__file__)) + "/..")
HOSTS = ["lab1", "lab2", "lab3"]
APPS = {                       # VM: app, host
    "redis1": ("redis", "lab1"), "nginx1": ("nginx", "lab1"),
    "postgres1": ("postgres", "lab2"), "redis2": ("redis", "lab2"),
    "nginx2": ("nginx", "lab3"), "postgres2": ("postgres", "lab3"),
}
SPEED = float(os.environ.get("SPEED", 1))       # less for slow test machines
MEMORY = os.environ.get("MEMORY", "512M")
RATES = {"redis": (100, 1500), "nginx": (40, 500), "postgres": (20, 200)}
FAULTS = ["disk-delay", "disk-stall", "packet-loss", "net-delay", "cpu",
          "memory"]
HEALTHY, FAULTY, SETTLE, AFTER = 12, 20, 5, 8
if SPEED < 1:
    HEALTHY, FAULTY, SETTLE, AFTER = 20, 30, 10, 15


def vmm(*words, timeout=300, check=True):
    r = subprocess.run(["./vmostafa", *words], stdin=subprocess.DEVNULL,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       text=True, timeout=timeout)
    if check and r.returncode:
        raise SystemExit(f"FAIL  vmm {' '.join(words)}: {r.stdout.strip()}")
    return r.stdout


def now_ms():
    return int(time.time() * 1000)


# ---- Disks and VMs ---------------------------------------------------------

def prepare_disks(folder, image):
    """One system for each VM. Copies of a file take no space at first."""
    ready = os.path.join(folder, "system.img")
    # With another app.sh, start again with new disks.
    stamp = os.path.join(folder, "system.txt")
    version = hashlib.sha256(open("ml/app.sh", "rb").read()).hexdigest()
    if not os.path.exists(stamp) or open(stamp).read() != version:
        for name in ["system", *APPS]:
            if os.path.exists(os.path.join(folder, name + ".img")):
                os.remove(os.path.join(folder, name + ".img"))
    if not os.path.exists(ready):
        print("      copying the system...", flush=True)
        temporary = ready + ".new"
        subprocess.run(["cp", "--sparse=always", "--reflink=auto", image,
                        temporary], check=True)
        # Finish what was going on when this system was last used.
        subprocess.run(["e2fsck", "-fp", temporary], stdout=subprocess.DEVNULL)
        for command in ["rm /ml-app.sh", "write ml/app.sh /ml-app.sh",
                        "set_inode_field /ml-app.sh mode 0100755"]:
            subprocess.run(["debugfs", "-w", "-R", command, temporary],
                           stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL)
        os.rename(temporary, ready)
        with open(stamp, "w") as f:
            f.write(version)
    for vm in APPS:
        disk = os.path.join(folder, vm + ".img")
        if not os.path.exists(disk):
            subprocess.run(["cp", "--sparse=always", "--reflink=auto", ready,
                            disk + ".new"], check=True)
            os.rename(disk + ".new", disk)
        path = os.path.join(os.environ["VMM_LAB_HOME"], "disks", vm)
        if not os.path.lexists(path):
            vmm("lab", "disk", vm, "--image", disk)


def start_vms():
    for vm, (app, host) in APPS.items():
        disk = os.path.join(os.environ["VMM_LAB_HOME"], "disks", vm)
        vmm("--host", host, "run", "--name", vm, "--mem", MEMORY,
            "--image", disk, "--cmd", f"init=/ml-app.sh ml={app}")
    end = time.time() + 180 / SPEED ** 0.5
    waiting = set(APPS)
    while waiting and time.time() < end:
        for vm in sorted(waiting):
            if "is ready" in vmm("--host", APPS[vm][1], "log", vm,
                                 check=False):
                waiting.remove(vm)
        time.sleep(1)
    for vm in waiting:
        print(f"FAIL  {vm} does not start:")
        print(vmm("--host", APPS[vm][1], "log", vm, check=False)[-1500:])
    if waiting:
        print(vmm("--host", "lab1", "list", check=False))
        raise SystemExit(1)


def address(vm):
    text = vmm("--host", APPS[vm][1], "show", vm, "--json")
    return re.search(r'"address": "([0-9.]+)', text).group(1)


# ---- Response times --------------------------------------------------------

class Load:
    def __init__(self, path):
        self.path = path
        self.process = subprocess.Popen(
            ["./vmostafa", "lab", "exec", "switch",
             os.path.abspath("build/load"), os.path.abspath(path)],
            stdin=subprocess.PIPE, text=True)
        for vm, (app, _host) in APPS.items():
            self.say(f"vm {vm} {app} {address(vm)}")

    def say(self, line):
        if self.process.poll() is not None:
            raise SystemExit("FAIL  the client has ended")
        self.process.stdin.write(line + "\n")
        self.process.stdin.flush()

    def stop(self):
        try:
            self.say("quit")
            self.process.wait(10)
        except (OSError, SystemExit, subprocess.TimeoutExpired):
            self.process.kill()


def read_load(path, start, end):
    """{vm: (number of answers, errors, 95th percentile in ms)}"""
    count, errors = {}, {}
    with open(path, "rb") as f:
        f.seek(max(0, os.path.getsize(path) - 3000000))
        for line in f.read().decode().split("\n")[1:]:
            words = line.split()
            if len(words) < 3 or not start < int(words[0]) <= end:
                continue
            errors[words[1]] = errors.get(words[1], 0) + int(words[2])
            buckets = count.setdefault(words[1], {})
            for word in words[3:]:
                b, n = word.split(":")
                buckets[int(b)] = buckets.get(int(b), 0) + int(n)
    result = {}
    for vm, buckets in count.items():
        total, seen = sum(buckets.values()), 0
        p95 = 0
        for b in sorted(buckets):
            seen += buckets[b]
            if seen >= total * 0.95:
                p95 = 1.1 ** b / 1000
                break
        result[vm] = (total, errors[vm], p95)
    return result


# ---- What to do ------------------------------------------------------------

def plan(count):
    """The same list each time, so that it can go on after a break."""
    r = random.Random(10)
    runs = []
    while len(runs) < count:
        some = [dict(kind="fault", fault=f, level=level, host=h)
                for f in FAULTS for level in ("medium", "severe")
                for h in HOSTS]
        some += [dict(kind="healthy") for _ in range(6)]
        some += [dict(kind="peak", vm=vm) for vm in APPS]
        some += [dict(kind="app", vm=vm) for vm in APPS]
        some += [dict(kind="noisy", host=h) for h in HOSTS]
        some += [dict(kind="shared", fault=f, level="severe")
                 for f in ("disk-delay", "net-delay", "disk-stall")]
        r.shuffle(some)
        runs += some
    for number, run in enumerate(runs):
        run["run"] = number
        run["rates"] = {}
        for vm, (app, host) in APPS.items():
            low, high = RATES[app]
            # Too few processors matter only when there is work.
            if run.get("fault") == "cpu" and run.get("host") == host:
                low = high * 0.5
            rate = math.exp(r.uniform(math.log(low), math.log(high)))
            run["rates"][vm] = max(8, round(rate * SPEED))
            # Some of them compute a lot, and some do not.
            work = r.choice([0, 0, r.randint(5, 50)])
            if run.get("fault") == "cpu" and run.get("host") == host:
                work = r.randint(30, 60)
            run.setdefault("work", {})[vm] = work
    return runs[:count]


TRIAL = [
    dict(kind="healthy"),
    dict(kind="fault", fault="disk-delay", level="severe", host="lab2"),
    dict(kind="fault", fault="net-delay", level="severe", host="lab1"),
    dict(kind="fault", fault="cpu", level="severe", host="lab3"),
    dict(kind="peak", vm="nginx1"),
    dict(kind="app", vm="redis2"),
    dict(kind="noisy", host="lab3"),
    dict(kind="fault", fault="memory", level="severe", host="lab2"),
]


def do_run(run, load):
    for vm, rate in run["rates"].items():
        load.say(f"heavy {vm} 0")
        load.say(f"work {vm} {run['work'][vm]}")
        load.say(f"rate {vm} {rate}")
    time.sleep(2)
    run["healthy_ms"] = [now_ms()]
    time.sleep(HEALTHY - 2)
    run["healthy_ms"].append(now_ms())
    run["fault_ms"] = [now_ms()]
    kind = run["kind"]
    try:
        if kind in ("fault", "shared"):
            vmm("fault", "inject", run.get("host", "all"), run["fault"],
                run["level"])
        elif kind == "peak":
            load.say(f"rate {run['vm']} {run['rates'][run['vm']] * 4}")
        elif kind == "app":
            load.say(f"heavy {run['vm']} 1")
        elif kind == "noisy":
            for i in range(3):
                vmm("--host", run["host"], "run", "--name", f"noise{i}",
                    "--no-net", "--mem", "32M", "--kernel",
                    "build/testos.bin", "--cmd", "cpu_burn 1000000")
        time.sleep(SETTLE)
        run["fault_ms"].append(now_ms())     # from here on, it counts
        time.sleep(FAULTY - SETTLE)
        run["fault_ms"].append(now_ms())
    finally:
        if kind in ("fault", "shared"):
            vmm("fault", "clear")
        elif kind == "noisy":
            for i in range(3):
                vmm("--host", run["host"], "stop", f"noise{i}", "--force",
                    check=False)
                vmm("--host", run["host"], "delete", f"noise{i}", "--yes",
                    check=False)
        elif kind in ("peak", "app"):
            load.say(f"heavy {run['vm']} 0")
            load.say(f"rate {run['vm']} {run['rates'][run['vm']]}")
    time.sleep(AFTER)
    before = read_load(load.path, *run["healthy_ms"])
    after = read_load(load.path, run["fault_ms"][1], run["fault_ms"][2])
    run["vms"] = {
        vm: dict(app=app, host=host, healthy=before.get(vm, (0, 0, 0)),
                 faulty=after.get(vm, (0, 0, 0)))
        for vm, (app, host) in APPS.items()}
    # A host may have been marked in the meantime. Forget that.
    for host in HOSTS:
        vmm("--host", "lab1", "clear", host, check=False)
    return run


def slowdown(v):
    return v["faulty"][2] / v["healthy"][2] if v["healthy"][2] else 0


def show(run):
    what = " ".join(str(run[k]) for k in ("kind", "fault", "level", "host",
                                          "vm") if k in run)
    print(f"      {run['run']:4d}  {what:38s}" + "  ".join(
        f"{vm} {slowdown(v):.1f}x" for vm, v in run["vms"].items()),
        flush=True)


# ---- Is the data good? -----------------------------------------------------

def reports_path(folder, session):
    return os.path.join(folder, f"reports-{session}.log")


def check_trial(runs, folder):
    problems = []
    for run in runs:
        for vm, v in run["vms"].items():
            answers, errors, p95 = v["healthy"]
            expected = run["rates"][vm] * (HEALTHY - 2)
            if answers < expected * 0.7 or errors > answers * 0.02:
                problems.append(f"run {run['run']}: healthy {vm} gave "
                                f"{answers} answers of {expected}, "
                                f"{errors} errors")
    healthy = [slowdown(v) for run in runs for vm, v in run["vms"].items()
               if run["kind"] == "healthy"]
    if statistics.median(healthy) > 1.5 or max(healthy) > 4:
        problems.append(f"healthy VMs are not steady: {healthy}")

    def expect(index, vm, least, most=1e9):
        s = slowdown(runs[index]["vms"][vm])
        if not least <= s <= most:
            problems.append(f"run {index}: {vm} is {s:.1f} times slower, "
                            f"expected {least} to {most}")
    expect(1, "postgres1", 5)                # slow disk
    expect(1, "nginx1", 0, 3)                # on another host
    expect(3, "nginx2", 1.5)                 # too few processors
    expect(3, "postgres2", 1.5)
    expect(2, "redis1", 5)                   # slow network
    expect(2, "nginx1", 5)
    expect(2, "postgres2", 0, 3)
    expect(5, "redis2", 2)                 # the app itself is slow
    text = open(reports_path(folder, runs[0]["session"])).read()
    for host in HOSTS:
        times = [int(t) for t in re.findall(rf"^R (\d+) {host}$", text, re.M)]
        inside = [t for t in times if t >= runs[0]["healthy_ms"][0]]
        seconds = (runs[-1]["fault_ms"][2] - runs[0]["healthy_ms"][0]) / 1000
        if len(inside) < seconds * (0.9 if SPEED == 1 else 0.5):
            problems.append(f"{host} sent {len(inside)} reports in "
                            f"{seconds:.0f} s")
    return problems


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("folder")
    parser.add_argument("--runs", type=int, default=165)
    parser.add_argument("--trial", action="store_true")
    parser.add_argument("--image", default="guest/out/debian.img")
    options = parser.parse_args()
    folder = options.folder
    os.makedirs(folder, exist_ok=True)
    name = "trial" if options.trial else "runs"
    path = os.path.join(folder, name + ".jsonl")
    if options.trial and os.path.exists(path):
        os.remove(path)
    done = set()
    if os.path.exists(path):
        done = {json.loads(line)["run"] for line in open(path)
                if line.endswith("}\n")}
    runs = plan(1000)
    if options.trial:
        rates = {vm: round(math.sqrt(RATES[app][0] * RATES[app][1]) * SPEED)
                 for vm, (app, _host) in APPS.items()}
        runs = [dict(r, run=i, work=dict.fromkeys(APPS, 0), rates={vm: max(8, n) for vm, n in
                                      rates.items()})
                for i, r in enumerate(TRIAL)]
        # The processor matters only when there is work.
        for vm in ("nginx2", "postgres2"):
            runs[3]["rates"][vm] = round(RATES[APPS[vm][0]][1] * SPEED)
            runs[3]["work"][vm] = 50
    else:
        runs = runs[:options.runs]
    todo = [r for r in runs if r["run"] not in done]
    if not todo:
        print("PASS  all runs are done already")
        return 0
    if len(vmm("--host", "lab1", "hosts").split("\n")) < 4:
        raise SystemExit("FAIL  the lab is not running")
    prepare_disks(folder, options.image)
    vmm("--host", "lab1", "mode", "off")
    if "redis1" not in vmm("--host", "lab1", "hosts"):
        start_vms()
    session = int(time.time())
    load = Load(os.path.join(folder, f"load-{session}.txt"))
    results, silent = [], 0
    try:
        for i, run in enumerate(todo):
            if i % 20 == 1 and not options.trial:
                each = HEALTHY + FAULTY + AFTER + 1
                print(f"      {len(todo) - i} runs left, about "
                      f"{(len(todo) - i) * each // 60} minutes", flush=True)
            result = do_run(run, load)
            result["session"] = session
            with open(path, "a") as f:
                f.write(json.dumps(result) + "\n")
                f.flush()
                os.fsync(f.fileno())
            show(result)
            results.append(result)
            # A VM that says nothing for two runs in a row has died.
            answers = [v["healthy"][0] - v["healthy"][1]
                       for v in result["vms"].values()]
            silent = silent + 1 if min(answers) <= 0 else 0
            if silent == 2 and not options.trial:
                raise SystemExit("FAIL  an app does not answer any more")
    finally:
        load.stop()
        shutil.copy(os.path.join(os.environ["VMM_LAB_HOME"], "controller",
                                 "reports.log"), reports_path(folder, session))
        vmm("fault", "clear", check=False)
    if options.trial:
        problems = check_trial(results, folder)
        for p in problems:
            print("      " + p)
        print("FAIL  the trial" if problems else
              "PASS  the trial: the data makes sense")
        return 1 if problems else 0
    print(f"PASS  {len(results)} runs collected")
    return 0


if __name__ == "__main__":
    sys.exit(main())
