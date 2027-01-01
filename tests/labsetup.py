#!/usr/bin/env python3
"""
The lab, set up in the window.

  tests/labsetup.py         the form and its limits. Starts no lab.
  tests/labsetup.py --apps  real apps, without root: with tests/fakelab.py in the
                            place of the lab. The first form does this too.
  tests/labsetup.py --lab   starts real labs through the window's server. Only
                            tests/labsetup.sh calls this, because it answers
                            the question for the password.
"""
import fcntl
import http.client
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

sys.dont_write_bytecode = True
os.chdir(os.path.dirname(os.path.abspath(__file__)) + "/..")
APPS = "--apps" in sys.argv
if APPS and "--ready" not in sys.argv:
    # /run/small: a disk that is nearly full. And instead of the password
    # window, a program that waits until the "lab" is there. At the end, this is
    # a normal user again, because root would be asked nothing.
    os.execvp("unshare", ["unshare", "-rm", "sh", "-c", """
mount -t tmpfs none /run && mkdir /run/small &&
mount -t tmpfs none /sys/fs/cgroup &&
mount -t tmpfs -o size=1500m none /run/small &&
printf '#!/bin/sh\necho "$*" >/run/asked\n\
while [ ! -S /run/vmm-lab/socket ]; do sleep 0.1; done\n' >/run/ask &&
chmod 755 /run/ask && mount --bind /run/ask /usr/bin/pkexec &&
exec unshare --map-user=%d --map-group=%d "$@"
""" % (os.getuid(), os.getgid()), "sh", sys.executable, sys.argv[0], "--apps",
        "--ready"])
VMM = os.path.abspath(os.environ.get("VMM", "./vmostafa"))
SHOTS = os.environ.get("SHOTS")
SLOW = 6 if os.environ.get("LOOSE") else 1
REAL = "--lab" in sys.argv
work = os.path.abspath(tempfile.mkdtemp(prefix="labsetup.", dir="build"))
env = dict(os.environ, VMM_HOME=work + "/vms")
home = os.environ.get("VMM_LAB_HOME", "")
failed = 0


def check(ok, text, more=""):
    global failed
    print(("PASS  " if ok else "FAIL  ") + text, flush=True)
    if not ok:
        failed = 1
        print("      " + str(more).replace("\n", "\n      ")[-2500:])


def wait_for(what, seconds=20):
    end = time.time() + seconds
    while time.time() < end:
        if what():
            return True
        time.sleep(0.1 if SLOW == 1 else 4)
    return False


class Board:
    def __init__(self):
        self.process = subprocess.Popen([VMM, "dashboard", "--port", "0"],
                                        env=env, text=True,
                                        stdin=subprocess.DEVNULL,
                                        stdout=subprocess.PIPE)
        text = ""
        while "#" not in text:
            text = self.process.stdout.readline()
            if not text:
                raise SystemExit("FAIL  the dashboard does not start")
        self.address = text.strip()
        self.port = int(text.split(":")[2].split("/")[0])
        self.token = self.address.split("#")[1]

    def ask(self, path, body=None):
        c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=60)
        c.request("GET" if body is None else "POST", path,
                  None if body is None else json.dumps(body),
                  {"Authorization": "Bearer " + self.token})
        r = c.getresponse()
        return r.status, json.loads(r.read())

    def state(self):
        return self.ask("/api/state")[1]

    def order(self, seconds=90, **order):
        """The status, and the text of the job when it is done."""
        status, answer = self.ask("/api/do", order)
        if status != 202:
            return status, answer.get("text", answer.get("error"))
        find = lambda: [j for j in self.state()["jobs"]
                        if j["id"] == answer["job"]][0]
        self.steps = set()

        def done():
            job = find()
            self.steps.add(job["text"].split("\n")[-1])
            return not job["running"]
        wait_for(done, seconds * SLOW)
        job = find()
        return (102 if job["running"] else 409 if job["code"] else 200,
                job["text"])


GOOD = dict(hosts="3", cpus="1", mem="1G", controller="outside", vms="1",
            work="mixed", sick="", after="30", mode="auto", **{"for": "0"})
WRONG = [("hosts", v) for v in ("0", "9", "-1", "2.5", "1e3", "", "three", " 3",
                                "99999999999999999999")]
WRONG += [("cpus", v) for v in ("0", "9999", "-2", "0x2", "")]
WRONG += [("mem", v) for v in ("0G", "100M", "9999G", "2", "2T", "-1G", "",
                               "18014398509481985G", "2G --folder /")]
