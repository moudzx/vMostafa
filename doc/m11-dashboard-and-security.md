# Milestone 11: Dashboard and security

**Goal:** see at a glance which host is sick and why, and make sure that nobody
else can listen, interfere, or break out of a VM and do much harm.

## The dashboard

```bash
./vmm dashboard                # prints an address. Open it in a browser
```

![The dashboard, with a sick host](images/dashboard.png)

(With three invented hosts, from the test.)

It answers four questions: Is everything healthy? Which host is sick? Why does
`vmm` think so? What is it doing about it? It is updated once per second.

- It can change what happens to sick hosts (`vmm mode`) and take away the mark
  of a host (`vmm clear`). In v0.5, it could do nothing else. Since
  [milestone 11b](m11b-gui.md), it can also manage VMs.
- Everything works with the keyboard alone. Each state has a word and a shape,
  not only a colour. It fits on a phone, and follows the dark mode of the
  computer.
- If only a lab is running, it shows the lab. The hosts of the lab have a
  network of their own, which no browser can reach. In v0.5, `vmm` opened the
  port outside, and handed it to a program inside. Now it runs outside, and
  only its questions run inside.

From another computer, use SSH:

```bash
ssh -L 7780:127.0.0.1:7780 COMPUTER      # then open the address here
```

### Who may look

It listens on this computer only. But other users of this computer, and every
web page in the same browser, can reach that too. So:

| Danger | What stops it |
|---|---|
| Another user opens the address | A random token, new after each start. It is in the part of the address that browsers never send. |
| A web page sends orders to it | Each request needs the token in a header, and other pages do not know it |
| A web page pretends to be this address (DNS rebinding) | Only `127.0.0.1` and `localhost` are accepted as names |
| A host or a VM sends text that contains HTML | The page never builds HTML from text |
| The page loads something from elsewhere | It forbids that to the browser. Everything is in one file, inside the program. |

## Connections between hosts

Everything between hosts is encrypted now with TLS 1.3 from OpenSSL: questions
to the controller, measurements, and VMs that move. There is no way to turn it
off, so nobody can forget to turn it on.

There are no certificates. All hosts of a cluster know the same secret key, as
before. TLS uses it so that both sides prove that they know it, without sending
it (`psk_dhe_ke`). Each connection gets fresh keys, so a recording stays secret
even if the key is stolen later.

This differs from the design document, which wanted a certificate for each host.
The key was there already, and works without any new step for the user. The
price: **a host of the cluster could pretend to be another one.** Whoever takes
over one host has the key of the whole cluster.

A program that moves a VM still uses a normal socket. A thread, or on the other
side a small process, carries the data between it and the encrypted connection.
So the code of milestone 7 did not have to change.

**Not compatible:** hosts with an older version cannot talk to this one. Update
all of them together.

## The VM process

If a guest finds a mistake in the hypervisor, it can perhaps run its own code in
its VM process. Then this is what it can do:

- It never had root rights. If root himself starts a VM, it gives up his rights
  before the guest runs.
- It cannot start any program, and it can never get new rights
  (`no_new_privs`).
- It has a list of system calls. Everything else fails. For what only an
  attacker would try, such as starting a program, looking into other processes
  or typing into the terminal of the user, the kernel ends it at once.
- It can use IP and local connections only, no raw packets.

The list is in `core/sandbox.c`.

## Tests

```bash
make test
```

| Test | What it checks |
|---|---|
| `tests/secure.c` | What is on the wire, a changed bit, a wrong key, no encryption, somebody who says nothing, and a gigabyte in both directions |
| `tests/sandbox.c` | 11 things that must not work, and the normal work, which must |
| `tests/dashboard.py` | The real controller with three invented hosts: strangers, wrong names, wrong orders, 300 broken requests, slow clients. With Playwright and Chrome, a real browser follows the story of a sick host, using only the keyboard. |
| All earlier tests | They use the encrypted connections and the limited VM process |

### Results

| Machine | CPU | Result | Date |
|---|---|---|---|
| Laptop | 13th Gen Intel Core i7-13620H | All tests of all milestones passed | 28 December 2026 |
| Emulated machine (QEMU) | AMD EPYC model | See below | 28 December 2026 |

On the laptop, encryption and the list of system calls broke nothing:

| What | Before, v0.4 | Now |
|---|---|---|
| Pause of a VM with 512 MB that changes 125 MB/s, half of 30 moves | 113.3 ms | 114.3 ms |
| The same, 95% of them | 119.5 ms | 120.2 ms |

- 1.9 GB per second go through an encrypted connection, and a new one takes
  1.2 ms. Both are measured inside one computer.
- 96 failures at 12 points of a move never led to two running copies. 18 VMs
  were lost together with their host.
- All six severe faults were recognised, half of them within 5.1 seconds, and
  the VMs left by themselves.
- For 11 minutes, 17 faults hit the hosts at random, while VMs moved 12 times by
  hand and 14 times by themselves. Afterwards, every VM ran exactly once, and no
  data was wrong.
- Each VM needs 0.45 MB more memory, because OpenSSL is loaded (measured on the
  build machine).
- In a real browser, a sick host was on the page 0.4 to 0.9 seconds after the
  controller had written it down. This ran on the build machine only, because
  the laptop has no Playwright.

**In the emulated machine,** the last two parts of the migration test failed,
because the guest crashed after it had arrived. The hypervisor of v0.3.1 has
crashed in the same way there, see [milestone 9](m9-rules.md). On the laptop,
this has never happened.

## Limits of this milestone

- One key for the whole cluster, see above.
- **The VM process can still open every file that your user can open.** So a
  guest that breaks out could read your files. It cannot start a program with
  them, but it could send them somewhere. A real server should run VMs as a user
  of their own.
- `io_uring` does not look at the list of system calls. It can only do what is
  allowed anyway: use files and sockets.
- Disks and snapshots are not encrypted.
- Nobody outside the project has looked for mistakes in the security.
