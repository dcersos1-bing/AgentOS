#!/usr/bin/env python3
import csv
import sys

import matplotlib.pyplot as plt


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: plot_meter.py <meter.csv> <out.png>", file=sys.stderr)
        return 2

    t = []
    rss = []
    live = []
    with open(sys.argv[1], newline="") as f:
        for row in csv.DictReader(f):
            if not t:
                t0 = int(row["t_ns"])
            t.append((int(row["t_ns"]) - t0) / 1e9)
            rss.append(int(row["rss_kb"]) / 1024.0)
            live.append(int(row["live_agents"]))

    fig, ax1 = plt.subplots()
    ax1.plot(t, rss, label="RSS MiB", color="tab:blue")
    ax1.set_xlabel("time (s)")
    ax1.set_ylabel("RSS (MiB)", color="tab:blue")
    ax2 = ax1.twinx()
    ax2.plot(t, live, label="live agents", color="tab:orange")
    ax2.set_ylabel("live agents", color="tab:orange")
    fig.tight_layout()
    fig.savefig(sys.argv[2], dpi=160)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
