#!/usr/bin/env bash
set -euo pipefail

mode="${1:-quick}"
trials="${TRIALS:-1}"
stamp="$(date -u +%Y%m%dT%H%M%SZ)"
out_dir="${2:-artifact/results/${stamp}-${mode}}"

mkdir -p "$out_dir"
./scripts/capture_env.sh > "$out_dir/env.txt"

make clean
make

summary="$out_dir/summary.csv"
echo "suite,case,args,elapsed_ns,stdout,log,meter" > "$summary"

run_case() {
  local suite="$1"
  local case_name="$2"
  local log_name="$3"
  local meter_name="$4"
  shift 4
  local stdout="$out_dir/${case_name}.stdout"
  local log_out="$out_dir/${case_name}.jsonl"
  local meter_out="$out_dir/${case_name}.csv"

  rm -f "$log_name" "$meter_name"
  local start
  local end
  start="$(date +%s%N)"
  "$@" > "$stdout"
  end="$(date +%s%N)"

  if [ -f "$log_name" ]; then
    mv "$log_name" "$log_out"
  else
    log_out=""
  fi
  if [ -f "$meter_name" ]; then
    mv "$meter_name" "$meter_out"
  else
    meter_out=""
  fi

  printf '%s,%s,"%s",%s,%s,%s,%s\n' \
    "$suite" "$case_name" "$*" "$((end - start))" \
    "$stdout" "$log_out" "$meter_out" >> "$summary"
}

if [ "$mode" = "full" ]; then
  sched_agents="10 50 100 500 1000"
  sched_loops=20
  mailbox_senders="1 2 4 8 16 32"
  mailbox_messages=1000
  cancel_cases="1:2 2:4 3:4 4:3 5:2"
  long_loops=18000
  long_bytes=4096
else
  sched_agents="10 50 100"
  sched_loops=5
  mailbox_senders="1 2 4"
  mailbox_messages=100
  cancel_cases="1:2 2:3 3:2"
  long_loops=200
  long_bytes=2048
fi

for ((trial=1; trial<=trials; trial++)); do
  suffix=""
  if [ "$trials" -gt 1 ]; then
    suffix="_t${trial}"
  fi

  for agents in $sched_agents; do
    run_case sched_latency "sched_fifo_a${agents}_l${sched_loops}${suffix}" \
      bench_sched_latency.jsonl bench_sched_latency.csv \
      ./bin/bench_sched_latency "$agents" "$sched_loops" 0
    run_case sched_latency "sched_priority_a${agents}_l${sched_loops}${suffix}" \
      bench_sched_latency.jsonl bench_sched_latency.csv \
      ./bin/bench_sched_latency "$agents" "$sched_loops" 1
  done

  for senders in $mailbox_senders; do
    run_case mailbox_contention "mailbox_s${senders}_m${mailbox_messages}${suffix}" \
      bench_mailbox_contention.jsonl bench_mailbox_contention.csv \
      ./bin/bench_mailbox_contention "$senders" "$mailbox_messages"
  done

  for pair in $cancel_cases; do
    depth="${pair%%:*}"
    fanout="${pair##*:}"
    run_case cancel_propagation "cancel_d${depth}_f${fanout}${suffix}" \
      bench_cancel_propagation.jsonl bench_cancel_propagation.csv \
      ./bin/bench_cancel_propagation "$depth" "$fanout"
  done

  run_case long_running "long_l${long_loops}_b${long_bytes}${suffix}" \
    bench_long_running.jsonl bench_long_running.csv \
    ./bin/bench_long_running "$long_loops" "$long_bytes"
done

./scripts/summarize_results.py "$out_dir" > "$out_dir/metrics.csv"
if [ "$trials" -gt 1 ]; then
  ./scripts/summarize_results.py --aggregate "$out_dir" > "$out_dir/metrics_agg.csv"
fi
echo "wrote $out_dir"
