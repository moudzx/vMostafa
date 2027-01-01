"""
Something that answers like the service of the lab, for tests/gui.py --image.
It needs no root, so its hosts are only folders: no faults, no networks, no
controller, and orders to these are only written down. The commands that it runs, and their VMs, are real.
"""
import array
import fcntl
import os
import signal
import socket
import subprocess
import threading

HOSTS = ("lab1", "lab2")


class FakeLab:
    """Only in a mount space of our own, where /run and the groups are empty."""

    def __init__(self, folder, program):
        self.folder, self.program, self.disks = folder, program, {}
        self.calls = []                      # what "run" was asked for
        for name in ("disks", "controller", *HOSTS):
            os.makedirs(f"{folder}/{name}", exist_ok=True)
        for name in HOSTS:
            os.makedirs("/sys/fs/cgroup/vmm-lab/" + name, exist_ok=True)
        os.makedirs("/run/vmm-lab", exist_ok=True)
        self.socket = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.socket.bind("/run/vmm-lab/socket")
        self.socket.listen(16)
        threading.Thread(target=self.serve, daemon=True).start()

    def serve(self):
        while True:
            client = self.socket.accept()[0]
            threading.Thread(target=self.answer, args=(client,),
                             daemon=True).start()

    def answer(self, client):
        text, more, _, _ = client.recvmsg(32768, socket.CMSG_SPACE(12))
        if not text:                         # only looked if we are here
            client.close()
            return
        files = array.array("i")
        for _, _, data in more:
            files.frombytes(data)
        try:
            code, reply = self.do(text.decode().split("\0")[:-1], files,
                                  client)
            client.send(bytes([code]) + reply.encode() + b"\0")
        except OSError:
            pass                             # nobody waits for it any more
        finally:
            for fd in files:
                os.close(fd)
            client.close()

    def do(self, words, files, client):
        if words[0] == "status":
            return 0, "Controller: switch\nDisks: " + (
                ", ".join(self.disks) or "none")
        if words[0] == "disk" and len(words) == 3:
            return self.add(words[1], words[2], files[0])
        if words[0] == "disk":
            if words[1] not in self.disks:
                return 3, "there is no such disk"
            os.unlink(f"{self.folder}/disks/{self.disks.pop(words[1])}")
            return 0, ""
        if words[0] in ("clear", "inject"):
            self.calls.append(words)
            return 0, ""
        if words[0] == "down":
            os.unlink("/run/vmm-lab/socket")
            return 0, ""
        if words[0] != "run" or words[1] not in HOSTS:
            return 3, "there is no such host"
        self.calls.append(words[4:])
        if words[5] in ("mode", "clear"):
            return 0, ""
        child = subprocess.Popen(
            [self.program] + words[5:], cwd=words[2], stdin=files[0],
            stdout=files[1], stderr=files[2], start_new_session=True,
            env=dict(PATH=os.environ["PATH"], HOME=self.folder, TERM="dumb",
                     VMM_HOME=f"{self.folder}/{words[1]}"))
        threading.Thread(target=self.follow, args=(client, child),
                         daemon=True).start()
        return child.wait() & 255, ""

    @staticmethod
    def follow(client, child):
        """When whoever asked is gone, the command ends too."""
        try:
            while client.recv(1):
                pass
        except OSError:
            pass
        if child.poll() is None:
            os.killpg(child.pid, signal.SIGHUP)

    def add(self, name, file, fd):
        if name in self.disks:
            return 4, "there is a disk with this name already"
        # The real lab keeps this lock. Here, the VM needs it for the file.
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            fcntl.flock(fd, fcntl.LOCK_UN)
        except BlockingIOError:
            return 4, "a VM uses this file"
        os.symlink(file, f"{self.folder}/disks/{name}")
        self.disks[name] = name
        return 0, ""
