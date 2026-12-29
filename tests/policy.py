#!/usr/bin/env python3
"""
Milestone 9: the real controller with invented hosts. Each of them says hello
and reports measurements as a real one does, but the test decides what they
are. So every case can be created exactly, without a lab and without root.
"""
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

os.chdir(os.path.dirname(os.path.abspath(__file__)) + "/..")
VMM = os.path.abspath(os.environ.get("VMM", "./vmostafa"))
work = tempfile.mkdtemp(prefix="m9.", dir="build")
work = os.path.abspath(work)
port = 21000 + os.getpid() % 9000
relay_port = port + 18002                   # it speaks TLS for us
relay = None
env = dict(os.environ, VMM_CONTROLLER_HOME=work + "/controller",
           VMM_HOME=work + "/home")
controller = None
failed = 0


def check(ok, text, more=""):
    global failed
    print(("PASS  " if ok else "FAIL  ") + text, flush=True)
    if not ok:
        failed = 1
        print("      " + str(more).replace("\n", "\n      ")[-1500:])


def start_controller():
    global controller
    log = open(work + "/log", "a")
    controller = subprocess.Popen(
        [VMM, "controller", "run", "--listen", f"127.0.0.1:{port}"], env=env,
        stdout=log, stderr=log)
    for _ in range(100):
        try:
            socket.create_connection(("127.0.0.1", port), 1).close()
            return
        except OSError:
            time.sleep(0.05)
    raise SystemExit("FAIL  the controller does not start")


def start_relay():
    global relay
    relay = subprocess.Popen(["./build/securetest", "relay", str(relay_port),
                              f"127.0.0.1:{port}", work + "/controller/key"])
    for _ in range(100):
        try:
            socket.create_connection(("127.0.0.1", relay_port), 1).close()
            return
        except OSError:
            time.sleep(0.05)
    raise SystemExit("FAIL  build/securetest does not start")


def vmm(*words):
    r = subprocess.run([VMM, *words], env=env, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, text=True, timeout=20)
    return r.returncode, r.stdout


def ask(op, host="x", **fields):
    q = dict(key=key, op=op, host=host, vm=0, migration=0, number=0, avoid=0,
             name="", to="", address="")
    q.update(fields)
    with socket.create_connection(("127.0.0.1", relay_port), 3) as s:
        s.sendall((json.dumps(q) + "\n").encode())
        data = b""
        while not data.endswith(b"\n"):
            part = s.recv(65536)
            if not part:
                return None
            data += part
    return json.loads(data)


class Host:
    """What it measures is in the fields. Anything can change at any time."""

    def __init__(self, name, number):
        self.name, self.address = name, f"127.0.0.{number}:7000"
        self.disk, self.net, self.free = 200, 100, 3000
        self.used, self.vms, self.tasks = 50, {}, {}
        self.orders, self.deaf, self.silent = [], False, False
        self.peers = ""

    def report(self):
        lines = [f"H 2 {self.used} 50 0 0 4096 {self.free} {self.disk} "
                 f"{self.disk} {self.net} 0 100 0"]
        for name, v in self.vms.items():
            lines.append(f"V {v['id']} {name} {v.get('busy', 0)} 256 0 "
                         f"{v.get('run', 100)} {v.get('wait', 0)} 0 100 "
                         f"{v.get('requests', 20)} {v.get('kb', 80)} "
                         f"{v.get('disk', self.disk)} "
                         f"{v.get('disk', self.disk)} 50 10 0 0 0 0 0 0")
        for number, (state, text) in self.tasks.items():
            lines.append(f"O {number} {state} {text}")
        return "\n".join(lines) + "\n"

    def tick(self):
        if self.silent:
            return
        ask("hello", self.name, address=self.address)
        a = ask("report", self.name, address=self.address,
                report=self.report())
        self.peers = a.get("peers", "")
        if a.get("order"):
            self.orders.append(a)
            if not self.deaf:
                self.tasks.setdefault(a["order"], (1, ""))


hosts = [Host("A", 2), Host("B", 3), Host("C", 4)]
A, B, C = hosts
running = True


def run_hosts():
    while running:
        end = time.time() + 1
        for h in hosts:
            try:
                h.tick()
            except (OSError, ValueError, AttributeError):
                pass                         # the controller is not there
        time.sleep(max(0, end - time.time()))


def wait_for(what, seconds=15):
    end = time.time() + seconds
    while time.time() < end:
        if what():
            return True
        time.sleep(0.1)
    return False


def events(kind=None, after=0):
    found = []
    with open(work + "/controller/events.log") as f:
        for line in f:
            if line.endswith("}\n"):         # not cut off by a crash
                e = json.loads(line)
                if e["n"] > after and kind in (None, e["type"]):
                    found.append(e)
    return found


def last():
    e = events()
    return e[-1]["n"] if e else 0


def all_healthy():
    out = vmm("hosts")[1]
    return len(re.findall(r"online +healthy", out)) == 3


