# Milestone 10: How slow is a VM?

**Goal:** from outside, nobody sees how long the users of a VM have to wait. Can
a model learn to estimate it? And does it find sick hosts better than the
[rules of milestone 9](m9-rules.md)?

**The answer:** it estimates the slowness of a VM much better than the rules, for
apps that it knows. It does **not** find sick hosts better. So the rules still
decide, and the model only tells you how much each VM suffers.

## What you see

```bash
./vmm why lab1
```

The column `SLOWDOWN` says how many times slower than normal the app in this VM
is, such as `3.2x`. A `-` means that the model has never seen anything like
this VM, and does not guess. The dashboard shows it, too.

## What it learned from

Six VMs ran in the fault lab, two each with Redis, Nginx and PostgreSQL. A
client asked them all the time, at fixed moments, and measured the real response
times. In each of 165 runs:

1. Everything is healthy for 12 seconds, with a new random load for each VM.
2. Something happens for 20 seconds: one of six faults on one host, or a load
   peak, a mistake in an app, a noisy neighbour, a problem of all hosts, or
   nothing at all.
3. The slowdown is the 95th percentile of the response times then, divided by
   the one before, with exactly the same load.

This gave 6.4 million response times and 21,736 examples: what the hosts
measured in one second, and how slow the VM really was.

The model is a random forest: 100 decision trees, at most 8 questions deep. It
sees 35 signals of the VM, its host and the other hosts. It never sees the name
of the app or host, or what was wrong. The program needs no library for it:
`detect/model.c` walks the trees in less than 10 microseconds.

## Results

Everything below comes from 33 runs that the model had never seen. The data was
split by whole runs, because two seconds of the same run are almost the same and
would give the answer away. All methods got the same recorded measurements,
through the real code.

**Is this VM slow (1.5 times or more), in this second?**

| Method | Right when it says "slow" | Slow ones found | F1 | Typical error of the number |
|---|---|---|---|---|
| Rules (milestone 9) | 79% | 50% | 0.61 | They give no number |
| Simple weighted sum | 53% | 86% | 0.65 | 2.85 times |
| **The model** | 79% | 87% | **0.83** | 1.34 times |

**Is this host sick, in this run?**

| Method | Found | Missed | False | F1 | Half of them within |
|---|---|---|---|---|---|
| Fixed limits | 10 | 2 | 7 | 0.69 | 4.5 s |
| Only comparing hosts | 11 | 1 | 0 | 0.96 | 4.6 s |
| **Rules (milestone 9)** | 11 | 1 | 0 | 0.96 | 5.6 s |
| Rules with the model | 11 | 1 | 0 | 0.96 | 5.6 s |

The model changed nothing at all here. A sick host shows itself through its own
signals, and for those, a comparison is enough. The one that all three missed was
2% lost packets. The design document said before: if the model does not win, the
simpler method stays the default. So it does.

12 harmful faults are few. One more or less changes the numbers by 0.04, so
nobody can say from this which of the last three methods is best.

**Apps that it has never seen.** Trained on two apps, tested on the third:

| Unknown app | F1 | Typical error |
|---|---|---|
| Nginx | 0.81 | 1.53 times |
| Redis | 0.57 | 2.13 times |
| PostgreSQL | 0.30 | 6.12 times |

So for an app that is very different, **do not trust the number.** PostgreSQL
waits for its disk after every change, and nothing in the other two is like
that.

**Goals of the design document:**

| Test | Goal | Result |
|---|---|---|
| T5.1 The same data a week later | Within 10% | Not done |
| T5.2 Known apps | F1 0.85, error 20% | **Missed** for VMs: 0.83 and 34%. Hosts: 0.96 |
| T5.3 Unknown apps | 0.70 on average, none below 0.55 | **Missed**: 0.56 on average, PostgreSQL 0.30 |
| T5.4 Unknown faults | 0.65 on average | Reached for hosts, 0.93 to 1.00, but the rules alone do that. Memory could not be tested. |
| T5.5 Better than the others | F1 0.05 higher | **Missed**: the same |
| T5.6 C and Python | The same within 0.000001, 100 µs | Reached: 3 × 10⁻¹⁵, 8 µs |
| T5.7 Do people understand the verdicts? | 10 people | Not done |

Other than planned, there were 3 apps instead of 5, 2 strengths instead of 3,
and 165 short runs instead of 2,400 long ones.

### Faults that hurt nobody

39 of the 100 faults slowed no app down. Redis writes to its disk only once per
second, in the background, so a slow disk does not matter to it. Taking half of
the processors away did not matter either, because there was enough left. The
same holds for all 15 memory faults: the apps did not need the memory that was
gone. So **the model knows nothing about too little memory.**

The rules called the host sick in 14 of these 39 cases. That is not wrong: its
disk really was sick. But nobody would have noticed yet.

## Use it to decide anyway

In `limits.json`, in the folder of the controller:

| Setting | Meaning |
|---|---|
| `"use_model": 0` | No model |
| `"use_model": 1` | It only informs (default) |
| `"use_model": 2` | A VM also counts as slow if the model says so |
| `"slow_pm": 1500` | From which slowdown on: 1.5 times |
| `"mild_pm": 500` | With `use_model` 2: a signal of the host counts from half of its limit on, if the model says that its VMs are slow |

If the file of the model is missing, damaged or made for another version, `vmm`
says so and goes on without it.

## Your own model

The model has only seen one laptop. For other computers and apps, train your own:

```bash
make debian                       # once
make model-data                   # 2 hours, asks for your password
pip install numpy scikit-learn
make build/replay build/modeltest
python3 ml/train.py build/ml
cp build/ml/forest.model ~/.local/share/vmm-controller/
```

`ml/collect.py` says which apps run and what happens to them. `ml/load.c` is the
client.

## Tests

`make test` checks 1,000 estimates against those of scikit-learn (100,000 when
the model is trained), 300 damaged model files, invented situations in which
the model helps to decide, and the controller with a damaged model.

## Problems found on the way

**The disk of the laptop was the limit.** At first, Redis saved each change at
once. That was as much as the SSD could do, so each small hiccup made Redis 20
times slower on a healthy host. Now it saves once per second, as it normally
does.

**Too little to do.** The apps needed only 6% of a processor, and nobody missed
the processors that a fault took away. Now some requests need real work.

**A disk that is cut off.** After a sudden stop, PostgreSQL found an empty file
with the number of its old process, and refused to start.

## Limits of this milestone

- It knows three apps, one computer and six VMs.
- Short runs of 20 seconds. How a VM behaves over hours, it has not seen.
- The numbers say how it did in these 33 runs. In another lab, they would be a
  little different.
