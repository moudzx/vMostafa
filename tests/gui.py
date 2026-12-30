#!/usr/bin/env python3
"""
Milestone 11b: managing VMs in the dashboard, with real VMs.

  tests/gui.py          the VMs of this computer, without cluster and lab. A lab
                        that is running is hidden from this test.
  tests/gui.py --lab    hosts of the lab that is running now. It must be empty.
  tests/gui.py --net    the button for the network, in a network of its own, and
                        with a program in the place of the password window. The
                        first form does this too.

If Playwright and Chrome are there, a real browser does the same with the
keyboard only. SHOTS=FOLDER keeps pictures.
"""
import http.client
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

os.chdir(os.path.dirname(os.path.abspath(__file__)) + "/..")
LAB = "--lab" in sys.argv
if not LAB and "--inside" not in sys.argv and os.path.exists("/run/vmm-lab"):
    os.execvp("unshare", ["unshare", "-rm", "sh", "-c",
                          'mount -t tmpfs none /run/vmm-lab && exec "$@"', "sh",
                          sys.executable, sys.argv[0], "--inside"])
NET = "--net" in sys.argv
if NET and "--ready" not in sys.argv:
    # Nothing in here reaches the real network, or the real password window.
    os.execvp("unshare", ["unshare", "-rnm", "sh", "-c",
                          'mount -t tmpfs none /run && ip link set lo up && '
                          'exec "$@"', "sh", sys.executable, sys.argv[0],
                          "--net", "--ready"])
VMM = os.path.abspath(os.environ.get("VMM", "./vmostafa"))
SHOTS = os.environ.get("SHOTS")
work = os.path.abspath(tempfile.mkdtemp(prefix="gui.", dir="build"))
env = dict(os.environ, VMM_HOME=work + "/vms")
PLACE = "lab1" if LAB else ""
failed = 0


def check(ok, text, more=""):
    global failed
    print(("PASS  " if ok else "FAIL  ") + text, flush=True)
    if not ok:
        failed = 1
        print("      " + str(more).replace("\n", "\n      ")[-1500:])


def wait_for(what, seconds=20):
    end = time.time() + seconds
    while time.time() < end:
        if what():
            return True
        time.sleep(0.05)
    return False


class Board:
    def __init__(self):
        self.process = subprocess.Popen(
            [VMM, "dashboard", "--port", "0"], env=env, text=True,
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
        c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=30)
        if body is not None and not isinstance(body, (str, bytes)):
            body = json.dumps(body)
        c.request("GET" if body is None else "POST", path, body,
                  {"Authorization": "Bearer " + self.token})
        r = c.getresponse()
        return r.status, r.read(), r.headers

    def state(self):
        return json.loads(self.ask("/api/state")[1])

    def order(self, **order):
        """The status, and the text of the job when it is done."""
        status, text, _ = self.ask("/api/do", order)
        answer = json.loads(text)
        if status != 202:
            return status, answer.get("text", answer.get("error"))
        job = None

        def done():
            nonlocal job
            job = [j for j in self.state()["jobs"] if j["id"] == answer["job"]]
            return not job or not job[0]["running"]
        wait_for(done, 60)
        return 409 if job[0]["code"] else 200, job[0]["text"]

    def vm(self, name, place=PLACE):
        s = self.state()
        vms = s["places"].get(place, []) if place else s["here"]
        return next((v for v in vms if v["name"] == name), None)

    def end(self):
        self.process.terminate()
        return self.process.wait(10)


class Console:
    def __init__(self, board, name):
        self.board, self.next, self.text = board, "0", b""
        self.ended = False
        self.id = json.loads(board.ask("/api/console", dict(
            place=PLACE, name=name))[1])["console"]

    def read(self):
        _, data, head = self.board.ask(f"/api/console/{self.id}/{self.next}")
        self.next, self.text = head["X-Next"], self.text + data
        self.ended = head["X-Ended"] == "1"

    def until(self, text, seconds=20):
        end = time.time() + seconds
        while text not in self.text and not self.ended and time.time() < end:
            self.read()
        return text in self.text

    def type(self, text):
        return self.board.ask(f"/api/console/{self.id}", text)[0]

    def close(self):
        return self.board.ask(f"/api/console/{self.id}/end", "")[0]


def files():
    return sorted(os.path.join(a, f) for a, _, c in os.walk(work) for f in c
                  if f != ".lock")


