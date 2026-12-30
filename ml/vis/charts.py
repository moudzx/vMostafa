#!/usr/bin/env python3
"""
Draws the charts about the machine learning results from numbers.json.

    python3 ml/vis/charts.py          writes the .png files next to it

It needs matplotlib. Purple is always what the chart is about: the model, or
the VM that suffers. Everything to compare it with is grey.
"""
import json
import os

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt                          # noqa: E402
import numpy as np                                       # noqa: E402
from matplotlib.colors import LinearSegmentedColormap, LogNorm  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
PURPLE, DARK, GREY, LIGHT = "#6a1fc9", "#55555e", "#a3a3ad", "#d9d9df"
INK, SOFT, GRID = "#191919", "#5f5f66", "#e7e7ea"
RAMP = LinearSegmentedColormap.from_list(
    "purple", ["#f3ecfd", "#b79ae8", "#8a4fd8", "#5a17ad", "#2f0a63"])
FAULTS = {"disk-delay": "Slow disk", "disk-stall": "Disk that stalls",
          "net-delay": "Slow network", "packet-loss": "Lost packets",
          "cpu": "Too few processors", "memory": "Too little memory"}
APPS = {"postgres": "PostgreSQL", "redis": "Redis", "nginx": "Nginx"}
SIGNALS = {
    "host_net_us": "Network delay of the host",
    "host_lost": "Packets that the host loses",
    "more_net_us": "Network delay, next to other hosts",
    "vm_disk_recent": "Worst recent disk wait of the VM",
    "more_lost": "Lost packets, next to other hosts",
    "vm_flushes": "How often the VM flushes its disk",
    "more_late": "Processor delay, next to other hosts",
    "vm_requests": "Disk requests of the VM"}

plt.rcParams.update({
    "font.family": ["Noto Sans", "DejaVu Sans"], "font.size": 11,
    "text.color": INK, "axes.labelcolor": SOFT, "axes.edgecolor": "#c2c2c8",
    "xtick.color": SOFT, "ytick.color": INK, "axes.spines.top": False,
    "axes.spines.right": False, "xtick.major.size": 0, "ytick.major.size": 0,
    "xtick.minor.size": 0, "ytick.minor.size": 0, "axes.axisbelow": True})

with open(HERE + "/numbers.json") as file:
    N = json.load(file)


def times(x):
    return f"{x:,.0f}×" if x >= 10 else f"{x:.1f}×"


def page(title, text, height, note, columns=1, top=1.2, left=0.1, **more):
    """A figure with a title that says the result, and a text that says how
    to read it. "top" is the space for both, in inches."""
    lines = text.count("\n") + 1
    top = 0.72 + 0.23 * lines + top - 0.9
    fig, axes = plt.subplots(1, columns, figsize=(10, height), **more)
    fig.subplots_adjust(top=1 - top / height, bottom=0.95 / height,
                        left=left, right=0.96)
    fig.text(0.03, 1 - 0.22 / height, title, fontsize=16, weight="bold",
             va="top")
    fig.text(0.03, 1 - 0.62 / height, text, fontsize=11, color=SOFT, va="top",
             linespacing=1.4)
    fig.text(0.03, 0.14 / height, note, fontsize=9, color=SOFT)
    return fig, axes


def save(fig, name):
    fig.savefig(f"{HERE}/{name}.png", dpi=160, facecolor="white")
    plt.close(fig)
    print(name + ".png")


def bar(ax, y, width, color, text=None, height=0.5, left=0.0):
    ax.barh(y, width, height, left, color=color)
    if text is not None:
        ax.annotate(text, (left + width, y), (5, 0),
                    textcoords="offset points", va="center", fontsize=11)


def key(fig, height, items, y):
    """The legend, in one row under the text."""
    x = 0.03
    for color, text in items:
        fig.text(x, 1 - y / height, "■", color=color, fontsize=13, va="center")
        t = fig.text(x + 0.02, 1 - y / height, text, fontsize=11, va="center")
        box = t.get_window_extent(fig.canvas.get_renderer())
        x += 0.05 + box.width / fig.bbox.width


