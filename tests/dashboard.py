#!/usr/bin/env python3
"""
Milestone 11: the dashboard, with the real controller and three invented hosts.
Strangers must get nothing, and nobody can write HTML into the page. If
Playwright and Chrome are there, a real browser follows the story of a sick
host, and uses the page with the keyboard only. SHOTS=FOLDER keeps pictures.
"""
import http.client
import json
import os
import random
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

os.chdir(os.path.dirname(os.path.abspath(__file__)) + "/..")
VMM = os.path.abspath(os.environ.get("VMM", "./vmostafa"))
work = os.path.abspath(tempfile.mkdtemp(prefix="m11.", dir="build"))
port = 21000 + os.getpid() % 9000
relay_port = port + 18002                   # it speaks TLS for us
relay = None
web = port + 9001
env = dict(os.environ, VMM_CONTROLLER_HOME=work + "/controller",
           VMM_HOME=work + "/home")
failed = 0


def check(ok, text, more=""):
    global failed
    print(("PASS  " if ok else "FAIL  ") + text, flush=True)
    if not ok:
        failed = 1
        print("      " + str(more).replace("\n", "\n      ")[-1500:])


def ask(op, host="x", **fields):
    q = dict(key=key, op=op, host=host, vm=0, migration=0, number=0, avoid=0,
             name="", to="", address="")
    q.update(fields)
    with socket.create_connection(("127.0.0.1", relay_port), 3) as s:
        s.sendall((json.dumps(q) + "\n").encode())
        return json.loads(s.makefile().readline())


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


def wait_for(what, seconds=15):
    end = time.time() + seconds
    while time.time() < end:
        if what():
            return True
        time.sleep(0.05)
    return False


# ---- Invented hosts ---------------------------------------------------------

class Host:
    def __init__(self, name, number, vms):
        self.name, self.address = name, f"127.0.0.{number}:7000"
        self.disk, self.silent, self.vms, self.tasks = 210, False, vms, {}

    def tick(self):
        r = random.uniform
        ask("hello", self.name, address=self.address)
        lines = [f"H 4 {int(r(150, 260))} 50 0 0 8192 {int(r(5200, 5400))} "
                 f"{int(self.disk * r(.8, 1.3))} {self.disk * 2} "
                 f"{int(r(90, 140))} 0 100 0"]
        for name, number in self.vms.items():
            lines.append(f"V {number} {name} 0 512 0 {int(r(60, 240))} 2 0 900 "
                         f"{int(r(20, 60))} 320 {self.disk} {self.disk * 2} "
                         "90 40 0 0 0 0 4 900")
        lines += [f"O {n} {s} {t}" for n, (s, t) in self.tasks.items()]
        a = ask("report", self.name, address=self.address,
                report="\n".join(lines) + "\n")
        if a.get("order"):
            self.tasks.setdefault(a["order"], (3, "<img src=x onerror=hurt()>"))


hosts = [Host("alpha", 2, {"web": 0, "db": 0}), Host("beta", 3, {"mail": 0}),
         Host("gamma", 4, {"shop": 0, "wiki": 0})]
running = True


def run_hosts():
    while running:
        end = time.time() + 1
        for h in hosts:
            try:
                if not h.silent:
                    h.tick()
            except (OSError, ValueError):
                pass
        time.sleep(max(0, end - time.time()))


# ---- Requests ---------------------------------------------------------------

def get(path, method="GET", token=None, host=None, body=None):
    c = http.client.HTTPConnection("127.0.0.1", web, timeout=10)
    headers = {"Host": host or f"127.0.0.1:{web}"}
    if token is not None:
        headers["Authorization"] = "Bearer " + token
    c.request(method, path, body, headers)
    r = c.getresponse()
    return r.status, r.read().decode(), r


def raw(data):
    with socket.create_connection(("127.0.0.1", web), 5) as s:
        s.settimeout(6)
        try:
            s.sendall(data)
            return s.recv(100)
        except OSError:
            return b""


