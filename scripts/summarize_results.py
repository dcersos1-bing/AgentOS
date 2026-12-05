#!/usr/bin/env python3
import csv
import json
import math
import re
import statistics
import sys
from pathlib import Path


def percentile(values, pct):
    if not values:
        return 0
    data = sorted(values)
    idx = int(round((pct / 100.0) * (len(data) - 1)))
    return data[idx]


def summarize_jsonl(path):
    sched = []
    cancel_req = 0
    cancel_observed = 0
    complete = 0
    send = 0
    recv = 0
    first_t = None
    last_t = None
    with path.open() as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                row = json.loads(line)
            except json.JSONDecodeError:
                continue
            t = int(row.get("t_ns", 0))
            if first_t is None:
                first_t = t
            last_t = t
            ev = row.get("ev")
            if ev == "schedule":
                sched.append(int(row.get("lat_ns", 0)))
            elif ev == "cancel_req":
                cancel_req += 1
            elif ev == "cancel_observed":
                cancel_observed += 1
            elif ev == "complete":
                complete += 1
            elif ev == "send":
                send += 1
            elif ev == "recv":
                recv += 1
    return {
        "case": path.stem,
        "source": path.name,
        "schedule_count": len(sched),
        "schedule_p50_ns": percentile(sched, 50),
        "schedule_p95_ns": percentile(sched, 95),
        "schedule_p99_ns": percentile(sched, 99),
        "schedule_max_ns": max(sched) if sched else 0,
        "cancel_req": cancel_req,
        "cancel_observed": cancel_observed,
        "complete": complete,
        "send": send,
        "recv": recv,
        "duration_ns": 0 if first_t is None or last_t is None else last_t - first_t,
    }


def summarize_meter(path):
    rows = []
    with path.open(newline="") as f:
        for row in csv.DictReader(f):
            rows.append(row)
    if not rows:
        return {
            "case": path.stem,
            "meter_rows": 0,
            "rss_peak_kb": 0,
            "sched_latency_max_ns_meter": 0,
            "mailbox_lock_wait_ns": 0,
        }
    rss = [int(r.get("rss_kb", 0)) for r in rows]
    sched_max = [int(r.get("sched_latency_max_ns", 0)) for r in rows]
    mailbox_wait = [int(r.get("mailbox_lock_wait_ns", 0)) for r in rows]
    return {
        "case": path.stem,
        "meter_rows": len(rows),
        "rss_peak_kb": max(rss),
        "rss_last_kb": rss[-1],
        "sched_latency_max_ns_meter": max(sched_max),
        "mailbox_lock_wait_ns": mailbox_wait[-1],
    }


def aggregate_rows(rows):
    groups = {}
    for r in rows:
        base = re.sub(r"_t\d+$", "", r["case"])
        groups.setdefault(base, []).append(r)

    agg_fields = [
        "case", "trials", "p50_mean_ns", "p50_stdev_ns", "p50_ci95_ns",
        "p99_mean_ns", "p99_stdev_ns", "rss_peak_mean_kb",
    ]
    writer = csv.DictWriter(sys.stdout, fieldnames=agg_fields)
    writer.writeheader()
    for base in sorted(groups):
        g = groups[base]
        n = len(g)
        p50s = [float(x["schedule_p50_ns"]) for x in g]
        p99s = [float(x["schedule_p99_ns"]) for x in g]
        rss = [float(x["rss_peak_kb"]) for x in g]
        p50_sd = statistics.stdev(p50s) if n > 1 else 0.0
        p99_sd = statistics.stdev(p99s) if n > 1 else 0.0
        ci95 = 1.96 * p50_sd / math.sqrt(n) if n > 1 else 0.0
        writer.writerow({
            "case": base,
            "trials": n,
            "p50_mean_ns": f"{statistics.mean(p50s):.1f}",
            "p50_stdev_ns": f"{p50_sd:.1f}",
            "p50_ci95_ns": f"{ci95:.1f}",
            "p99_mean_ns": f"{statistics.mean(p99s):.1f}",
            "p99_stdev_ns": f"{p99_sd:.1f}",
            "rss_peak_mean_kb": f"{statistics.mean(rss):.1f}",
        })


def main() -> int:
    aggregate = False
    args = sys.argv[1:]
    if len(args) == 2 and args[0] == "--aggregate":
        aggregate = True
        root = Path(args[1])
    elif len(args) == 1:
        root = Path(args[0])
    else:
        print("usage: summarize_results.py [--aggregate] <result-dir>", file=sys.stderr)
        return 2
    json_rows = {p.stem: summarize_jsonl(p) for p in sorted(root.glob("*.jsonl"))}
    meter_rows = {p.stem: summarize_meter(p) for p in sorted(root.glob("*.csv"))
                  if p.name not in ("summary.csv", "metrics.csv", "metrics_agg.csv")}
    cases = sorted(set(json_rows) | set(meter_rows))
    fields = [
        "case", "source", "duration_ns", "schedule_count", "schedule_p50_ns",
        "schedule_p95_ns", "schedule_p99_ns", "schedule_max_ns", "cancel_req",
        "cancel_observed", "complete", "send", "recv", "meter_rows",
        "rss_peak_kb", "rss_last_kb", "sched_latency_max_ns_meter",
        "mailbox_lock_wait_ns",
    ]
    combined = []
    for case in cases:
        row = {field: "" for field in fields}
        row.update(json_rows.get(case, {}))
        row.update(meter_rows.get(case, {}))
        combined.append(row)
    if aggregate:
        aggregate_rows(combined)
        return 0
    writer = csv.DictWriter(sys.stdout, fieldnames=fields)
    writer.writeheader()
    for row in combined:
        writer.writerow(row)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