WRONG += [("controller", v) for v in ("lab4", "lab0", "lab9", "switch", "", "all",
                                      "../lab1")]
WRONG += [("vms", v) for v in ("17", "-1", "1,1", "1,1,1,1", "1,,1", "", "16",
                               "1," * 40, "x")]
WRONG += [("work", v) for v in ("", "gpu", "--check", "nginx", "web,cache",
                                "Web", "../web", "web systemd.mask=x")]
WRONG += [("sick", v) for v in (
    "lab4:cpu:mild", "lab9:cpu:mild", "lab1", "lab1:", "lab1:cpu", "lab1:cpu:",
    "lab1:fire:mild", "lab1:cpu:0", "lab1:cpu:101", "lab1:cpu:nan",
    "lab1:cpu:deadly", "lab1:cpu:mild,", ":::", "all:cpu:mild",
    "lab1:cpu:mild," * 40)]
WRONG += [("after", v) for v in ("-1", "3601", "", "soon")]
WRONG += [("for", v) for v in ("1", "-1", "86401", "")]
WRONG += [("mode", v) for v in ("", "maybe", "--check")]


def test_limits(b):
    # A computer with little memory refuses other things first.
    status, a = b.ask("/api/lab", GOOD)
    check(status == 200 and a["error"] == "" and "3 hosts" in a["summary"],
          "a normal plan is possible: " + a["summary"], a)
    odd = []
    for field, value in WRONG:
        plan = dict(GOOD, **{field: value})
        _, a = b.ask("/api/lab", plan)
        status, answer = b.ask("/api/do", dict(plan, op="lab-up"))
        if a["field"] != field or len(a["error"]) < 10 or status != 400 or \
                answer["error"] != a["error"]:
            odd.append((field, value[:40], a, status))
    for plan in ({}, dict(GOOD, hosts=3), dict(GOOD, sick=["lab1"]),
                 {k: v for k, v in GOOD.items() if k != "mode"}):
        if b.ask("/api/do", dict(plan, op="lab-up"))[0] != 400:
            odd.append(plan)
    check(not odd and not b.state()["jobs"], f"{len(WRONG) + 4} impossible "
          "plans are refused, with a reason, before anything starts", odd)
    notes = {}
    for more, word in (
            (dict(hosts="1"), "no VM can move"),
            (dict(hosts="2"), "comparing"),
            (dict(sick="lab2:cpu:mild", vms="1,0,1"), "no VM that could leave"),
            (dict(sick="lab2:cpu:mild", work="disk"), "nothing will move"),
            (dict(sick="lab1:cpu:mild,lab2:cpu:mild"), "Half of the hosts"),
            (dict(sick="lab1:cpu:mild", mode="off"), "only watches"),
            (dict(sick="lab1:cpu:mild", mode="advise"), "only gives advice"),
            (dict(sick="lab1:memory:severe", work="memory"), "has room for it"),
            (dict(sick="lab2:cpu:mild", controller="lab2"), "slow to notice"),
            (dict(sick="lab1:cpu:mild", after="0"), "what is normal")):
        a = b.ask("/api/lab", dict(GOOD, **more))[1]
        notes[word] = any(word in n for n in a["notes"])
    check(all(notes.values()), f"{len(notes)} plans that are possible but not "
          "useful get a warning", notes)
    check(b.ask("/api/do", dict(op="lab-down"))[0] == 400,
          "without a lab, there is nothing to stop")