# ---- Orders -----------------------------------------------------------------

def test_hostile(b):
    good = dict(op="create", name="x", place=PLACE, memory="64M", cpu=50)
    secret = work + "/secret"
    with open(secret, "w") as f:
        f.write("do not touch")
    os.symlink(secret, work + "/folder.txt")
    before = files()
    wrong = [dict(good, **more) for more in (
        dict(name="../x"), dict(name="-x"), dict(name="a b"), dict(name=""),
        dict(name="x" * 33), dict(name="$(id)"), dict(name=7),
        dict(place="lab99"), dict(place="switch"), dict(place="../lab1"),
        dict(memory="64"), dict(memory="1T"), dict(memory="--console"),
        dict(cpu=0), dict(cpu=101), dict(new_disk="0G"), dict(new_disk="9"),
        dict(new_disk="64M", disk="/x.img"), dict(disk=secret),
        dict(disk="--kernel"), dict(disk="../x.img"), dict(disk="/dev/sda"),
        dict(disk="/etc/passwd"), dict(disk="/no\n/such.img"))]
    wrong += [dict(op=op, name="../x", place=PLACE) for op in
              ("start", "stop", "kill", "pause", "resume", "delete", "limit",
               "cancel", "migrate", "snapshot", "restore")]
    wrong += [dict(op="snapshot", name="x", place=PLACE, snapshot=s)
              for s in ("", "../x", "/tmp/x", "a/b", ".x")]
    wrong += [dict(op="forget", snapshot=s) for s in ("", "../../secret", "-")]
    wrong += [dict(op="inject", name=n, fault=f, strength=s) for n, f, s in (
        ("all", "cpu", "mild"), ("switch", "cpu", "mild"),
        ("lab1", "--for", "mild"), ("lab1", "cpu", "99"))]
    wrong += [dict(op="lab", name="down"), dict(op="run", name="x"),
              dict(op="host", name="stop"), dict(op="fault", name="x"),
              dict(op="network", name="up"), dict(op="network-force")]
    result = [b.ask("/api/do", w)[0] for w in wrong]
    odd = [w for w, r in zip(wrong, result) if r != 400]
    # "-" may be the name of nothing, but it is never an option.
    check(not odd and files() == before and not b.state()["jobs"],
          f"{len(wrong)} hostile orders are refused before anything starts",
          odd)
    wrong = [b.ask(p, d)[0] for p, d in (
        ("/api/console/1/0", None), ("/api/console/99999999999/0", None),
        ("/api/console/x", "a"), ("/api/console/1/../2", None),
        ("/api/console/7/end", ""), ("/api/console", "{}"),
        ("/api/console", '{"name": "nosuch", "place": "/"}'))]
    check(set(wrong) <= {400, 404, 409}, "wrong consoles are refused", wrong)
    c = http.client.HTTPConnection("127.0.0.1", b.port)
    c.request("GET", "/api/console/1/0")
    check(c.getresponse().status == 401, "consoles need the token too")


