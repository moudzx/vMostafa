#!/usr/bin/env python3
"""
Calculates the numbers behind the charts, from the data of ml/collect.py.

    make build/replay build/modeltest
    python3 ml/vis/calculate.py build/ml

It uses the functions of ml/train.py, so the split into runs, the limits and
the scores are the same as there. The result is numbers.json. The data itself
is large and not in git, so charts.py only needs that file.
"""
import json
import os
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE + "/..")
sys.dont_write_bytecode = True
import train                                             # noqa: E402

EXAMPLE = 107                 # a severe disk delay on lab3, a typical run


def strongest(runs):
    """For each fault, app and strength: how much slower, on the sick host."""
    cells = {}
    for r in runs:
        if r["kind"] != "fault":
            continue
        for vm, s in r["label"].items():
            v = r["vms"][vm]
            if v["host"] == r["host"] and s is not None:
                cells.setdefault(f"{r['fault']} {r['level']} {v['app']}",
                                 []).append(s)
    return {k: dict(median=float(np.median(v)), runs=len(v))
            for k, v in cells.items()}


def harm(runs):
    result = {}
    for r in runs:
        if r["kind"] == "fault":
            hurt = result.setdefault(r["fault"], [0, 0])
            hurt[0 if train.is_harmful(r) else 1] += 1
    return result


def example(folder, runs):
    """The response times of all VMs, second by second, in one run."""
    r = next(r for r in runs if r["run"] == EXAMPLE)
    start, zero = r["healthy_ms"][0], r["fault_ms"][0]
    lines = {}
    with open(f"{folder}/load-{r['session']}.txt") as f:
        for text in f:
            w = text.split()
            if len(w) < 4 or not start < int(w[0]) <= r["fault_ms"][2]:
                continue
            buckets = sorted((int(b), int(n)) for b, n in
                             (x.split(":") for x in w[3:]))
            total, seen = sum(n for _, n in buckets), 0
            for b, n in buckets:
                seen += n
                if seen >= total * 0.95:
                    lines.setdefault(w[1], []).append(
                        [(int(w[0]) - zero) / 1000, 1.1 ** b / 1000])
                    break
    return dict(run=EXAMPLE, fault=r["fault"], level=r["level"],
                host=r["host"], counts_from=(r["fault_ms"][1] - zero) / 1000,
                ends=(r["fault_ms"][2] - zero) / 1000, vms=lines,
                hosts={vm: v["host"] for vm, v in r["vms"].items()},
                slowdown={vm: train.slowdown(v)
                          for vm, v in r["vms"].items()})


def main():
    folder = sys.argv[1] if len(sys.argv) > 1 else "build/ml"
    runs = train.read_runs(folder)
    samples = train.Samples(folder, runs)
    learn, choose, test = train.split(runs)
    names = subprocess.run([train.REPLAY, "/dev/null", "--names"], check=True,
                           text=True, stdout=subprocess.PIPE).stdout.split()
    with tempfile.TemporaryDirectory() as t:
        # ml/train.py writes its models here, and the ones in ml/ stay.
        a, b = ~samples.of(test), samples.of(test)
        forest = train.train_forest(t + "/forest.model", names, samples.x[a],
                                    samples.y[a])
        subprocess.run([sys.executable, HERE + "/../train.py", folder, t],
                       check=True, stdout=subprocess.DEVNULL)
        with open(t + "/results.json") as f:
            scores = json.load(f)
    says, true = forest.predict(samples.x[b]), samples.y[b]
    limit = np.log2(train.SLOW)
    edges = np.linspace(0, train.MOST, 41)
    counts, _, _ = np.histogram2d(true, np.clip(says, 0, train.MOST), edges)
    order = np.argsort(-forest.feature_importances_)[:8]
    with open(HERE + "/numbers.json", "w") as f:
        json.dump(dict(
            runs=len(runs), examples=len(samples.y),
            answers=sum(v[k][0] for r in runs for v in r["vms"].values()
                        for k in ("healthy", "faulty")),
            test_runs=len(test), test_seconds=int(b.sum()),
            slowdown=strongest(runs), harm=harm(runs),
            example=example(folder, runs), scores=scores,
            estimates=dict(
                edges=edges.tolist(), counts=counts.astype(int).tolist(),
                found=int(np.sum((true >= limit) & (says >= limit))),
                missed=int(np.sum((true >= limit) & (says < limit))),
                false=int(np.sum((true < limit) & (says >= limit))),
                quiet=int(np.sum((true < limit) & (says < limit)))),
            signals=[[names[i], float(forest.feature_importances_[i])]
                     for i in order]), f, indent=1)
    print("numbers.json is written. Now: python3 ml/vis/charts.py")


if __name__ == "__main__":
    main()