def test_requests():
    status, page, r = get("/")
    check(status == 200 and "<title>vMostafa</title>" in page and
          token not in page and "frame-ancestors 'none'" in
          r.getheader("Content-Security-Policy"), "the page is there")
    check(not re.search(r"""(src|href)=["']?http|innerHTML|url\(""", page),
          "it loads nothing from elsewhere, and never builds HTML from text")
    status, text, _ = get("/api/state", token=token)
    state = json.loads(text).get("cluster", {})
    check(status == 200 and state["list"]["host3"] == "gamma" and
          "line1" in state["why"]["alpha"] and state["mode"]["mode"] ==
          "advise" and key not in text,
          "whoever knows the token sees everything, but not the key", text)
    order = json.dumps(dict(op="mode", name="auto"))
    wrong = [get("/api/state")[0], get("/api/state", token="")[0],
             get("/api/state", token="0" * 32)[0],
             get("/api/state", token=token[:-1])[0],
             get("/api/state", token=token + "0")[0],
             get("/api/do", "POST", body=order)[0],
             get("/api/do", "POST", token="x", body=order)[0]]
    check(wrong == [401] * 7 and ask("mode")["mode"] == "advise",
          "without the token, nobody sees or changes anything", wrong)
    wrong = [get("/", host="evil.example")[0],
             get("/api/state", token=token, host=f"evil.example:{web}")[0],
             get("/api/state", token=token, host="127.0.0.1")[0]]
    check(wrong == [403] * 3, "nobody gets in through another name", wrong)
    wrong = [get("/api/do", "POST", token=token, body=b)[0] for b in
             ("", "{}", "[]", '{"op": "run", "name": "web"}',
              '{"op": "mode", "name": "a b"}', '{"op": "mode"}',
              '{"op": "transfer", "name": "web"}', "x" * 3000)]
    wrong += [get("/api/do", token=token)[0], get("/../key", token=token)[0],
              get("/api/state", "POST", token=token, body="")[0]]
    check(wrong[:8] == [400] * 8 and wrong[8:] == [404] * 3,
          "orders that it does not know are refused", wrong)
    check(get("/api/do", "POST", token=token, body='{"op": "clear", "name": '
              '"alpha"}')[0] == 409, "why something is refused gets through")
    r = random.Random(7)
    for i in range(300):
        n = r.choice([1, 20, 200, 9000])
        data = bytes(r.randrange(256) for _ in range(n))
        if i % 3:
            data = r.choice([b"GET / HTTP/1.1\r\n", b"POST /api/do HTTP/1.1\r\n"
                             b"Content-Length: 99999999999\r\n",
                             b"GET /" + b"a" * 9000]) + data + b"\r\n\r\n"
        with socket.create_connection(("127.0.0.1", web), 5) as s:
            try:
                s.sendall(data)
            except OSError:
                pass
    slow = [socket.create_connection(("127.0.0.1", web), 5) for _ in range(16)]
    for s in slow:
        s.sendall(b"GET / HT")
    start = time.time()
    status = get("/")[0]
    waited = time.time() - start
    for s in slow:
        s.close()
    check(status == 200 and waited < 5 and board.poll() is None,
          f"300 broken requests and 16 slow clients do not stop it "
          f"({waited:.1f} s)", status)
    address = subprocess.run(["ss", "-tlnH", f"sport = :{web}"],
                             stdout=subprocess.PIPE, text=True).stdout
    check(not address or f"127.0.0.1:{web}" in address,
          "it listens on this computer only", address)


# ---- A real browser ---------------------------------------------------------