def test_form(b):
    try:
        from playwright.sync_api import sync_playwright
    except ImportError:
        print("INFO  no Playwright, so no browser has looked at the form")
        return
    chrome = shutil.which("google-chrome") or shutil.which("chromium")
    with sync_playwright() as p:
        try:
            browser = p.chromium.launch(executable_path=chrome,
                                        args=["--no-sandbox"])
        except Exception as e:
            print(f"INFO  no browser: {str(e)[:80]}")
            return
        page = browser.new_page(viewport=dict(width=1180, height=900))
        problems, sent = [], []
        page.on("pageerror", lambda e: problems.append(str(e)))
        page.on("console", lambda m: problems.append(m.text)
                if m.type == "error" else None)
        # The form must not really start a lab here.
        page.route("**/api/do", lambda r: (sent.append(r.request.post_data_json),
                   r.fulfill(status=200, content_type="application/json",
                             body='{"job": 0, "running": 0, "text": ""}')))

        def picture(name):
            if SHOTS:
                os.makedirs(SHOTS, exist_ok=True)
                page.screenshot(path=f"{SHOTS}/{name}.png")

        plan, error = page.locator("#l-plan"), page.locator("#setup .error")
        key = page.keyboard.press
        page.goto(b.address)
        page.locator("#lab-up").focus()
        key("Enter")
        cpus = "1" if os.cpu_count() < 2 else "2"
        page.locator("#l-memory").fill("1")
        ok = wait_for(lambda: "3 hosts" in plan.inner_text())
        picture("setup")
        check(ok and page.locator("#l-rows tr:visible").count() == 3,
              "the form opens with a plan that works", plan.inner_text() +
              error.inner_text())

        kinds = page.locator("#l-work option").evaluate_all(
            "all => all.map(o => o.value)")
        odd = [k for k in kinds if "the work of" in b.ask(
            "/api/lab", dict(GOOD, work=k))[1]["error"]]
        check(len(kinds) == 10 and not odd, "every kind of work in the form "
              "is known", (kinds, odd))

        def typed(where, value, text, field):
            page.locator(where).fill(value)
            return wait_for(lambda: text in error.inner_text() and
                            page.locator(field).get_attribute("aria-invalid")
                            == "true" and page.locator("#setup .go")
                            .is_disabled(), 5)
        ok = [typed("#l-count", "20", "1 to 8 hosts", "#l-count")]
        picture("setup-wrong")
        ok += [typed("#l-count", "", "missing", "#l-count")]
        page.locator("#l-count").fill("3")
        ok += [typed("#l-cpus", "500", "this computer has", "#l-cpus")]
        page.locator("#l-cpus").fill(cpus)
        ok += [typed("#l-memory", "4000", "no more", "#l-memory"),
               typed("#l-memory", "-4", "memory of a host", "#l-memory")]
        page.locator("#l-memory").fill("1")
        ok += [typed('[aria-label="VMs on lab2"]', "40", "0 to 16",
                     '[aria-label="VMs on lab2"]')]
        page.get_by_label("VMs on lab2").fill("1")
        check(all(ok), "unrealistic values are explained while you type, and "
              "cannot be started", ok)

        page.locator("#l-count").fill("4")
        page.locator("#l-memory").fill("0.75")
        rows = page.locator("#l-rows tr:visible").count()
        page.locator("#l-controller").select_option("lab4")
        page.locator("#l-count").fill("3")
        page.wait_for_timeout(300)
        fallen = page.locator("#l-controller").input_value()
        page.locator("#l-controller").select_option("lab3")
        page.get_by_label("VMs on lab1").fill("1")
        page.get_by_label("VMs on lab3").fill("0")
        page.get_by_label("Sickness of lab1").select_option("")
        gone = not page.locator("#l-after").is_visible()
        page.get_by_label("Sickness of lab2").select_option("net-delay")
        page.wait_for_timeout(300)
        page.get_by_label("How sick lab2 is").select_option("medium")
        page.locator("#l-mode").select_option("advise")
        page.locator("#l-for").fill("60")
        ok = wait_for(lambda: "only gives advice" in plan.inner_text())
        picture("setup-own")
        page.locator("#l-for").focus()
        key("Enter")
        # The browser only reports what it sent while it is asked something.
        wait_for(lambda: page.evaluate("1") and sent)
        check(ok and rows == 4 and fallen == "outside" and gone and sent == [dict(
            op="lab-up", hosts="3", cpus=cpus, mem="768M", controller="lab3",
            vms="1,1,0", work="mixed", sick="lab2:net-delay:medium", after="30",
            mode="advise", **{"for": "60"})],
            "every choice of the form arrives", (rows, fallen, gone, sent))
        check(wait_for(lambda: not page.locator("#setup").is_visible()),
              "after the start, the form closes")

        # What a running lab looks like, without one.
        fake = dict(b.state(), kind="lab", places=dict(lab1=[], lab2=[]), lab=(
            "HOST     ADDRESS\nlab1     10.77.0.2     2     5M   healthy "
            "(in 12 s: disk-delay 80 ms)\nlab2     10.77.0.3     2     5M   "
            "cpu 25 % left\nController: lab2\nDisks: none"), cluster=dict(
            list=dict(ok=1, host1="lab1", host1_online=1, host1_health="healthy",
                      host1_address="10.77.0.2:1", host2="lab2", host2_online=1,
                      host2_health="healthy", host2_address="10.77.0.3:1"),
            mode=dict(mode="auto", model=0, halted=0), events=dict(last=0),
            why={}))
        page.route("**/api/state", lambda r: r.fulfill(
            status=200, content_type="application/json", body=json.dumps(fake)))
        ok = wait_for(lambda: page.locator("#lab-down").is_visible())
        text = page.locator("#hosts").inner_text()
        picture("lab")
        check(ok and "In 12 s: disk-delay 80 ms" in text and
              text.count("the controller runs here") == 1 and
              text.count("Made sick") == 1 and "Made sick: cpu 25 % left" in text
              and not page.locator("#lab-up").is_visible(),
              "plans, faults and the controller's place are shown", text)
        sent.clear()
        page.locator("#lab-down").focus()
        key("Enter")
        key("Enter")
        page.wait_for_timeout(300)
        nothing = not sent and not page.locator("#sure").is_visible()
        page.locator("#lab-down").click()
        page.locator("#s-yes").click()
        check(nothing and wait_for(lambda: page.evaluate("1") and sent ==
                                   [dict(op="lab-down")]),
              "stopping the lab asks first", sent)

        page.set_viewport_size(dict(width=390, height=800))
        page.unroute("**/api/state")
        wait_for(lambda: page.locator("#lab-up").is_visible())
        page.locator("#lab-up").click()
        page.wait_for_timeout(400)
        wide = page.evaluate("[document.getElementById('setup').scrollWidth, "
                             "document.documentElement.scrollWidth]")
        picture("setup-phone")
        check(max(wide) <= 390, "the form fits on a phone", wide)
        check(not problems, "the browser reports no errors", problems)
        browser.close()