def test_orders(b):
    s = b.state()
    check(s["kind"] == ("lab" if LAB else "alone") and s["here"] == [] and
          s["snapshots"] == [], "an empty computer is shown", s)
    code, text = b.order(op="create", name="gui1", place=PLACE, memory="256M",
                         cpu=100, new_disk="64M", no_net=0 if LAB else 1)
    vm = b.vm("gui1")
    check(code == 200 and vm["state"] == "running" and len(vm["disks"]) == 1,
          "a VM with a new disk is created", (code, text, vm))
    code, text = b.order(op="create", name="gui1", place=PLACE, memory="256M",
                         cpu=100, new_disk="64M")
    check(code == 409 and "exist" in text and b.vm("gui1")["state"] ==
          "running", "the same name again is refused, with a reason", text)

    c = Console(b, "gui1")
    ok = c.until(b"/ #")
    c.type("echo $((6*7))x; echo 'keep' > /disk/a; sync\n")
    ok = ok and c.until(b"42x\r\n")
    check(ok, "the console works in both directions", c.text[-300:])
    second = Console(b, "gui1")
    second.until(b"nothing, so wait for the end", 5)
    check(second.ended and b"another console is open" in second.text,
          "a second console is told why it gets nothing",
          second.text)
    second.close()
    c.type("i=0; while [ $i -lt 9000 ]; do echo 1234567890 line $i; "
           "i=$((i+1)); done; echo all-''done\n")
    start = time.time()
    ok = c.until(b"all-done\r\n", 30)
    check(ok, f"much output does not stop it ({time.time() - start:.1f} s)",
          c.text[-200:])
    c.type("echo '<img src=x onerror=hurt()>'\n")
    c.close()
    ok = wait_for(lambda: Console(b, "gui1").until(b"hurt()", 3), 6)
    check(ok, "after closing, it can be opened again")

    codes = [b.order(op="pause", name="gui1", place=PLACE)[0],
             b.vm("gui1")["state"],
             b.order(op="resume", name="gui1", place=PLACE)[0],
             b.order(op="limit", name="gui1", place=PLACE, cpu=60)[0],
             b.vm("gui1")["state"], b.vm("gui1")["cpu_limit"]]
    check(codes == [200, "paused", 200, 200, "running", 60],
          "pause, continue and the CPU limit", codes)

    if LAB:
        test_lab(b)
    code, text = b.order(op="snapshot", name="gui1", place=PLACE,
                         snapshot="gui-snap" + str(os.getpid()))
    snapshot = b.state()["snapshots"]
    check(code == 200 and len(snapshot) == 1 and snapshot[0]["bytes"] > 1e6,
          "a snapshot is saved, and listed", (text, snapshot))
    name = snapshot[0]["name"]
    code, text = b.order(op="restore", snapshot=name, name="gui2", no_net=1,
                         place=PLACE)
    check(code == 200 and b.vm("gui2")["state"] == "running",
          "it can be continued as another VM", text)
    code, text = b.order(op="delete", name="gui2", place=PLACE)
    check(code == 409 and b.vm("gui2"), "a VM that runs is not deleted", text)

    b.end()                                  # the window is closed
    globals()["board"] = b = Board()
    check(b.vm("gui1")["state"] == "running" and
          b.vm("gui2")["state"] == "running",
          "VMs go on when the dashboard ends")
    code, text = b.order(op="stop", name="gui1", place=PLACE)
    ok = code == 200 and b.vm("gui1")["state"] == "stopped"
    code, _ = b.order(op="kill", name="gui2", place=PLACE)
    check(ok and code == 200 and b.vm("gui2")["state"] != "running",
          "stop, and turning off by force", text)
    code, text = b.order(op="start", name="gui1", place=PLACE)
    c = Console(b, "gui1")
    c.until(b"/ #")
    c.type("cat /disk/a\n")
    check(code == 200 and c.until(b"keep\r\n"),
          "it starts again, and its disk was kept", c.text[-200:])
    c.close()
    b.order(op="kill", name="gui1", place=PLACE)
    disk = b.vm("gui1")["disks"][0]["file"]
    codes = [b.order(op="delete", name="gui2", place=PLACE)[0],
             b.order(op="delete", name="gui1", place=PLACE, disks=1)[0],
             b.order(op="forget", snapshot=name)[0]]
    s = b.state()
    check(codes == [200] * 3 and s["snapshots"] == [] and not b.vm("gui1") and
          not b.vm("gui2") and not os.path.exists(disk) and
          (not LAB or "gui1" not in s["lab"]),
          "VMs, disks and snapshots can be deleted", (codes, s))


def test_lab(b):
    code, text = b.order(op="migrate", name="gui1", place="lab1", to="lab2")
    check(code == 200 and "gui1" in text and b.vm("gui1", "lab2") and
          not b.vm("gui1", "lab1"), "a VM moves to another host", text)
    # A busy VM needs some rounds, so that there is progress to see.
    code, text = b.order(op="limit", name="gui1", place="lab2", cpu=100)
    b.ask("/api/do", dict(op="inject", name="lab2", fault="net-delay",
                          strength="severe", seconds=60))
    ok = "net-delay 50 ms" in b.state()["lab"]
    start = time.time()
    b.state()
    took = time.time() - start
    check(ok and took < 3, f"a host is made sick, and the page still answers "
          f"({took:.2f} s)", b.state()["lab"])
    seen = set()
    b.ask("/api/do", dict(op="migrate", name="gui1", place="lab2", to="lab1"))
    end = time.time() + 40
    while time.time() < end:
        job = [j for j in b.state()["jobs"] if j["op"] == "migrate"][-1]
        if not job["running"]:
            break
        seen.add(job["text"])
        time.sleep(0.05)
    check(job["code"] == 0 and any("MB left" in t for t in seen),
          "a slow move shows its progress", (job, seen))
    b.ask("/api/do", dict(op="inject", name="lab1", fault="net-delay",
                          strength="severe", seconds=60))
    b.ask("/api/do", dict(op="migrate", name="gui1", place="lab1", to="lab2"))
    codes = [b.order(op="cancel", name="gui1", place="lab1")[0]]
    wait_for(lambda: not any(j["running"] for j in b.state()["jobs"]))
    job = [j for j in b.state()["jobs"] if j["op"] == "migrate"][-1]
    b.order(op="heal", name="lab1")
    check(codes == [200] and job["code"] != 0 and
          b.vm("gui1", "lab1")["state"] == "running" and
          not b.vm("gui1", "lab2"), "a move can be stopped, and the VM stays",
          (codes, job))
    code, _ = b.order(op="heal", name="lab2")
    check(code == 200 and "net-delay" not in b.state()["lab"],
          "and healed again")


