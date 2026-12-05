#include "internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    llm_mock_config_t cfg;
    _Atomic uint64_t state;
} mock_ctx_t;

static uint64_t rng_next(mock_ctx_t *ctx) {
    uint64_t cur = atomic_load_explicit(&ctx->state, memory_order_relaxed);
    uint64_t next;
    do {
        next = cur * 6364136223846793005ull + 1ull;
    } while (!atomic_compare_exchange_weak_explicit(&ctx->state, &cur, next,
                                                    memory_order_relaxed,
                                                    memory_order_relaxed));
    return next;
}

static int mock_generate(void *vctx,
                         const char *prompt,
                         char *out,
                         size_t out_cap,
                         llm_stats_t *stats) {
    mock_ctx_t *ctx = vctx;
    uint32_t output_tokens = ctx->cfg.output_tokens == 0 ? 64 : ctx->cfg.output_tokens;
    if (out == NULL || out_cap == 0 || prompt == NULL) {
        return -1;
    }
    snprintf(out, out_cap, "mock response (%u tokens): %.80s", output_tokens, prompt);
    if (stats != NULL) {
        stats->input_tokens = (uint32_t)(strlen(prompt) / 4 + 1);
        stats->output_tokens = output_tokens;
        stats->http_status = 200;
        stats->latency_ns = ctx->cfg.base_latency_ns +
                            ctx->cfg.per_output_token_ns * output_tokens;
    }
    return 0;
}

static void mock_destroy(void *vctx) {
    free(vctx);
}

llm_provider_t *llm_mock_new(const llm_mock_config_t *cfg) {
    llm_provider_t *provider = calloc(1, sizeof(*provider));
    mock_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (provider == NULL || ctx == NULL) {
        free(provider);
        free(ctx);
        return NULL;
    }
    if (cfg != NULL) {
        ctx->cfg = *cfg;
    }
    if (ctx->cfg.base_latency_ns == 0) {
        ctx->cfg.base_latency_ns = 50000000ull;
    }
    if (ctx->cfg.jitter_ns == 0) {
        ctx->cfg.jitter_ns = 20000000ull;
    }
    if (ctx->cfg.per_output_token_ns == 0) {
        ctx->cfg.per_output_token_ns = 5000000ull;
    }
    if (ctx->cfg.output_tokens == 0) {
        ctx->cfg.output_tokens = 64;
    }
    ctx->state = ctx->cfg.rng_seed == 0 ? 0xA05A05ull : ctx->cfg.rng_seed;
    provider->name = "mock";
    provider->generate = mock_generate;
    provider->destroy = mock_destroy;
    provider->ctx = ctx;
    return provider;
}

uint64_t aos_llm_latency_ns(llm_provider_t *provider) {
    if (provider == NULL || provider->name == NULL ||
        strcmp(provider->name, "mock") != 0) {
        return 1000000ull;
    }
    mock_ctx_t *ctx = provider->ctx;
    uint64_t jitter = ctx->cfg.jitter_ns == 0 ? 0 : rng_next(ctx) % ctx->cfg.jitter_ns;
    return ctx->cfg.base_latency_ns +
           ctx->cfg.per_output_token_ns * ctx->cfg.output_tokens + jitter;
}