# ---- 1. What one run looks like ---------------------------------------------

def one_run():
    e = N["example"]
    fig, ax = page(
        "One of the 165 runs: a disk gets slow, and one app suffers",
        "Each line is one VM. It shows how long its users wait for an answer. "
        "At second 0, the disk of\nhost lab3 becomes slow. PostgreSQL on lab3 "
        "waits for that disk. The other five VMs notice nothing.", 5.6,
        f"Run {e['run']}: {FAULTS[e['fault']].lower()}, {e['level']}, on "
        f"{e['host']}. 95th percentile: 95% of the answers in that second "
        "were faster than this. The scale grows by ×10.", left=0.09)
    victim = max(e["slowdown"], key=e["slowdown"].get)
    for vm, line in e["vms"].items():
        t, y = np.array(line).T
        ax.plot(t, y, color=PURPLE if vm == victim else GREY,
                lw=2.4 if vm == victim else 1.6,
                zorder=3 if vm == victim else 2, solid_capstyle="round")
    ax.set_yscale("log")
    top = max(y for line in e["vms"].values() for _, y in line)
    ax.set_ylim(0.2, top * 6)
    ax.set_xlim(-10, e["ends"] + 5)
    ax.axvspan(0, e["counts_from"], color="#f4f4f6", lw=0, zorder=0)
    ax.axvline(0, color=SOFT, lw=1.2)
    for x, text in ((-9.7, "Everything is healthy"), (0.2, "Not counted"),
                    (e["counts_from"] + 0.3, "The fault is counted")):
        ax.text(x, top * 3.2, text, color=SOFT, fontsize=10)
    t, y = e["vms"][victim][-1]
    ax.annotate(f"PostgreSQL\non {e['host']}:\n"
                f"{times(e['slowdown'][victim])} slower", (t, y), (8, 0),
                textcoords="offset points", va="center", weight="bold")
    ends = [line[-1][1] for vm, line in e["vms"].items() if vm != victim]
    ax.annotate("The five\nother VMs", (e["ends"], np.exp(np.mean(
        np.log(ends)))), (8, 0), textcoords="offset points", va="center",
        color=SOFT)
    ax.set_xlabel("Seconds since the fault began")
    ax.set_ylabel("Response time (95th percentile)")
    ax.set_yticks([1, 10, 100, 1000], ["1 ms", "10 ms", "100 ms", "1 s"])
    ax.grid(axis="y", color=GRID)
    save(fig, "1-one-run")


# ---- 2. Which fault hurts which app -----------------------------------------

def faults_and_apps():
    fig, axes = page(
        "Which fault hurts which app?",
        "How many times slower an app answers while its host has this fault. "
        "Darker is worse, and\n“no” means less than 1.5 times slower. The same "
        "fault can stop one app and leave another alone.", 5.6,
        "Median of all runs with this fault on the host of the app. Values "
        "above some hundred times mean: the app did not keep up any more.",
        columns=2, left=0.2, top=1.45)
    fig.subplots_adjust(wspace=0.08)
    norm = LogNorm(1.5, 10000)
    for ax, level in zip(axes, ("medium", "severe")):
        for y, fault in enumerate(FAULTS):
            for x, app in enumerate(APPS):
                s = N["slowdown"][f"{fault} {level} {app}"]["median"]
                slow = s >= 1.5
                ax.add_patch(plt.Rectangle(
                    (x + 0.015, y + 0.03), 0.97, 0.94, lw=0,
                    color=RAMP(norm(s)) if slow else "#f4f4f6"))
                ax.text(x + 0.5, y + 0.5, times(s) if slow else "no",
                        ha="center", va="center", fontsize=12,
                        color=SOFT if not slow else
                        "white" if norm(s) > 0.4 else INK)
        ax.set(xlim=(0, 3), ylim=(6, 0))
        ax.set_xticks([0.5, 1.5, 2.5], APPS.values(), color=INK)
        ax.set_yticks(np.arange(6) + 0.5,
                      FAULTS.values() if level == "medium" else [""] * 6)
        ax.set_title(f"{level.capitalize()} fault", fontsize=12, loc="left",
                     weight="bold")
        ax.spines[:].set_visible(False)
    save(fig, "2-faults-and-apps")


