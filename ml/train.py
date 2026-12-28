#!/usr/bin/env python3
"""
Trains the model with the data of collect.py, and compares it with simpler
methods. It needs numpy and scikit-learn. vmm itself needs neither.

    train.py DATA_FOLDER [OUTPUT_FOLDER]

Rules that keep the result honest:
  - The data is split by whole runs. Neighbouring seconds are nearly the same,
    and would give the answer away.
  - The limits are chosen with the validation runs. The test runs are used once.
  - The model never sees the name of an app or a host, or the kind of fault.
  - All methods get the same recorded reports, through the real C code.
"""
import json
import os
import subprocess
import sys

import numpy as np
from sklearn.ensemble import RandomForestRegressor
from sklearn.linear_model import Ridge

ROOT = os.path.dirname(os.path.abspath(__file__)) + "/.."
REPLAY = ROOT + "/build/replay"
SLOW = 1.5
MOST = 6.0                                   # 64 times slower is enough
SICK = 2                                     # as in detect.h
MILD = [1000, 700, 500, 350]


# ---- Reading ---------------------------------------------------------------

def replay(reports, *words):
    out = subprocess.run([REPLAY, reports, *words], check=True, text=True,
                         stdout=subprocess.PIPE).stdout
    return [line.split() for line in out.splitlines()]


def slowdown(v):
    return v["faulty"][2] / v["healthy"][2] if v["healthy"][2] else None


def read_runs(folder):
    runs = [json.loads(line) for line in open(folder + "/runs.jsonl")
            if line.endswith("}\n")]
    # If a VM still suffered from the last run, its "healthy" time is wrong.
    # Compare it with other runs in which it had to compute as well, or not.
    usual = {}
    for vm in runs[0]["vms"]:
        for works in (False, True):
            times = [r["vms"][vm]["healthy"][2] for r in runs
                     if r["vms"][vm]["healthy"][0] and
                     (r["work"][vm] > 0) == works]
            usual[vm, works] = np.median(times) if len(times) >= 8 else 1e9
    dropped = 0
    for r in runs:
        r["label"] = {}
        for vm, v in r["vms"].items():
            answers, errors, p95 = v["healthy"]
            if (answers < 50 or errors > answers * 0.02 or
                    p95 > 4 * usual[vm, r["work"][vm] > 0]):
                dropped += 1
                continue
            # A higher load on purpose is not a slow VM ... but if it has to
            # wait because of that, it really is slower.
            r["label"][vm] = slowdown(v)
    print(f"{len(runs)} runs, {dropped} of {len(runs) * len(runs[0]['vms'])} VMs left "
          "out, because they were not healthy before")
    return runs


class Samples:
    def __init__(self, folder, runs):
        rows, labels, run, vm, rules = [], [], [], [], []
        for session in sorted({r["session"] for r in runs}):
            mine = [r for r in runs if r["session"] == session]
            for w in replay(f"{folder}/reports-{session}.log", "--signals"):
                if w[0] != "S":
                    continue
                t, name = int(w[1]), w[3]
                for r in mine:
                    if name not in r["label"]:
                        continue
                    if r["healthy_ms"][0] + 3000 < t <= r["healthy_ms"][1]:
                        label = 1
                    elif r["fault_ms"][1] < t <= r["fault_ms"][2]:
                        label = r["label"][name]
                    else:
                        continue
                    rows.append([float(x) for x in w[6:]])
                    rules.append(3.0 if w[5] == "1" else 0.0)
                    labels.append(min(MOST, max(0, np.log2(label or 1))))
                    run.append(r["run"])
                    vm.append(name)
        self.x, self.y = np.array(rows), np.array(labels)
        self.run, self.vm = np.array(run), np.array(vm)
        self.rules = np.array(rules)         # slow or not, without a number

    def of(self, runs):
        return np.isin(self.run, [r["run"] for r in runs])


# ---- Models ----------------------------------------------------------------

def write_model(path, names, low, high, kind, trees, body):
    text = f"vmm-model 1 {kind} {len(names)} {trees}\n"
    for name, a, b in zip(names, low, high):
        text += f"signal {name} {a:.17g} {b:.17g}\n"
    text += body
    total = 14695981039346656037
    for byte in text.encode():
        total = ((total ^ byte) * 1099511628211) % 2 ** 64
    with open(path, "w") as f:
        f.write(text + f"checksum {total}\n")


def train_forest(path, names, x, y):
    forest = RandomForestRegressor(n_estimators=100, max_depth=8,
                                   min_samples_leaf=15, max_features=0.4,
                                   random_state=1, n_jobs=-1).fit(x, y)
    body = ""
    for e in forest.estimators_:
        t = e.tree_
        body += f"tree {t.node_count}\n"
        for i in range(t.node_count):
            if t.children_left[i] < 0:
                body += f"-1 {t.value[i][0][0]:.17g} 0 0\n"
            else:
                body += (f"{t.feature[i]} {t.threshold[i]:.17g} "
                         f"{t.children_left[i]} {t.children_right[i]}\n")
    write_model(path, names, x.min(0), x.max(0), "forest",
                len(forest.estimators_), body)
    return forest