# ---- Real apps, without a real lab -------------------------------------------

KINDS = ("web", "database", "cache", "web-database")
SERVICES = ("nginx", "postgresql@15-main", "redis-server")


def test_app_limits():
    """Another folder for the program, so that its image can be missing."""
    own = work + "/own"
    image = own + "/guest/out/debian.img"
    os.makedirs(own + "/guest/out")
    shutil.copy(VMM, own)
    def plan(*more, e=dict(env, VMM_LAB_HOME=work + "/none/yet")):
        r = subprocess.run([own + "/vmostafa", "lab", "setup", "--check",
                            "--hosts", "2", "--mem", "1G", "--vms", "1",
                            *more], env=e, text=True, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT)
        return r.returncode, r.stdout
    missing = [plan("--work", w) for w in (*KINDS, "apps")]
    check(all(c == 4 and "make debian" in t for c, t in missing) and
          plan("--work", "disk")[0] == 0,
          "without the image, it says what to do. Other work needs none",
          missing)
    with open(image, "wb") as f:
        f.write(b"x" * (100 << 20))
    code, text = plan("--work", "web")
    check(code == 0 and "copy of Debian" in text and "1.2 GB" in text,
          "the plan says how much space the copies need", text)
    with open(image, "rb") as f:
        fcntl.flock(f, fcntl.LOCK_EX)
        code, text = plan("--work", "web")
    check(code == 4 and "is using this image" in text,
          "an image that a VM uses is refused", text)
    code, text = plan("--work", "web",
                      e=dict(env, VMM_LAB_HOME="/run/small/lab"))
    check(code == 4 and "the disks of 2 VMs need 1.2 GB" in text,
          "too little disk space is refused", text)
    code, text = plan("--work", "web", "--vms", "2")
    check(code == 4 and "2 VMs on lab1 need 1 GB" in text,
          "too little memory on a host is refused", text)
    total = os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES") >> 20
    each = min(total // 8, 2300)
    code, text = plan("--work", "web", "--hosts", "8", "--mem", f"{each}M",
                      "--vms", str((each - 128) // 512))
    if code:
        check("are free now" in text or "more than" in text,
              "too little free memory is refused", text)
    else:
        print("INFO  this computer has too much memory for one test")
    shutil.rmtree(own)


def inside(host, name, command, seconds=20):
    """What a command prints in a VM"""
    c = subprocess.Popen([VMM, "--host", host, "console", name], env=env,
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT)
    os.set_blocking(c.stdout.fileno(), False)
    # A console repeats what was there before, so each mark is a new one.
    mark = str(time.monotonic_ns())
    c.stdin.write(f"\necho be''gin{mark}; {command}; echo en''d{mark}\n"
                  .encode())
    c.stdin.flush()
    text, end = b"", time.time() + seconds
    while b"end" + mark.encode() not in text and time.time() < end:
        text += c.stdout.read() or b""
        time.sleep(0.05)
    c.stdin.close()
    c.wait(10)
    text = re.sub(r"\x1b\[\?2004[hl]|\r", "", text.decode(errors="replace"))
    return text.split("begin" + mark)[-1].split("end" + mark)[0].strip()


CHANGES = ("cd /; su postgres -c \"psql -d demo -qAtc 'select count(*) from "
           "pgbench_history'\"")


def leftovers(at):
    """What belongs to a setup, in the folder of the lab"""
    found = [f for f in os.listdir(at) if f.startswith("demo") and f != "demo"]
    for host in ("lab1", "lab2", "lab3"):
        if os.path.isdir(f"{at}/{host}"):
            found += [f"{host}/{f}" for f in os.listdir(f"{at}/{host}")
                      if f.startswith("demo-")]
    return sorted(found)


def start_fake(folder, *options, kill_at=None):
    """lab setup, with a lab that is none"""
    from fakelab import FakeLab
    for f in ("/run/asked", "/run/vmm-lab/socket"):
        if os.path.exists(f):
            os.unlink(f)
    with open(work + "/output", "w+") as out:
        p = subprocess.Popen([VMM, "lab", "setup", "--hosts", "2", *options],
                             env=env, stdin=subprocess.DEVNULL, stdout=out,
                             stderr=subprocess.STDOUT)
        wait_for(lambda: os.path.exists("/run/asked") or
                 p.poll() is not None)
        lab = FakeLab(folder, VMM)
        if kill_at:
            wait_for(kill_at)
            p.kill()
        code = p.wait(280)
        out.seek(0)
        return lab, code, out.read().split("\r")[-1].strip()


def test_apps():
    debian = os.path.abspath("guest/out/debian.img")
    if not os.path.exists(debian) or not os.path.exists("/usr/bin/pkexec"):
        print("INFO  no guest/out/debian.img, so no app was started")
        return
    at = env["VMM_LAB_HOME"] = work + "/lab"
    os.makedirs(at)
    with open(at + "/demo-2.img", "w") as f:     # not from a setup
        f.write("mine")
    before = os.stat(debian)
    start = time.time()
    lab, code, text = start_fake(at, "--work", "apps", "--vms", "2")
    check(code == 0 and "4 VMs" in text, "4 VMs with 4 kinds of work start, "
          f"and their apps answer after {time.time() - start:.0f} s", text)
    where, seen = {}, {}
    for host in ("lab1", "lab2"):
        for name in sorted(f for f in os.listdir(f"{at}/{host}")
                           if f.startswith("demo-")):
            with open(f"{at}/{host}/{name}/config.json") as f:
                command = json.load(f)["command"]
            kind = command.split("vmm.app=")[1].split()[0]
            where[kind] = host, name
            seen[kind] = inside(host, name, "systemctl is-active " +
                                " ".join(SERVICES)).split("\n")
    a, i = "active", "inactive"
    check(seen == {"web": [a, i, i], "database": [i, a, i],
                   "cache": [i, i, a], "web-database": [a, a, i]},
          "in each of them, only the chosen apps run", (where, seen))
    numbers = lambda: {k: [int(x) for x in inside(
        *where[k], "awk '$3==\"vda\"{print $4; print $8}' /proc/diskstats"
        ).split()] for k in where}
    changes = lambda: int(inside(*where["web-database"], CHANGES))
    first, one = numbers(), changes()
    time.sleep(5)
    last, two = numbers(), changes()
    more = {k: [b - a for a, b in zip(first[k], last[k])] for k in first}
    check(more["web"][0] > 20 and more["web-database"][0] > 20 and
          all(more[k][1] >= 3 for k in
              ("database", "cache", "web-database")) and two - one > 40,
          "all of them use their disk all the time", (more, one, two))
    vmm("--host", "lab2", "run", "--name", "demo-mine", "--no-net", "--mem",
        "64M")
    status = os.stat(debian)
    code = vmm("lab", "down", "--demo")
    check(code.returncode == 0 and leftovers(at) == [
        "demo-2.img", "lab2/demo-mine"] and not lab.disks and
        os.path.getsize(at + "/demo-2.img") == 4,
        "their VMs and disks are deleted, and nothing else",
        (code.stdout, leftovers(at), lab.disks))
    check((before.st_mtime_ns, before.st_size) ==
          (status.st_mtime_ns, status.st_size), "the image has not changed")

    # It is killed in the middle. What is there is still known.
    os.unlink(at + "/demo-2.img")
    lab, code, text = start_fake(
        at, "--work", "web", "--vms", "2", kill_at=lambda: os.path.exists(
            at + "/lab1/demo-1/config.json"))
    some = leftovers(at)
    code = vmm("lab", "down", "--demo")
    check("demo-1.img" in some and code.returncode == 0 and
          leftovers(at) == ["lab2/demo-mine"] and not lab.disks,
          "after a setup that was killed, everything can be deleted too",
          (some, code.stdout, leftovers(at)))
    vmm("lab", "down", "--force")


# ---- Real labs ---------------------------------------------------------------

def vmm(*words):
    return subprocess.run([VMM, *words], text=True, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, env=env,
                          stdin=subprocess.DEVNULL)


def where(state):
    """The place of each VM"""
    return {v["name"]: (p, v["state"]) for p, l in state["places"].items()
            for v in l}


def test_lab(b):
    plan = dict(GOOD, op="lab-up", mem="1G", controller="lab3", vms="2,1,1",
                sick="lab1:disk-delay:severe", after="20")
    if SLOW > 1:                             # it has no time for more
        plan.update(work="disk", vms="2,1,1")
    code, text = b.order(**plan)
    wait_for(lambda: b.state()["kind"] == "lab" and b.state().get("cluster"), 30)
    s = b.state()
    vms = where(s)
    check(code == 200 and "4 VMs" in text and sorted(vms.values()) == [
        ("lab1", "running")] * 2 + [("lab2", "running"), ("lab3", "running")],
        "one click starts 3 hosts and 4 VMs: " + text.split("\n")[-1],
        (code, text, vms))
    # A fast computer does some steps in less time than the page needs to ask.
    check(any(t and "ready" not in t for t in b.steps),
          "the window shows what is going on", b.steps)
    check("Controller: lab3" in s["lab"] and s["cluster"]["mode"]["mode"] ==
          "auto" and "disk-delay 80 ms)" in s["lab"],
          "the controller runs on lab3, and the sickness is planned", s["lab"])
    there = vmm("lab", "exec", "lab3", "sh", "-c",
                "ss -ltnH 2>/dev/null | grep -c 10.77.0.4:7700").stdout.strip()
    check(there == "1", "it really listens there", there)
    code, text = b.order(**plan)
    check(code == 400 and "running already" in text, "a second lab is refused",
          text)

    # The VM that works with the disk has to leave, and nobody else.
    first = min((n for n, (h, _) in vms.items() if h == "lab1"),
                key=lambda n: int(n.split("-")[1]))
    start = time.time()
    left = wait_for(lambda: where(b.state()).get(first, ("lab1",))[0] !=
                    "lab1", 120 * SLOW)
    s = b.state()
    check(left, f"lab1 got sick by itself, and {first} left it after "
          f"{time.time() - start:.0f} s", (where(s), s["lab"],
          s["cluster"]["why"].get("lab1"), s["cluster"]["events"]))

    code, text = b.order(op="create", name="demo-mine", place="lab2",
                         memory="128M", cpu=50, no_net=1)
    ok = code == 200
    code, text = b.order(op="lab-down")
    gone = not any(os.path.exists(f"{home}/{h}/{n}") for n in vms
                   for h in ("lab1", "lab2", "lab3"))
    check(ok and code == 200 and b.state()["kind"] == "alone" and gone and
          os.path.exists(home + "/lab2/demo-mine/config.json") and
          not os.path.exists(home + "/demo-work.img"),
          "the lab is stopped, its VMs are deleted, and my own one is kept",
          (code, text, gone))

    # A lab with four hosts dies, and the next one is smaller.
    code, text = b.order(**dict(plan, hosts="4", mem="512M", vms="1,1,1,1",
                                work="cpu", sick="", controller="outside"))
    ok = code == 200
    s = b.state()
    text += str(where(s))
    subprocess.run([VMM, "lab", "down", "--force"], stdout=subprocess.DEVNULL)
    old = [n for n in ("lab1", "lab4") if any(
        f.startswith("demo-") for f in os.listdir(f"{home}/{n}"))]
    code, more = b.order(**dict(plan, hosts="2", mem="512M", vms="1", work="cpu",
                                sick="", controller="outside"))
    wait_for(lambda: b.state()["kind"] == "lab" and b.state().get("cluster"), 30)
    s = b.state()
    known = [v for k, v in s["cluster"]["list"].items()
             if k.startswith("vm") and k[2:].isdigit()]
    check(ok and old == ["lab1", "lab4"] and code == 200 and
          len(known) == 3 and "demo-mine" in known and not any(
              f.startswith("demo-") for f in os.listdir(home + "/lab4")),
          "after a lab that ended suddenly, a smaller one starts clean",
          (old, code, text, more, known))
    b.order(op="lab-down")

    # Somebody closes the password window.
    env["NO_PASSWORD"] = "1"
    b.process.terminate()
    b.process.wait(10)
    globals()["board"] = b = Board()
    code, text = b.order(**plan)
    check(code == 409 and "password window was closed" in text and
          b.state()["kind"] == "alone", "without the password, nothing starts",
          (code, text))
    del env["NO_PASSWORD"]


class Visitor:
    """Somebody who loads the page of a VM twice per second"""
    def __init__(self, address):
        self.seen, self.going = [], True
        self.url = f"http://{address}/demo.html"
        self.thread = threading.Thread(target=self.visit, daemon=True)
        self.thread.start()

    def visit(self):
        while self.going:
            start = time.time()
            r = vmm("lab", "exec", "switch", "curl", "-s", "-m", "3", "-o",
                    "/dev/null", "-w", "%{http_code} %{time_total}", self.url)
            words = r.stdout.split()
            self.seen.append((start, words[:1] == ["200"],
                              float(words[1]) if len(words) == 2 else 9))
            time.sleep(0.5)

    def end(self):
        self.going = False
        self.thread.join(10)

    def worst(self, start, end):
        return max((t for at, _, t in self.seen if start <= at < end),
                   default=-1)


def apps_lab(b, **more):
    start = time.time()
    code, text = b.order(seconds=280, **dict(
        GOOD, op="lab-up", cpus="2", mem="2G", **dict(
            dict(sick="lab1:disk-delay:severe", after="20"), **more)))
    wait_for(lambda: b.state()["kind"] == "lab" and b.state().get("cluster"),
             30)
    return code, text, time.time() - start


def test_real_apps(b):
    """Web and database in one VM. The disk of lab1 gets slow."""
    code, text, took = apps_lab(b, work="web-database", vms="1,1,1")
    names = where(b.state())
    check(code == 200 and len(names) == 3, f"3 VMs with Nginx and PostgreSQL "
          f"are ready after {took:.0f} s", (code, text))
    if code != 200:
        b.order(op="lab-down")
        return
    name = next(n for n, (h, _) in names.items() if h == "lab1")
    address = re.search(r'"address": "([0-9.]+)', vmm(
        "--host", "lab1", "show", name, "--json").stdout).group(1)
    visitor = Visitor(address)
    sql = CHANGES.replace("count(*) from pgbench_history",
                          "pg_postmaster_start_time()")
    began, before = inside("lab1", name, sql), inside("lab1", name, CHANGES)
    times = {}

    def look():
        s, now = b.state(), time.time()
        hosts = s.get("cluster", {}).get("list", {})
        health = next((hosts.get(k + "_health", "") for k, v in hosts.items()
                       if v == "lab1" and re.fullmatch(r"host\d", k)), "")
        if "disk-delay 80 ms" in s["lab"] and "in " not in s["lab"].split(
                "lab1 ")[1].split("\n")[0]:
            times.setdefault("slow", now)
        if health == "sick":
            times.setdefault("sick", now)
        # While it moves, both hosts know it, but it still runs on lab1.
        here = [h for h, vms in s["places"].items() for v in vms
                if v["name"] == name and v["state"] == "running"]
        if here and "lab1" not in here:
            times.setdefault("moved", now)
        return "moved" in times
    left = wait_for(look, 120)
    s = b.state()
    check(left and "sick" in times, "lab1 is called sick, and the VM moves",
          (times, s["lab"], s["cluster"]))
    if left:
        now = where(b.state())[name][0]
        time.sleep(5)
        middle = inside(now, name, CHANGES)
        time.sleep(5)
        after = inside(now, name, CHANGES)
        same = inside(now, name, sql)
        visitor.end()
        slow, moved = times["slow"], times["moved"]
        good = [ok for at, ok, _ in visitor.seen if at > moved + 1]
        check(len(good) > 5 and all(good), f"on {now}, Nginx answers "
              f"({len(good)} of {len(good)} times)", visitor.seen)
        check(same == began and int(after) - int(middle) > 50 and
              int(middle) > int(before), "PostgreSQL goes on, without a "
              f"restart ({before}, {middle}, {after} changes)",
              (began, same))
        bad = sum(not ok for _, ok, _ in visitor.seen)
        print(f"INFO  after the disk of lab1 got slow: sick "
              f"{times['sick'] - slow:.1f} s, on {now} {moved - slow:.1f} s")
        print("INFO  the slowest page: healthy "
              f"{visitor.worst(0, slow) * 1000:.0f} ms, sick "
              f"{visitor.worst(slow, moved) * 1000:.0f} ms, after the move "
              f"{visitor.worst(moved + 1, 1e12) * 1000:.0f} ms. "
              f"Without an answer: {bad} of {len(visitor.seen)}")
        for line in vmm("--host", "lab1", "watch", "--once").stdout.split(
                "\n")[-12:]:
            print("      " + line)
    visitor.end()
    code, text = b.order(op="lab-down")
    check(code == 200 and leftovers(home) == [], "nothing of them is left",
          (text, leftovers(home)))


def test_app_faults(b):
    """What real apps feel. The warnings of the form depend on it."""
    for fault in ("disk-stall", "net-delay", "packet-loss", "cpu", "memory"):
        code, text, _ = apps_lab(b, work="apps", vms="2,1,1", after="15",
                                 sick=f"lab1:{fault}:severe")
        on = {n for n, (h, _) in where(b.state()).items() if h == "lab1"}
        start = time.time()
        gone = lambda: any(where(b.state()).get(n, ("lab1",))[0] != "lab1"
                           for n in on)
        left = code == 200 and wait_for(gone, 60)
        text = (f"{fault}: a VM with a real app left lab1 after "
                f"{time.time() - start - 15:.0f} s of sickness")
        if fault in ("cpu", "memory"):       # the form warns about these
            print("INFO  " + (text if left else
                              f"{fault}: no VM with a real app left lab1"))
        else:
            check(left, text, (b.state()["lab"], b.state().get("cluster")))
        code, text = b.order(op="lab-down")
        if code != 200 or leftovers(home):
            check(False, "stopping the lab", (text, leftovers(home)))


def test_faults(b):
    """Each sickness that the form offers must really drive a VM away."""
    swap = next(int(l.split()[1]) for l in open("/proc/meminfo")
                if l.startswith("SwapFree"))
    for fault, kind in (("disk-stall", "disk"), ("packet-loss", "disk"),
                        ("net-delay", "disk"), ("cpu", "cpu"),
                        ("memory", "memory")):
        if SLOW > 1 and fault not in ("net-delay", "cpu"):
            continue
        if fault == "memory" and swap < 512 * 1024:
            print("INFO  no swap space, so the memory fault was not tested")
            continue
        code, text = b.order(op="lab-up", hosts="3", cpus="1", mem="2G" if
                             fault == "memory" else "1G",
                             controller="outside", vms="1", work=kind,
                             sick=f"lab1:{fault}:severe", after="20", mode="auto",
                             **{"for": "0"})
        wait_for(lambda: b.state()["kind"] == "lab" and
                 b.state().get("cluster"), 30)
        name = next((n for n, (h, _) in where(b.state()).items()
                     if h == "lab1"), "?")
        start = time.time()
        left = wait_for(lambda: where(b.state()).get(name, ("lab1",))[0] !=
                        "lab1", 100 * SLOW)
        s = b.state()
        check(code == 200 and left, f"{fault}: {name} left lab1 after "
              f"{time.time() - start - 20:.0f} s of sickness",
              (text, where(s), s["lab"], s["cluster"]["why"].get("lab1"),
               s["cluster"]["events"]))
        code, text = b.order(op="lab-down")
        if code != 200:
            check(False, "stopping the lab", text)


board = Board()
try:
    if REAL and SLOW > 1:                    # as in tests/m9.sh
        os.makedirs(home + "/controller", exist_ok=True)
        with open(home + "/controller/limits.json", "w") as f:
            f.write('{"stay_s": 1, "settle_s": 10, "wait_pm": 600, '
                    '"net_us": 6000, "disk_us": 20000, "stall_us": 700000}')
    if APPS:
        test_app_limits()
        test_apps()
    elif REAL:
        test_real_apps(board)
        if os.environ.get("ONLY") != "apps":
            test_app_faults(board)
            test_faults(board)
            test_lab(board)
    else:
        test_limits(board)
        test_form(board)
finally:
    if APPS and os.path.exists(work + "/lab"):     # after an error
        for h in ("lab1", "lab2"):
            for n in os.listdir(f"{work}/lab/{h}"):
                vmm("--host", h, "stop", n, "--force")
    board.process.send_signal(signal.SIGTERM)
    board.process.wait(10)
    shutil.rmtree(work)
if not REAL and not APPS and subprocess.run([sys.executable, sys.argv[0],
                                             "--apps"]).returncode:
    failed = 1
if not failed:
    print("All tests of the lab setup passed.")
sys.exit(failed)