# ---- 3. Faults that hurt nobody ---------------------------------------------

def harmless():
    total = sum(map(sum, N["harm"].values()))
    quiet = sum(h[1] for h in N["harm"].values())
    fig, ax = page(
        f"{quiet} of {total} faults slowed no app down",
        "Each bar counts the runs with one kind of fault. A sick host does not "
        "always mean that its\nusers suffer, so a sick host alone is no reason "
        "to move its VMs.", 5.2,
        "“Slowed an app down”: at least one of the two VMs on the host became "
        "1.5 times slower or more. Medium and severe faults together.",
        left=0.2, top=1.55)
    key(fig, 5.2, ((PURPLE, "Slowed an app down"),
                   (LIGHT, "Slowed no app down")), 1.42)
    rows = sorted(FAULTS, key=lambda f: -N["harm"][f][0])
    for y, fault in enumerate(rows):
        hurt, not_hurt = N["harm"][fault]
        for n, left, color, ink in ((hurt, 0, PURPLE, "white"),
                                    (not_hurt, hurt, LIGHT, INK)):
            if n:
                ax.barh(y, n, 0.55, left, color=color, edgecolor="white",
                        lw=2)
                ax.text(left + n / 2, y, n, ha="center", va="center",
                        color=ink)
    ax.set_yticks(range(6), [FAULTS[f] for f in rows])
    ax.invert_yaxis()
    ax.set_xlabel("Number of runs")
    ax.set_xlim(0, 20)
    ax.set_xticks([0, 5, 10, 15, 20])
    ax.spines["left"].set_visible(False)
    ax.grid(axis="x", color=GRID)
    save(fig, "3-harmless-faults")


# ---- 4. Is this VM slow? ----------------------------------------------------

def is_vm_slow():
    s = N["scores"]
    fig, axes = page(
        "Is this VM slow right now? The model knows it best",
        "Three methods answered this for every second of "
        f"{N['test_runs']} runs that they had never seen. Longer bars are\n"
        "better. The rules are right when they say “slow”, but they find only "
        "half of the slow moments.", 4.3,
        f"{N['test_seconds']:,} seconds of single VMs. Slow: 1.5 times or "
        "more. F1 is one number for both: it is only high if precision and "
        "recall are both high.", columns=3, left=0.16, top=1.35, sharey=True)
    fig.subplots_adjust(wspace=0.16)
    methods = (("vm rules", "Rules", DARK), ("vm linear", "Simple sum", GREY),
               ("vm forest", "The model", PURPLE))
    for ax, field, title in zip(axes, ("precision", "recall", "f1"), (
            "Says “slow” and is right\n(precision)",
            "Slow moments it finds\n(recall)", "Both together\n(F1)")):
        for y, (name, _text, color) in enumerate(methods):
            value = s[name][field]
            bar(ax, y, value, color, f"{value:.2f}" if field == "f1"
                else f"{100 * value:.0f}%")
        ax.set_title(title, fontsize=11, loc="left")
        ax.set_yticks(range(3), [m[1] for m in methods])
        ax.set_xlim(0, 1.15)
        ax.set_xticks([0, 0.5, 1], ["0", "0.5", "1"] if field == "f1"
                      else ["0%", "50%", "100%"])
        ax.set_ylim(2.6, -0.6)
        ax.grid(axis="x", color=GRID)
        ax.spines["left"].set_visible(False)
    save(fig, "4-is-this-vm-slow")