def train_linear(path, names, x, y):
    middle, spread = x.mean(0), x.std(0) + 1e-9
    m = Ridge(alpha=10).fit((x - middle) / spread, y)
    body = "".join(f"weight {w:.17g} {c:.17g}\n"
                   for w, c in zip(m.coef_ / spread, middle))
    write_model(path, names, x.min(0), x.max(0), "linear", 0,
                body + f"base {m.intercept_:.17g}\n")
    return lambda z: m.predict((z - middle) / spread)


# ---- Scores ----------------------------------------------------------------

def score_vms(estimate, y, number=True):
    """How good is the estimate for one second of one VM?"""
    slow, says = y >= np.log2(SLOW), estimate >= np.log2(SLOW)
    hit = np.sum(slow & says)
    precision, recall = hit / max(1, says.sum()), hit / max(1, slow.sum())
    return dict(precision=precision, recall=recall,
                f1=2 * precision * recall / max(1e-9, precision + recall),
                error=float(2 ** np.median(np.abs(estimate - y)[slow]))
                if slow.any() and number else 1e9)


def is_harmful(r):
    """The host is sick if a fault really made one of its VMs slow."""
    if r["kind"] != "fault":
        return False
    return any(s is not None and s >= SLOW for vm, s in r["label"].items()
               if r["vms"][vm]["host"] == r["host"])


def score_hosts(folder, runs, method, *words):
    """One answer for each host in each run: does it call the host sick?"""
    hits = misses = wrong = quiet = 0
    times, missed, false = [], [], []
    for session in sorted({r["session"] for r in runs}):
        verdicts = {}
        for w in replay(f"{folder}/reports-{session}.log", *words):
            if w[0] == "V":
                says = {"verdict": int(w[3]) == SICK, "threshold": w[5] == "1",
                        "peers": w[6] == "1"}[method]
                verdicts.setdefault(w[2], []).append((int(w[1]), says))
        for r in runs:
            if r["session"] != session:
                continue
            for host, list_ in verdicts.items():
                start = r["fault_ms"][0]
                sick = [t for t, s in list_ if s and
                        start < t <= r["fault_ms"][2] + 1000]
                what = " ".join(str(r[k]) for k in ("kind", "fault", "level")
                                if k in r)
                if r["kind"] == "fault" and r["host"] == host:
                    if not is_harmful(r):
                        continue             # neither answer is wrong
                    if sick:
                        hits += 1
                        times.append((sick[0] - start) / 1000)
                    else:
                        misses += 1
                        missed.append(what)
                elif sick:
                    wrong += 1
                    false.append(what)
                else:
                    quiet += 1
    precision, recall = hits / max(1, hits + wrong), hits / max(1,
                                                                hits + misses)
    return dict(precision=precision, recall=recall,
                f1=2 * precision * recall / max(1e-9, precision + recall),
                seconds=float(np.median(times)) if times else 0,
                hits=hits, misses=misses, false=wrong, missed=missed,
                false_in=false)


def line(name, s):
    return (f"{name:28s} precision {s['precision']:.2f}  recall "
            f"{s['recall']:.2f}  F1 {s['f1']:.2f}" +
            (f"  {s['seconds']:4.1f} s  {s['hits']} found, {s['misses']} "
             f"missed, {s['false']} false" if "seconds" in s else
             f"  error {s['error']:.2f}x" if s["error"] < 1e9 else ""))


# ---- Everything ------------------------------------------------------------

def split(runs):
    """60% to train, 20% to choose limits, 20% to test. Every situation is in
    each part."""
    groups, parts = {}, ([], [], [])
    for r in runs:
        groups.setdefault((r["kind"], r.get("fault"), r.get("level")),
                          []).append(r)
    random = np.random.default_rng(3)
    turn = 0
    for key in sorted(groups, key=str):
        for i in random.permutation(len(groups[key])):
            parts[[0, 1, 0, 2, 0][turn % 5]].append(groups[key][i])
            turn += 1
    return parts


def check_c(path, forest, x):
    """The C code and scikit-learn must agree."""
    random = np.random.default_rng(5)
    n = 100000
    low, high = x.min(0), x.max(0)
    mixed = np.column_stack([random.choice(x[:, i], n)
                             for i in range(x.shape[1])])
    noise = random.uniform(-0.05, 0.05, mixed.shape) * (high - low)
    mixed = np.clip(mixed + noise, low, high)
    text = "\n".join(" ".join(f"{v:.17g}" for v in row) for row in mixed)
    out = subprocess.run([ROOT + "/build/modeltest", path], input=text + "\n",
                         text=True, check=True, stdout=subprocess.PIPE).stdout
    words = out.split()
    c = np.log2(np.array([float(w) for w in words[:-1]]))
    answers = forest.predict(mixed)
    with open(os.path.dirname(path) + "/model-cases.txt", "w") as f:
        for y, row in list(zip(answers, mixed))[:1000]:
            f.write(f"{2 ** y:.17g} " + " ".join(f"{v:.17g}" for v in row) +
                    "\n")
    return float(np.abs(c - answers).max()), float(words[-1])