def finish(host, ok=True, move_to=None):
    """The newest order of this host is done."""
    order = host.orders[-1]
    host.tasks[order["order"]] = (2 if ok else 3, "because")
    if ok and move_to:
        move_to.vms[order["name"]] = host.vms.pop(order["name"])


try:
    os.makedirs(work + "/controller")
    os.makedirs(work + "/home")
    with open(work + "/controller/limits.json", "w") as f:
        json.dump(dict(stay_s=8, settle_s=4, retry_s=2, disk_us=3000), f)
    start_controller()
    key = open(work + "/controller/key").read().strip()
    start_relay()
    with open(work + "/home/host.json", "w") as f:
        json.dump(dict(name="x", controller=f"127.0.0.1:{port}", key=key,
                       listen="127.0.0.1", most_mb=0), f)
    threading.Thread(target=run_hosts, daemon=True).start()
    time.sleep(1.5)
    for i, (h, name) in enumerate([(A, "web"), (A, "db"), (A, "mail"),
                                   (B, "shop"), (C, "wiki")]):
        r = ask("register", h.name, name=name)
        h.vms[name] = dict(id=r["vm"])
    ok = wait_for(all_healthy)
    code, out = vmm("mode")
    check(ok and code == 0 and out.startswith("advise") and
          A.peers.split() == ["127.0.0.3", "127.0.0.4"],
          "three hosts report, and all are healthy", vmm("hosts")[1] + out)

    # --- only advice -------------------------------------------------------
    n = last()
    A.disk = 80000
    wait_for(lambda: events("advice", n))
    time.sleep(1.5)
    code, why = vmm("why", "A")
    advice = [e["text"] for e in events("advice", n)]
    check(len(events("marked", n)) == 1 and len(advice) == 3 and
          "vmostafa migrate web --to" in advice[0] + advice[1] + advice[2] and
          not events("move", n) and not A.orders,
          "in mode advise, it says what to do and does nothing",
          events(None, n))
    check(code == 0 and "A: sick" in why and "80.0 ms. Normal is 0.2 ms" in why
          and "3 of its 3 VMs" in why and re.search(r"web .*slow", why),
          "'vmostafa why' explains it in plain words", why)

    begin = ask("begin", "B", vm=B.vms["shop"]["id"], to="A")
    new = ask("register", "A", name="more")
    check(begin["ok"] == 0 and "sick" in begin["error"] and new["ok"] == 0,
          "a sick host gets no VMs, even if a person asks", (begin, new))

    # --- a crash of the controller -----------------------------------------
    before = events()
    os.kill(controller.pid, signal.SIGKILL)
    controller.wait()
    with open(work + "/controller/events.log", "a") as f:
        f.write('{"n": 99999, "time')      # it was writing this just then
    start_controller()
    code, out = vmm("clear", "B")
    time.sleep(2)
    lines = [json.loads(line) for line in
             open(work + "/controller/events.log").read().split("\n")
             if line.endswith("}")]
    numbers = [e["n"] for e in lines]
    check(lines[:len(before)] == before and numbers == sorted(set(numbers)) and
          code == 4 and
          re.search(r"A +online +(was )?sick", vmm("hosts")[1]) and
          ask("begin", "B", vm=B.vms["shop"]["id"], to="A")["ok"] == 0,
          "after a crash, all events and the mark are still there", numbers)

    # --- automatic moves ---------------------------------------------------
    A.deaf = True                          # as if each answer got lost
    n = last()
    code, out = vmm("mode", "auto")
    wait_for(lambda: len(A.orders) >= 3, 20)
    same = {o["order"] for o in A.orders}
    first = A.orders[0]
    A.deaf = False
    wait_for(lambda: len(A.tasks) == 2)
    time.sleep(3)
    check(code == 0 and len(same) == 1 and len(events("move", n)) == 2 and
          len(A.tasks) == 2 and first["to"] in "BC" and first["name"] in A.vms,
          "an order is repeated until the host has it, and only two at once",
          (A.orders, events("move", n)))

    other = {"B": B, "C": C}
    moves = {o["order"]: o for o in A.orders}
    one, two = sorted(moves)
    A.tasks[one] = (3, "the disk is not there")
    time.sleep(3)
    failures = events("failed", n)
    wait_for(lambda: len(events("move", n)) >= 4)
    for _ in range(40):
        for number, (state, _text) in list(A.tasks.items()):
            o = next((o for o in A.orders if o["order"] == number), None)
            if state == 1 and o:
                A.tasks[number] = (2, "done")
                other[o["to"]].vms[o["name"]] = A.vms.pop(o["name"])
        while len(A.tasks) > 4:
            A.tasks.pop(min(A.tasks))
        if not A.vms:
            break
        time.sleep(0.5)
    check(len(failures) == 1 and "the disk is not there" in failures[0]["text"]
          and not A.vms and re.search(r"A +online +(was )?sick", vmm("hosts")[1]),
          "a failed move is tried again, until the sick host is empty",
          (failures, A.vms, vmm("hosts")[1]))

    # --- it stays where it is ----------------------------------------------
    A.disk = 200
    vmm("clear", "A")
    moved = max(events("move", n), key=lambda e: e["n"])
    late = next(h for h in (B, C) if moved["vm"] in h.vms)
    time.sleep(7)                          # until it is clear that they helped
    n = last()
    late.orders.clear()
    late.disk = 80000
    wait_for(lambda: events("marked", n))
    time.sleep(12)
    times = {}
    for e in events("move"):
        times.setdefault(e["vm"], []).append(e["time_ms"])
    gaps = [b - a for t in times.values() for a, b in zip(t, t[1:])]
    late.disk = 200
    check(len(events("marked", n)) == 1 and len(events("move", n)) >= 1 and
          min(gaps, default=0) >= 8000,
          f"a second sick host, but no VM moves twice within 8 s "
          f"(at least {min(gaps, default=0) / 1000:.1f} s)",
          (events(None, n), gaps))

    # --- a noisy neighbour ---------------------------------------------------
    vmm("mode", "advise")
    for h in hosts:
        h.tasks.clear()
        h.orders.clear()
        vmm("clear", h.name)
    wait_for(all_healthy)
    vmm("mode", "auto")
    n = last()
    names = list(late.vms) or list(B.vms)
    host = late if len(late.vms) > 1 else next(h for h in hosts
                                               if len(h.vms) > 1)
    names = list(host.vms)
    host.vms[names[0]].update(kb=900000, requests=9000, run=900)
    host.disk = 9000
    wait_for(lambda: host.orders, 40)
    o = host.orders[0] if host.orders else {}
    check(o.get("name") == names[0] and o.get("to") == "" and
          o.get("percent") == 45 and not events("move", n) and
          not events("marked", n),
          "a noisy VM is limited first", (o, events(None, n)))
    host.disk = 200
    host.vms[names[0]].update(kb=80, requests=20, run=100)

    # --- a host that is gone, and nonsense -----------------------------------
    n = last()
    C.silent = True
    ok = wait_for(lambda: any("offline" in e["text"]
                              for e in events("verdict", n)), 20)
    C.silent = False
    check(ok, "a host that does not answer is reported", events(None, n))
    bad = ["", "H", "X 1\n", A.report()[:-1], A.report() + "V 1\n",
           "H 0 " + "0 " * 11 + "0\n", "H 2 -5 " + "0 " * 10 + "0\n",
           A.report() * 2, "H 2 " + "9" * 5000 + "\n", "V 1 ../x 0\n"]
    n = last()
    answers = [ask("report", "A", address=A.address, report=b) for b in bad]
    strangers = [ask("report", "Z", address="127.0.0.9:1", report=A.report()),
                 ask("report", "A", address="127.0.0.9:1", report=A.report()),
                 ask("mode", name="fast"), ask("why", name="nobody"),
                 ask("clear", name="nobody")]
    old, key = key, "0" * 64
    strangers.append(ask("mode", name="off"))
    key = old
    check(controller.poll() is None and all(answers) and
          all(s["ok"] == 0 for s in strangers) and
          vmm("mode")[1].startswith("auto"),
          "10 wrong reports and 6 wrong requests do no harm",
          (answers, strangers))
    codes = [vmm("mode", "fast")[0], vmm("why")[0], vmm("why", "nobody")[0],
             vmm("clear", "a b")[0], vmm("watch", "--x")[0],
             vmm("watch", "--once")[0]]
    check(codes == [2, 2, 4, 2, 2, 0], "wrong commands are refused", codes)

    # --- the model -----------------------------------------------------------
    supplied = "ml/forest.model"
    if os.path.exists(supplied):
        good = ask("mode")
        text = open(supplied).read()
        with open(work + "/controller/forest.model", "w") as f:
            f.write(text[:len(text) // 2] + "9" + text[len(text) // 2 + 1:])
        n = last()
        os.kill(controller.pid, signal.SIGKILL)
        controller.wait()
        start_controller()
        host = next(h for h in hosts if h.vms)
        wait_for(lambda: len(re.findall("online", vmm("hosts")[1])) == 3)
        time.sleep(3)
        host.disk = 80000
        found = wait_for(lambda: events("verdict", n) or events("marked", n))
        host.disk = 200
        bad = ask("mode")
        check(good.get("model") == 1 and bad.get("model") == 0 and
              len(events("model", n)) == 1 and found,
              "with a damaged model, the rules go on alone",
              (good, bad, events(None, n)))
    total = events()
    shown = vmm("watch", "--once", "--all")[1].strip().split("\n")
    check(len(shown) == len(total), "'vmostafa watch --all' shows all events",
          (len(shown), len(total)))
finally:
    running = False
    if relay:
        relay.kill()
        relay.wait()
    if controller:
        controller.terminate()
        controller.wait()
    if failed and os.path.exists(work + "/log"):
        print(open(work + "/log").read()[-2500:])
    shutil.rmtree(work)
sys.exit(failed)
