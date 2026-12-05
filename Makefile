CC ?= gcc
AR ?= ar

CFLAGS ?= -O2 -g
WARN := -Wall -Wextra -Werror
STD := -std=c11 -D_XOPEN_SOURCE=700
CPPFLAGS := -Iinclude -Isrc
PTHREAD := -pthread

BUILD := build
BIN := bin

CORE_SRC := \
	src/runtime.c \
	src/agent.c \
	src/scheduler.c \
	src/mailbox.c \
	src/signal.c \
	src/cancel.c \
	src/log.c \
	src/meter.c \
	src/llm.c \
	src/llm_mock.c \
	src/llm_real.c \
	src/sandbox.c \
	src/ctx/ctx.c \
	src/util/json.c \
	src/util/time.c

ASM_SRC := src/ctx/ctx_x86_64.S

CORE_OBJ := $(patsubst %.c,$(BUILD)/%.o,$(CORE_SRC)) $(patsubst %.S,$(BUILD)/%.o,$(ASM_SRC))
LIB := $(BUILD)/libagentos.a

EXAMPLES := pipeline fanout cancel_demo llm_demo
BENCHES := sched_latency mailbox_contention cancel_propagation long_running real_llm_eval collab_llm_eval

.PHONY: all clean test examples bench bench-nometer asan tsan ubsan hardened fuzz-smoke stress soak shell real-llm artifact-smoke bench-sweep plots

all: $(LIB) shell examples bench test-build

$(BUILD)/%.o: %.c include/agentos.h src/internal.h src/ctx/ctx.h
	@mkdir -p $(dir $@)
	$(CC) $(STD) $(CPPFLAGS) $(CFLAGS) $(WARN) $(PTHREAD) -c $< -o $@

$(BUILD)/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(LIB): $(CORE_OBJ)
	@mkdir -p $(dir $@)
	$(AR) rcs $@ $^

$(BIN):
	@mkdir -p $(BIN)

shell: $(BIN)/agentos_shell

$(BIN)/agentos_shell: src/shell.c $(LIB) | $(BIN)
	$(CC) $(STD) $(CPPFLAGS) $(CFLAGS) $(WARN) $(PTHREAD) $< $(LIB) $(LDLIBS) -o $@

examples: $(addprefix $(BIN)/,$(EXAMPLES))

$(BIN)/pipeline: examples/pipeline.c $(LIB) | $(BIN)
	$(CC) $(STD) $(CPPFLAGS) $(CFLAGS) $(WARN) $(PTHREAD) $< $(LIB) $(LDLIBS) -o $@

$(BIN)/fanout: examples/fanout.c $(LIB) | $(BIN)
	$(CC) $(STD) $(CPPFLAGS) $(CFLAGS) $(WARN) $(PTHREAD) $< $(LIB) $(LDLIBS) -o $@

$(BIN)/cancel_demo: examples/cancel_demo.c $(LIB) | $(BIN)
	$(CC) $(STD) $(CPPFLAGS) $(CFLAGS) $(WARN) $(PTHREAD) $< $(LIB) $(LDLIBS) -o $@

$(BIN)/llm_demo: examples/llm_demo.c $(LIB) | $(BIN)
	$(CC) $(STD) $(CPPFLAGS) $(CFLAGS) $(WARN) $(PTHREAD) $< $(LIB) $(LDLIBS) -o $@

bench: $(addprefix $(BIN)/bench_,$(BENCHES))

$(BIN)/bench_sched_latency: bench/sched_latency.c $(LIB) | $(BIN)
	$(CC) $(STD) $(CPPFLAGS) $(CFLAGS) $(WARN) $(PTHREAD) $< $(LIB) $(LDLIBS) -o $@

$(BIN)/bench_mailbox_contention: bench/mailbox_contention.c $(LIB) | $(BIN)
	$(CC) $(STD) $(CPPFLAGS) $(CFLAGS) $(WARN) $(PTHREAD) $< $(LIB) $(LDLIBS) -o $@