def main():
    folder = sys.argv[1]
    output = sys.argv[2] if len(sys.argv) > 2 else folder
    names = subprocess.run([REPLAY, "/dev/null", "--names"], check=True,
                           text=True, stdout=subprocess.PIPE).stdout.split()
    runs = read_runs(folder)
    samples = Samples(folder, runs)
    train, choose, test = split(runs)
    results = {}
    print(f"{len(samples.y)} samples, {100 * np.mean(samples.y >= np.log2(SLOW)):.0f}% "
          f"slow. {len(train)} runs to train, {len(choose)} to choose, "
          f"{len(test)} to test\n")
    f_path, l_path = output + "/forest.model", output + "/linear.model"
    a = samples.of(train)
    forest = train_forest(f_path, names, samples.x[a], samples.y[a])
    train_linear(l_path, names, samples.x[a], samples.y[a])

    print("Choosing, with the validation runs:")
    best = {}
    for kind, path in (("forest", f_path), ("linear", l_path)):
        for mild in MILD:
            s = score_hosts(folder, choose, "verdict", "--model", path,
                            "use_model=2", f"mild_pm={mild}")
            print(line(f"  {kind}, mild_pm {mild}", s))
            if kind not in best or s["f1"] > best[kind][0] + 1e-9:
                best[kind] = (s["f1"], mild)
    print()

    # With everything but the test runs, and then the test, once
    a = ~samples.of(test)
    forest = train_forest(f_path, names, samples.x[a], samples.y[a])
    linear = train_linear(l_path, names, samples.x[a], samples.y[a])
    t = samples.of(test)
    print("Test, one second of one VM: is it slow, and how much?")
    for kind, says in (("rules", samples.rules[t]),
                       ("linear", linear(samples.x[t])),
                       ("forest", forest.predict(samples.x[t]))):
        results["vm " + kind] = s = score_vms(says, samples.y[t],
                                                kind != "rules")
        print(line("  " + kind, s))
    print("\nTest, one run of one host: is it sick?")
    for name, method, words in (
            ("threshold", "threshold", []), ("peers", "peers", []),
            ("rules", "verdict", []),
            ("linear + rules", "verdict", ["--model", l_path, "use_model=2",
                                           f"mild_pm={best['linear'][1]}"]),
            ("forest + rules", "verdict", ["--model", f_path, "use_model=2",
                                           f"mild_pm={best['forest'][1]}"])):
        results[name] = s = score_hosts(folder, test, method, *words)
        print(line("  " + name, s))
        for what in ("missed", "false_in"):
            if s[what]:
                print(f"      {what}: {', '.join(sorted(s[what]))}")

    # Sick, but nobody suffers. Then a move is not needed yet.
    needless = [r for r in runs if r["kind"] == "fault" and not is_harmful(r)]
    quiet = [dict(r, kind="harmless", fault=r["fault"]) for r in needless]
    print(f"\nAll {len(needless)} faults that slowed no app down:")
    for name, words in (("rules", []), ("forest + rules",
                        ["--model", f_path, "use_model=2"])):
        s = score_hosts(folder, quiet, "verdict", *words)
        results["harmless " + name] = s
        print(f"  {name:26s} {s['false']} called sick")

    print("\nThings it has never seen (the model is trained without them):")
    apps = sorted({v["app"] for v in runs[0]["vms"].values()})
    app_of = {vm: v["app"] for vm, v in runs[0]["vms"].items()}
    app = np.array([app_of[vm] for vm in samples.vm])
    for one in apps:
        m = train_forest(output + "/part.model", names, samples.x[app != one],
                         samples.y[app != one])
        results["without " + one] = s = score_vms(
            m.predict(samples.x[app == one]), samples.y[app == one])
        print(line(f"  app {one}", s))
    for one in sorted({r["fault"] for r in runs if r["kind"] == "fault"}):
        out = [r for r in runs if r.get("fault") == one]
        a = ~samples.of(out)
        train_forest(output + "/part.model", names, samples.x[a], samples.y[a])
        s = score_hosts(folder, out, "verdict", "--model",
                        output + "/part.model", "use_model=2",
                        f"mild_pm={best['forest'][1]}")
        r = score_hosts(folder, out, "verdict")
        results["without " + one] = s
        print(line(f"  fault {one}", s) + f"   (rules: F1 {r['f1']:.2f}, "
              f"{r['misses']} missed, {r['false']} false)")
    os.remove(output + "/part.model")

    difference, time = check_c(f_path, forest, samples.x)
    results["c"] = dict(difference=difference, us=time)
    print(f"\nC and scikit-learn differ by {difference:.1e} at most. One "
          f"estimate takes {time:.1f} us")
    order = np.argsort(-forest.feature_importances_)[:8]
    print("Most important: " + ", ".join(
        f"{names[i]} {forest.feature_importances_[i]:.2f}" for i in order))
    results["mild_pm"] = best["forest"][1]
    with open(output + "/results.json", "w") as f:
        json.dump(results, f, indent=1)


if __name__ == "__main__":
    main()