def test_cluster():
    """Two hosts on this computer. The dashboard belongs to the first one."""
    port = 21000 + os.getpid() % 9000
    a = dict(env, VMM_HOME=work + "/a", VMM_CONTROLLER_HOME=work + "/c")
    b = dict(a, VMM_HOME=work + "/b")
    run = lambda e, *words: subprocess.run([VMM, *words], env=e, text=True,
                                           stdout=subprocess.PIPE,
                                           stderr=subprocess.STDOUT)
    where = f"127.0.0.1:{port}"
    old, x = env["VMM_HOME"], None
    try:
        text = run(a, "controller", "start", "--listen", where).stdout
        for e, name in ((a, "A"), (b, "B")):
            text += run(e, "host", "start", "--name", name, "--controller",
                        where).stdout
        env["VMM_HOME"] = a["VMM_HOME"]
        x = Board()
        s = x.state()
        check(s["kind"] == "cluster" and s["name"] == "A" and "cluster" in s,
              "in a cluster, all hosts are shown", (text, s))
        code, text = x.order(op="create", name="gui3", memory="256M", cpu=100,
                             no_net=1)
        ok = code == 200 and x.vm("gui3", "")["state"] == "running"
        code, more = x.order(op="migrate", name="gui3", to="B")
        gone = wait_for(lambda: not x.vm("gui3", ""), 5)
        there = "gui3" in run(b, "list").stdout
        check(ok and code == 200 and gone and there,
              "a VM of this host moves to another one", (text, more))
        code, text = x.order(op="stop", name="gui3")
        check(code == 409 and "running" in run(b, "list").stdout,
              "VMs of the other host cannot be managed from here", text)
        run(a, "controller", "stop")
        s = x.state()
        check("problem" in s and s["here"] == [], "without the controller, it "
              "says so, and still shows the VMs of this computer", s)
    finally:
        env["VMM_HOME"] = old
        if x:
            x.end()
        for e in (a, b):
            run(e, "stop", "gui3", "--force")
            run(e, "host", "stop")
        run(a, "controller", "stop")


# ---- A real browser ---------------------------------------------------------