# ---- 5. The estimate against the truth --------------------------------------

def estimates():
    e = N["estimates"]
    edges = 2 ** np.array(e["edges"])
    counts = np.array(e["counts"], float)
    fig, ax = page(
        "How good is the number that the model gives?",
        "Each square: how slow a VM really was, and how slow the model said it "
        "was. On the diagonal, both\nare the same. Above it, the model said "
        "too much, below it too little. Darker: more seconds.\nThe dark "
        f"corner at the bottom left: for {e['quiet']:,} seconds, the VM was "
        "healthy, and the model said so.", 7.6,
        f"{N['test_seconds']:,} seconds from {N['test_runs']} runs that the "
        "model had never seen. Everything above 64 times slower counts as 64. "
        f"Typical error of slow VMs: {N['scores']['vm forest']['error']:.2f} "
        "times.", left=0.1)
    fig.subplots_adjust(right=0.93)      # space for the scale
    shown = ax.pcolormesh(edges, edges, np.ma.masked_equal(counts, 0).T,
                          cmap=RAMP, norm=LogNorm(1, counts.max()), lw=0)
    ax.set_xscale("log", base=2)
    ax.set_yscale("log", base=2)
    ticks = [1, 2, 4, 8, 16, 32, 64]
    ax.set_xticks(ticks, [f"{t}×" for t in ticks])
    ax.set_yticks(ticks, [f"{t}×" for t in ticks])
    ax.plot([1, 64], [1, 64], color=SOFT, lw=1)
    ax.axvline(1.5, color=SOFT, lw=1.5, ls=(0, (6, 4)))
    ax.axhline(1.5, color=SOFT, lw=1.5, ls=(0, (6, 4)))
    white = dict(boxstyle="round,pad=0.35", fc="white", ec="none", alpha=0.9)
    for x, y, text, ha, va in (
            (56, 1.24, f"Missed: {e['missed']:,} s", "right", "center"),
            (1.6, 56, f"Slow, and found: {e['found']:,} s", "left", "top"),
            (1.03, 56, f"False\nalarm:\n{e['false']:,} s", "left", "top"),
            (56, 1.72, "Slow: 1.5× or more", "right", "center")):
        ax.text(x, y, text, ha=ha, va=va, bbox=white,
                color=SOFT if "or more" in text else INK,
                weight="normal" if "or more" in text else "bold")
    ax.set_xlabel("How many times slower the VM really was")
    ax.set_ylabel("What the model said")
    side = fig.colorbar(shown, ax=ax, pad=0.02, fraction=0.04)
    side.set_label("Seconds in this square")
    side.set_ticks([1, 10, 100, 1000], labels=["1", "10", "100", "1,000"])
    side.outline.set_visible(False)
    save(fig, "5-estimate-and-truth")


# ---- 6. Is this host sick? --------------------------------------------------

def is_host_sick():
    s = N["scores"]
    methods = (("threshold", "Fixed limits"), ("peers", "Comparing hosts"),
               ("rules", "Rules"), ("forest + rules", "Rules with the model"))
    sick = s["rules"]["hits"] + s["rules"]["misses"]
    fig, axes = page(
        "Is this host sick? Here, the model does not help",
        f"In {N['test_runs']} runs that no method had seen, {sick} hosts were "
        "really sick and slowed an app down. The rules\nfind the same ones "
        "with and without the model. So the rules decide, and the model only "
        "informs.", 4.5,
        "The one that the last three missed: some lost packets (medium). "
        f"{sick} sick hosts are few: one more or less changes the picture.",
        columns=3, left=0.21, top=1.35, sharey=True)
    fig.subplots_adjust(wspace=0.16)
    for ax, field, title in zip(axes, ("hits", "misses", "false"), (
            f"Found, of {sick}\n(more is better)",
            "Missed\n(fewer is better)", "False alarms\n(fewer is better)")):
        for y, (name, _text) in enumerate(methods):
            bar(ax, y, s[name][field],
                PURPLE if "forest" in name else GREY, s[name][field])
        ax.set_title(title, fontsize=11, loc="left")
        ax.set_yticks(range(4), [m[1] for m in methods])
        ax.set_xlim(0, 13.5)
        ax.set_xticks([0, 4, 8, 12])
        ax.set_ylim(3.6, -0.6)
        ax.grid(axis="x", color=GRID)
        ax.spines["left"].set_visible(False)
    save(fig, "6-is-this-host-sick")