def test_browser():
    try:
        from playwright.sync_api import sync_playwright
    except ImportError:
        print("INFO  no Playwright, so no browser has looked at the page")
        return
    chrome = shutil.which("google-chrome") or shutil.which("chromium")
    shots = os.environ.get("SHOTS")
    with sync_playwright() as p:
        try:
            browser = p.chromium.launch(executable_path=chrome,
                                        args=["--no-sandbox"])
        except Exception as e:               # there is none
            print(f"INFO  no browser: {str(e)[:80]}")
            return
        page = browser.new_page(viewport=dict(width=1280, height=900))
        problems = []
        page.on("pageerror", lambda e: problems.append(str(e)))
        page.on("console", lambda m: problems.append(m.text)
                if m.type == "error" else None)
        title = lambda: page.locator("h1").inner_text()

        def picture(name, **more):
            if shots:
                os.makedirs(shots, exist_ok=True)
                page.screenshot(path=f"{shots}/{name}.png", full_page=True,
                                **more)

        page.goto(f"http://127.0.0.1:{web}/#{token}")
        ok = wait_for(lambda: page.locator(".host").count() == 3)
        check(ok and title() == "All 3 hosts are healthy" and
              token not in page.url and page.locator("#hosts tbody tr").count() == 5,
              "a browser shows all hosts and VMs", (title(), page.url))
        time.sleep(100 if shots else 2)      # so that the lines are long
        picture("healthy")

        # Only with the keyboard: choose "Move VMs"
        page.keyboard.press("Tab")
        page.keyboard.press("ArrowRight")
        ok = wait_for(lambda: ask("mode")["mode"] == "auto", 5)
        check(ok, "the keyboard alone can change the mode", ask("mode"))

        n = ask("events", number=-1)["last"]
        hosts[0].disk = 82000
        wait_for(lambda: "event1" in ask("events", number=n), 20)
        start = time.time()
        ok = wait_for(lambda: title() == "alpha is sick" and
                      "a small read from its disk takes" in
                      page.locator(".host.bad .why").inner_text(), 10)
        delay = time.time() - start
        check(ok and delay < 2, f"a sick host is shown within 2 s, with the "
              f"reason ({delay:.1f} s)", title())
        picture("sick")
        ok = wait_for(lambda: "<img src=x" in
                      page.locator("#events").inner_text(), 20)
        check(ok and page.locator("img").count() == 0,
              "text from a host stays text", page.locator("#events").inner_text())
        page.emulate_media(color_scheme="dark")
        picture("sick-dark")
        page.emulate_media(color_scheme="light")
        page.set_viewport_size(dict(width=390, height=844))
        time.sleep(0.3)
        wide = page.evaluate("document.documentElement.scrollWidth")
        check(wide <= 390, "it fits on a phone", wide)
        picture("phone")
        page.set_viewport_size(dict(width=1280, height=900))

        hosts[0].disk = 210
        time.sleep(6)
        for _ in range(40):
            page.keyboard.press("Tab")
            if page.evaluate("document.activeElement.textContent") == \
                    "It is healthy again":
                break
        page.keyboard.press("Enter")
        ok = wait_for(lambda: title() == "All 3 hosts are healthy", 15)
        check(ok, "the keyboard alone can clear the mark", title())

        hosts[1].silent = True
        ok = wait_for(lambda: title() == "beta is offline", 15)
        hosts[1].silent = False
        check(ok, "a host that is gone is shown", title())
        check(not problems, "the browser reports no errors", problems)
        controller.terminate()
        ok = wait_for(lambda: title() == "No connection" and "controller" in
                      page.locator("#notice").inner_text(), 15)
        check(ok, "without the controller, it says so", title())
        browser.close()


controller = board = None
try:
    os.makedirs(work + "/controller")
    os.makedirs(work + "/home")
    log = open(work + "/log", "w")
    controller = subprocess.Popen(
        [VMM, "controller", "run", "--listen", f"127.0.0.1:{port}"], env=env,
        stdout=log, stderr=log)
    wait_for(lambda: os.path.exists(work + "/controller/key"))
    time.sleep(0.5)
    key = open(work + "/controller/key").read().strip()
    start_relay()
    with open(work + "/home/host.json", "w") as f:
        json.dump(dict(name="x", controller=f"127.0.0.1:{port}", key=key,
                       listen="127.0.0.1", most_mb=0), f)
    for h in hosts:
        ask("hello", h.name, address=h.address)
        for vm in h.vms:
            h.vms[vm] = ask("register", h.name, name=vm)["vm"]
    threading.Thread(target=run_hosts, daemon=True).start()
    board = subprocess.Popen([VMM, "dashboard", "--port", str(web)], env=env,
                             stdout=subprocess.PIPE, stderr=log, text=True)
    text = ""
    while "#" not in text:
        text = board.stdout.readline()
        if not text:
            raise SystemExit("FAIL  the dashboard does not start")
    token = text.strip().split("#")[1]
    time.sleep(3)
    test_requests()
    test_browser()
finally:
    running = False
    for process in (board, controller, relay):
        if process:
            process.terminate()
            process.wait()
    if failed:
        print(open(work + "/log").read()[-2500:])
    shutil.rmtree(work)
if not failed:
    print("All dashboard tests passed.")
sys.exit(failed)
