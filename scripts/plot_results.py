#!/usr/bin/env python3
import csv
import os
import sys
from pathlib import Path

os.environ.setdefault("MPLCONFIGDIR", "/tmp/agentos-matplotlib")

import matplotlib.pyplot as plt


def read_metrics(path):
    with path.open(newline="") as f:
        return list(csv.DictReader(f))


def plot_sched(rows, out):
    sched = [r for r in rows if r["case"].startswith("sched_")]
    if not sched:
        return
    labels = [r["case"].replace("sched_", "") for r in sched]
    p99 = [int(r["schedule_p99_ns"]) / 1000.0 for r in sched]
    fig, ax = plt.subplots(figsize=(8, 4))
    ax.bar(labels, p99)
    ax.set_ylabel("schedule p99 (us)")
    ax.set_xlabel("case")
    ax.set_title("Scheduler latency")
    fig.tight_layout()
    fig.savefig(out / "sched_latency_p99.png", dpi=180)


def plot_mailbox(rows, out):
    mail = [r for r in rows if r["case"].startswith("mailbox_")]
    if not mail:
        return
    labels = [r["case"].replace("mailbox_", "") for r in mail]
    waits = [int(r["mailbox_lock_wait_ns"] or 0) / 1_000_000.0 for r in mail]
    fig, ax = plt.subplots(figsize=(8, 4))
    ax.bar(labels, waits)
    ax.set_ylabel("total mailbox lock wait (ms)")
    ax.set_xlabel("case")
    ax.set_title("Mailbox contention")
    fig.tight_layout()
    fig.savefig(out / "mailbox_lock_wait.png", dpi=180)


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: plot_results.py <result-dir>", file=sys.stderr)
        return 2
    root = Path(sys.argv[1])
    metrics = root / "metrics.csv"
    if not metrics.exists():
        print(f"missing {metrics}", file=sys.stderr)
        return 1
    rows = read_metrics(metrics)
    plot_sched(rows, root)
    plot_mailbox(rows, root)
    print(f"wrote plots in {root}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