$(BIN)/bench_cancel_propagation: bench/cancel_propagation.c $(LIB) | $(BIN)
	$(CC) $(STD) $(CPPFLAGS) $(CFLAGS) $(WARN) $(PTHREAD) $< $(LIB) $(LDLIBS) -o $@

$(BIN)/bench_long_running: bench/long_running.c $(LIB) | $(BIN)
	$(CC) $(STD) $(CPPFLAGS) $(CFLAGS) $(WARN) $(PTHREAD) $< $(LIB) $(LDLIBS) -o $@

$(BIN)/bench_real_llm_eval: bench/real_llm_eval.c $(LIB) | $(BIN)
	$(CC) $(STD) $(CPPFLAGS) $(CFLAGS) $(WARN) $(PTHREAD) $< $(LIB) $(LDLIBS) -o $@

$(BIN)/bench_collab_llm_eval: bench/collab_llm_eval.c $(LIB) | $(BIN)
	$(CC) $(STD) $(CPPFLAGS) $(CFLAGS) $(WARN) $(PTHREAD) $< $(LIB) $(LDLIBS) -o $@

test-build: $(BIN)/test_agentos

$(BIN)/test_agentos: tests/test_agentos.c $(LIB) | $(BIN)
	$(CC) $(STD) $(CPPFLAGS) $(CFLAGS) $(WARN) $(PTHREAD) $< $(LIB) $(LDLIBS) -o $@

$(BIN)/test_soak: tests/test_soak.c $(LIB) | $(BIN)
	$(CC) $(STD) $(CPPFLAGS) $(CFLAGS) $(WARN) $(PTHREAD) $< $(LIB) $(LDLIBS) -o $@

$(BIN)/fuzz_json: tests/fuzz_json.c $(LIB) | $(BIN)
	$(CC) $(STD) $(CPPFLAGS) $(CFLAGS) $(WARN) $(PTHREAD) $< $(LIB) $(LDLIBS) -o $@

soak: $(BIN)/test_soak
	./$(BIN)/test_soak

fuzz-smoke: $(BIN)/fuzz_json
	./$(BIN)/fuzz_json

test: test-build
	./$(BIN)/test_agentos

asan:
	$(MAKE) clean
	$(MAKE) test CFLAGS="-O1 -g -fsanitize=address -fno-omit-frame-pointer"

bench-nometer:
	$(MAKE) clean
	$(MAKE) bench CFLAGS="$(CFLAGS) -DAGENTOS_METER=0"

tsan:
	$(MAKE) clean
	$(MAKE) test-build CFLAGS="-O1 -g -fsanitize=thread -fno-omit-frame-pointer -DAGENTOS_BACKEND_PTHREAD=1"
	setarch x86_64 -R ./$(BIN)/test_agentos

ubsan:
	$(MAKE) clean
	$(MAKE) test CFLAGS="-O1 -g -fsanitize=undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"

hardened:
	$(MAKE) clean
	$(MAKE) test CFLAGS="-O2 -g -D_FORTIFY_SOURCE=2 -fstack-protector-strong -fPIE" LDLIBS="$(LDLIBS) -pie"

stress: all
	./$(BIN)/bench_sched_latency 200 10
	./$(BIN)/bench_mailbox_contention 8 100
	./$(BIN)/bench_cancel_propagation 4 3

artifact-smoke:
	./scripts/run_bench_sweep.sh quick

bench-sweep:
	./scripts/run_bench_sweep.sh full

plots:
	@test -n "$(RESULT_DIR)" || (echo "usage: make plots RESULT_DIR=artifact/results/<run>" >&2; exit 2)
	./scripts/plot_results.py "$(RESULT_DIR)"

real-llm:
	$(MAKE) clean
	$(MAKE) all CFLAGS="$(CFLAGS) -DAGENTOS_LLM_REAL=1 $(if $(filter 1,$(USE_LIBCURL)),-DAGENTOS_USE_LIBCURL=1,)" LDLIBS="$(if $(filter 1,$(USE_LIBCURL)),-lcurl,)"

clean:
	rm -rf $(BUILD) $(BIN) *.jsonl *.csv