# ---- 7. Apps that it has never seen -----------------------------------------

def unknown_apps():
    s = N["scores"]
    rows = [("The three apps that it knows", s["vm forest"], PURPLE)]
    rows += sorted(((f"{APPS[a]}, never seen", s["without " + a], GREY)
                    for a in APPS), key=lambda r: -r[1]["f1"])
    fig, axes = page(
        "With an app that it has never seen, do not trust the model",
        "For each grey bar, the model learned from two apps and was tested on "
        "the third. Nginx still works.\nPostgreSQL waits for its disk after "
        "every change, and no other app had taught the model that.", 4.7,
        "Question: is this VM slow, in this second? Goal of the design "
        "document: no unknown app below 0.55, and 0.70 on average.",
        columns=2, left=0.27, top=1.35, sharey=True)
    fig.subplots_adjust(wspace=0.1)
    for ax, field, title in zip(axes, ("f1", "error"), (
            "F1: finds slow moments, without false alarms\n(1 is perfect)",
            "Typical error of the estimate\n(1× is perfect)")):
        for y, (_text, score, color) in enumerate(rows):
            value = score[field]
            bar(ax, y, value, color,
                f"{value:.2f}" if field == "f1" else f"{value:.1f}×")
        ax.set_title(title, fontsize=11, loc="left")
        ax.set_yticks(range(4), [r[0] for r in rows])
        ax.set_ylim(3.6, -0.75)
        ax.grid(axis="x", color=GRID)
        ax.spines["left"].set_visible(False)
    axes[0].set_xlim(0, 1.12)
    axes[0].set_xticks([0, 0.5, 1])
    axes[0].axvline(0.55, color=SOFT, lw=1.5, ls=(0, (6, 4)))
    axes[0].text(0.565, -0.56, "Goal: 0.55", color=SOFT, fontsize=10,
                 va="center")
    axes[1].set_xlim(0, 7)
    axes[1].set_xticks([0, 2, 4, 6], ["0", "2×", "4×", "6×"])
    save(fig, "7-unknown-apps")


# ---- 8. What the model looks at ---------------------------------------------

def signals():
    fig, ax = page(
        "What does the model look at?",
        "The 8 most important of its 35 signals. Longer: it relies on this "
        "more. The network comes first:\nin the data, it caused more slow "
        "moments (45%) than the disks or the processors.", 5.0,
        "Share of the improvement in all decision trees (feature importance). "
        "Similar signals share their importance, so do not read small "
        "differences.", left=0.33)
    for y, (name, share) in enumerate(N["signals"]):
        bar(ax, y, share, PURPLE, f"{100 * share:.0f}%")
    ax.set_yticks(range(len(N["signals"])),
                  [SIGNALS.get(n, n) for n, _ in N["signals"]])
    ax.invert_yaxis()
    ax.set_xlim(0, 0.18)
    ax.set_xticks([0, 0.05, 0.1, 0.15], ["0%", "5%", "10%", "15%"])
    ax.spines["left"].set_visible(False)
    ax.grid(axis="x", color=GRID)
    save(fig, "8-what-it-looks-at")


if __name__ == "__main__":
    for draw in (one_run, faults_and_apps, harmless, is_vm_slow, estimates,
                 is_host_sick, unknown_apps, signals):
        draw()