def test_browser(b):
    try:
        from playwright.sync_api import sync_playwright
    except ImportError:
        print("INFO  no Playwright, so no browser has looked at the page")
        return
    chrome = shutil.which("google-chrome") or shutil.which("chromium")
    with sync_playwright() as p:
        try:
            browser = p.chromium.launch(executable_path=chrome,
                                        args=["--no-sandbox"])
        except Exception as e:               # there is none
            print(f"INFO  no browser: {str(e)[:80]}")
            return
        page = browser.new_page(viewport=dict(width=1180, height=820))
        problems = []
        page.on("pageerror", lambda e: problems.append(str(e)))
        page.on("console", lambda m: problems.append(m.text)
                if m.type == "error" else None)
        key = page.keyboard.press
        focus = lambda: page.evaluate(
            "document.activeElement.ariaLabel || document.activeElement."
            "textContent.trim() || document.activeElement.id")

        def tab_to(text, most=60):
            for _ in range(most):
                if focus() == text:
                    return True
                key("Tab")
            return False

        def picture(name, **more):
            if SHOTS:
                os.makedirs(SHOTS, exist_ok=True)
                page.screenshot(path=f"{SHOTS}/{name}.png", **more)

        page.goto(b.address)
        wait_for(lambda: page.locator("#new").is_visible())
        ok = tab_to("New VM")
        key("Enter")
        page.keyboard.type("web")
        shown = page.locator("#create .field:visible").count()
        check(shown == (6 if LAB else 5), "only fields that matter are shown",
              shown)
        picture("create")
        if not LAB:
            page.locator("#c-net").uncheck()
        page.locator("#c-name").focus()
        key("Enter")
        ok = ok and wait_for(lambda: page.locator(
            "tbody tr", has_text="running").count() == 1)
        check(ok, "a VM is created with the keyboard alone",
              page.locator("body").inner_text())
        time.sleep(2)
        ok = tab_to("Console web")
        key("Enter")
        screen = page.locator("#screen")
        ok = ok and wait_for(lambda: "/ #" in screen.inner_text())
        page.keyboard.type("echo $((40+2)) '<img src=x onerror=hurt()>'")
        key("Enter")
        ok = ok and wait_for(lambda: "42 <img src=x" in screen.inner_text())
        check(ok and page.locator("img").count() == 0,
              "the console takes keys, and text from the VM stays text",
              screen.inner_text())
        page.keyboard.type("vi /tmp/a")
        key("Enter")
        wait_for(lambda: "/tmp/a" in screen.inner_text().split("\n")[-1])
        page.keyboard.type("iline one")
        key("Enter")
        page.keyboard.type("line 2")
        key("Escape")
        page.keyboard.type(":wq")
        key("Enter")
        page.keyboard.type("clear; cat /tmp/a; ls /")
        key("Enter")
        ok = wait_for(lambda: "line one\nline 2\n" in
                      screen.inner_text().replace("\n\n", "\n"), 8)
        check(ok, "an editor works in it, with Escape", screen.inner_text())
        picture("console")
        key("Control+a")
        key("d")
        check(not page.locator("#console").is_visible() and
              wait_for(lambda: b.vm("web")["state"] == "running"),
              "Ctrl-A, then D leaves it, and the VM goes on")

        ok = tab_to("web")
        key("Enter")
        wait_for(lambda: page.locator("#vm").is_visible())
        picture("vm")
        ok = ok and tab_to("Pause")
        key("Enter")
        ok = ok and wait_for(lambda: b.vm("web")["state"] == "paused")
        ok = ok and wait_for(lambda: page.locator(
            "#vm-buttons >> text=Continue").is_visible()) and tab_to("Continue")
        key("Enter")
        ok = ok and wait_for(lambda: b.vm("web")["state"] == "running")
        check(ok, "pause and continue with the keyboard", focus())
        ok = tab_to("Save")
        key("Enter")
        ok = ok and wait_for(lambda: page.locator(
            "#snapshots tr").count() == 1)
        check(ok, "a snapshot appears on the page")
        if LAB:
            page.locator("#vm-move").select_option("lab3")
            tab_to("Move")
            key("Enter")
            ok = wait_for(lambda: b.vm("web", "lab3"))
            check(ok, "it moves to the host that was chosen")
            wait_for(lambda: page.get_by_label("VMs of lab3").get_by_text(
                "web", exact=True).is_visible())
            page.get_by_label("VMs of lab3").get_by_text(
                "web", exact=True).click()
        ok = tab_to("Stop")
        key("Enter")
        ok = ok and wait_for(lambda: page.locator(
            "#vm-buttons >> text=Delete").is_visible(), 40)
        ok = ok and tab_to("Delete")
        key("Enter")
        ok = ok and focus() == "Cancel"
        picture("delete")
        key("Enter")
        place = "lab3" if LAB else ""
        time.sleep(0.5)
        check(ok and b.vm("web", place), "deleting asks first, and Enter "
              "alone does not do it", focus())
        tab_to("Delete")
        key("Enter")
        key("Tab")
        key("Enter")
        ok = wait_for(lambda: not b.vm("web", place))
        check(ok, "then it is deleted", b.vm("web", place))
        ok = wait_for(lambda: not page.locator("#vm").is_visible())
        page.get_by_label("Delete the snapshot").click()
        page.locator("#s-yes").click()
        check(ok and wait_for(lambda: not b.state()["snapshots"]),
              "the snapshot too")
        wide = {}
        page.set_viewport_size(dict(width=390, height=800))
        for name in ("create", "vm", "console", "restore", "fault"):
            page.evaluate(f"document.getElementById('{name}').showModal()")
            wide[name] = page.evaluate(
                f"[document.getElementById('{name}').scrollWidth, "
                "document.documentElement.scrollWidth]")
            picture("phone-" + name)
            page.evaluate(f"document.getElementById('{name}').close()")
        check(all(max(w) <= 390 for w in wide.values()),
              "all dialogs fit on a phone", wide)
        check(not problems, "the browser reports no errors", problems)
        browser.close()


