# AgentOS

AgentOS is a lightweight, user-space C11 runtime for multi-agent orchestration. It pairs a `pthread` worker pool with stackful cooperative coroutines (defaulting to a SysV x86_64 assembly context switch, with portable `ucontext` and `pthread` backends), bounded per-agent mailboxes, structured cancellation, guard-paged stacks, per-agent memory quotas, an $O(1)$ hash-indexed registry, a `CLOCK_MONOTONIC` min-heap timer, ring-buffer JSONL lifecycle logging, runtime metering, and an optional `fork`/`setrlimit` process-isolated execution tier (`agent_isolated_run`).

## Build & Verify

```sh
make
make test
```

Available targets:

```sh
make shell                     # builds bin/agentos_shell
make examples                  # builds example programs
make bench                     # builds benchmark programs
make bench-nometer             # builds benchmarks with -DAGENTOS_METER=0
make real-llm                  # enables real LLM adapters (curl CLI fallback)
make real-llm USE_LIBCURL=1    # enables real LLM adapters using linked libcurl
make asan                      # builds and runs tests with ASan + LeakSanitizer
make tsan                      # builds and runs tests with TSan (pthread backend)
make soak                      # builds and runs the 4-worker concurrency soak test
make stress                    # short benchmark smoke run
make artifact-smoke            # quick benchmark sweep
make bench-sweep               # full benchmark sweep (supports TRIALS=N)
make plots RESULT_DIR=...      # generates benchmark PNG figures (requires matplotlib)
make clean
```

## Run

Examples:

```sh
./bin/pipeline
./bin/fanout 16
./bin/cancel_demo
./bin/llm_demo
```

Interactive shell:

```sh
./bin/agentos_shell
```

Shell commands:

```text
spawn echo [name]
spawn ticker [count]
ps
send <id> <text>
pause <id>
resume <id>
cancel <id>
kill <id>
reap <id>
reap all
log tail [n]
meter
help
quit
```

Benchmarks:

```sh
./bin/bench_sched_latency 200 10
./bin/bench_mailbox_contention 8 1000
./bin/bench_cancel_propagation 4 3
./bin/bench_long_running 1000 4096
```

Multi-trial sweeps with mean, standard deviation, and 95% confidence intervals (`metrics_agg.csv`):

```sh
TRIALS=5 make bench-sweep
```

## LLM Providers

The default provider is deterministic mock inference:

```sh
./bin/llm_demo
```

Optional real providers are enabled with `make real-llm` (or `make real-llm USE_LIBCURL=1` when `libcurl4-openssl-dev` is installed):

```sh
AGENTOS_LLM=ollama OLLAMA_HOST=http://localhost:11434 OLLAMA_MODEL=qwen3:0.6b ./bin/llm_demo
AGENTOS_LLM=ollama OLLAMA_MODEL=qwen3:0.6b ./bin/bench_real_llm_eval
AGENTOS_LLM=ollama OLLAMA_MODEL=qwen3:0.6b ./bin/bench_collab_llm_eval
AGENTOS_LLM=anthropic ANTHROPIC_API_KEY=<key> ANTHROPIC_MODEL=claude-haiku-4-5 ./bin/llm_demo
AGENTOS_LLM=openai OPENAI_API_KEY=<key> OPENAI_MODEL=gpt-5.4-mini ./bin/llm_demo
```

## Layout

```text
include/agentos.h       public C11 API (global + instance-scoped runtime handles)
src/runtime.c           init/create/shutdown, O(1) hash registry, min-heap timer, guard-paged stacks, memory quotas
src/agent.c             explicit pin-safe reaping and completed-agent cleanup
src/scheduler.c         worker pool, FIFO/priority dispatch, join, sleep, watchdog yield
src/mailbox.c           bounded per-agent mailbox IPC and contention counters
src/signal.c            pause/resume/cancel/constrained-kill entry point
src/cancel.c            structured cancellation propagation and join_cancel
src/log.c               preallocated circular ring-buffer JSONL logger thread
src/meter.c             RSS, mallinfo2, scheduler, mailbox, allocation sampler (gatable via AGENTOS_METER=0)
src/llm.c               non-blocking async LLM I/O thread (AGENT_BLOCKED_IO)
src/llm_mock.c          thread-safe deterministic synthetic provider
src/llm_real.c          optional Ollama, Anthropic, and OpenAI adapters (libcurl or curl CLI)
src/sandbox.c           process-isolated execution tier (fork/setrlimit/pipe)
src/ctx/                context switching (SysV x86_64 asm, ucontext, and pthread backends)
src/util/               RFC-8259 JSON parser/escaper and monotonic time helpers
src/shell.c             interactive control shell
examples/               pipeline, fanout, cancellation, and LLM demos
bench/                  microbenchmarks, real-LLM/collaborative evals, and plot helper
tests/                  unit, fuzz, and 4-worker concurrency soak tests
scripts/                environment capture, multi-trial sweep, aggregation, and plotting
artifact/results/       recorded 3-trial sweep and local qwen3:0.6b evaluation logs
```

## Architecture Notes

- **Scheduling**: FIFO is the default; set `agentos_config_t.priority_scheduler = true` for 8-bucket priority dispatch (priority `0` highest). Up to 256 workers are supported per runtime instance.
- **Instance-scoped runtimes**: Use `agentos_create`, `agent_spawn_rt`, `agentos_run_rt`, and `agentos_shutdown_rt` for isolated runtime instances; `agentos_init`/`run`/`shutdown` wrap a default instance.
- **Stack & memory safety**: Coroutine stacks are `mmap`-allocated with `mprotect(..., PROT_NONE)` guard pages. Set `agent_spawn_args_t.memory_limit_bytes` to enforce per-agent quotas on `agent_alloc`/`agent_calloc`.
- **Cooperative watchdog**: Set `agentos_config_t.time_slice_ns` to flag long-running slices (`preempt_warn` event) observable via `agent_should_yield(self)` and `agent_yield(self)`.
- **Lifecycle & reaping**: Completed non-detached children remain zombies until joined; `agent_reap` and `agent_reap_completed` safely reclaim terminal ACBs once no workers or pinned callers reference them.
- **Sanitizers**: `make asan` runs with leak detection enabled; `make tsan` compiles with `-DAGENTOS_BACKEND_PTHREAD=1` and runs under `setarch x86_64 -R` to verify lock/atomic discipline under ThreadSanitizer.
- **License**: Released under the [MIT License](LICENSE).