def test_network(b):
    """What pkexec does here: "close", "refuse", or the command itself."""
    if not os.path.exists("/usr/bin/pkexec"):
        print("INFO  no pkexec, so the network button was not tested")
        return
    ask, how, asked = work + "/ask", work + "/how", work + "/asked"
    with open(ask, "w") as f:
        f.write(f"""#!/bin/sh
echo "$*" >>{asked}
sleep 2                     # as slow as a person, or nearly
echo "Error executing command as another user" >{how}.said
case $(cat {how}) in
close) cat {how}.said >&2; exit 126 ;;
refuse) cat {how}.said >&2; exit 127 ;;
esac
PKEXEC_UID=0 exec "$@"
""")
    os.chmod(ask, 0o755)
    subprocess.run(["mount", "--bind", ask, "/usr/bin/pkexec"], check=True)

    def answer(text):
        with open(how, "w") as f:
            f.write(text)

    def times():
        return len(open(asked).readlines()) if os.path.exists(asked) else 0

    code, text = b.order(op="network-down")
    check(b.state()["network"] == 0 and code == 400 and "off already" in text,
          "a network that is off cannot be turned off", (code, text))
    result = []
    for word in ("close", "refuse"):
        answer(word)
        result.append(b.order(op="network-up"))
    check([c for c, _ in result] == [409, 409] and
          "window was closed" in result[0][1] and
          "no permission" in result[1][1] and
          not any("Error" in t or "\n" in t for _, t in result) and
          b.state()["network"] == 0,
          "without the password, nothing happens, and it says why", result)
    answer("yes")
    first = json.loads(b.ask("/api/do", dict(op="network-up"))[1])
    code, text = b.order(op="network-up")
    check(code == 400 and "going on" in text, "a second click is refused",
          (code, text))
    wait_for(lambda: b.state()["network"])
    wait_for(lambda: not b.state()["jobs"][-1]["running"])
    job = [j for j in b.state()["jobs"] if j["id"] == first["job"]][0]
    check(b.state()["network"] == 1 and job["code"] == 0 and
          job["text"].startswith("The network is up"),
          "the network is turned on", job)
    with open(asked) as f:
        words = f.read().split("\n")[-2]
    check(words == VMM + " network up", "only this command gets root rights",
          words)
    code, text = b.order(op="create", name="gui1", place="", memory="64M",
                         cpu=100)
    before = times()
    down = b.order(op="network-down")
    check(code == 200 and b.vm("gui1")["address"] and down[0] == 409 and
          "using the network" in down[1] and times() == before and
          b.state()["network"] == 1,
          "while a VM uses it, it stays on, and nobody is asked for a password",
          (code, text, down))
    b.order(op="kill", name="gui1", place="")
    code, text = b.order(op="network-down")
    check(code == 200 and b.state()["network"] == 0 and
          text == "The network is down", "then it is turned off", (code, text))


board = Board()
try:
    if NET:
        test_network(board)
        raise SystemExit(failed)
    if LAB and (board.state()["kind"] != "lab" or
                any(board.state()["places"].values())):
        raise SystemExit("INFO  there is no lab, or it is in use")
    test_hostile(board)
    test_orders(board)
    if not LAB:
        test_cluster()
    test_browser(board)
    check(board.end() == 0, "the dashboard ends cleanly")
finally:
    if board.process.poll() is None:
        board.process.kill()
    for name in ("gui1", "gui2", "web"):
        for host in ("lab1", "lab2", "lab3") if LAB else ("",):
            at = [VMM] + (["--host", host] if host else [])
            for words in (["stop", name, "--force"], ["delete", name, "--yes"]):
                subprocess.run(at + words, env=env, stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL)
    shutil.rmtree(work)
if not LAB and subprocess.run([sys.executable, sys.argv[0],
                               "--net"]).returncode:
    failed = 1
if not failed:
    print("All tests of the GUI passed.")
sys.exit(failed)
