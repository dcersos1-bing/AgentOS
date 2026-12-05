#include "internal.h"
#include "util/json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef AGENTOS_LLM_REAL
#ifdef AGENTOS_USE_LIBCURL
#include <curl/curl.h>
#else
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#endif

typedef enum {
    PROVIDER_OLLAMA,
    PROVIDER_ANTHROPIC,
    PROVIDER_OPENAI,
} real_provider_kind_t;

typedef struct {
    real_provider_kind_t kind;
    char name[16];
    char base_url[256];
    char model[128];
    char api_key[256];
} real_provider_ctx_t;

static llm_provider_t *provider_new(real_provider_ctx_t *ctx,
                                    int (*generate)(void *, const char *, char *, size_t,
                                                    llm_stats_t *),
                                    void (*destroy)(void *)) {
    llm_provider_t *provider = calloc(1, sizeof(*provider));
    if (provider == NULL) {
        free(ctx);
        return NULL;
    }
    provider->name = ctx->name;
    provider->generate = generate;
    provider->destroy = destroy;
    provider->ctx = ctx;
    return provider;
}

static void real_destroy(void *vctx) {
    free(vctx);
}

static real_provider_ctx_t *ctx_new(real_provider_kind_t kind,
                                    const char *name,
                                    const char *base_url,
                                    const char *model,
                                    const char *api_key) {
    real_provider_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (ctx == NULL) {
        return NULL;
    }
    ctx->kind = kind;
    snprintf(ctx->name, sizeof(ctx->name), "%s", name);
    snprintf(ctx->base_url, sizeof(ctx->base_url), "%s", base_url != NULL ? base_url : "");
    snprintf(ctx->model, sizeof(ctx->model), "%s", model != NULL ? model : "");
    snprintf(ctx->api_key, sizeof(ctx->api_key), "%s", api_key != NULL ? api_key : "");
    return ctx;
}

#ifdef AGENTOS_LLM_REAL
#ifdef AGENTOS_USE_LIBCURL
typedef struct {
    char *buf;
    size_t cap;
    size_t used;
} curl_write_buf_t;

static size_t curl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    curl_write_buf_t *wb = userdata;
    size_t total = size * nmemb;
    if (wb->used + 1 < wb->cap) {
        size_t avail = wb->cap - wb->used - 1;
        size_t copy = total < avail ? total : avail;
        memcpy(wb->buf + wb->used, ptr, copy);
        wb->used += copy;
        wb->buf[wb->used] = '\0';
    }
    return total;
}

static int curl_xfer_cancel_cb(void *clientp,
                               curl_off_t dltotal,
                               curl_off_t dlnow,
                               curl_off_t ultotal,
                               curl_off_t ulnow) {
    (void)clientp;
    (void)dltotal;
    (void)dlnow;
    (void)ultotal;
    (void)ulnow;
    return aos_io_cancelled() ? 1 : 0;
}

static int http_post_once(const char *url,
                          const char *auth_header,
                          const char *extra_header,
                          const char *body,
                          char *response,
                          size_t response_cap,
                          int *http_status) {
    CURLM *multi = curl_multi_init();
    CURL *easy = curl_easy_init();
    struct curl_slist *headers = NULL;
    curl_write_buf_t wb = {response, response_cap, 0};
    int rc = -1;

    if (http_status != NULL) {
        *http_status = 0;
    }
    if (response_cap > 0) {
        response[0] = '\0';
    }
    if (multi == NULL || easy == NULL) {
        if (easy != NULL) curl_easy_cleanup(easy);
        if (multi != NULL) curl_multi_cleanup(multi);
        return -1;
    }

    headers = curl_slist_append(headers, "Content-Type: application/json");
    if (auth_header != NULL && auth_header[0] != '\0') {
        headers = curl_slist_append(headers, auth_header);
    }
    if (extra_header != NULL && extra_header[0] != '\0') {
        headers = curl_slist_append(headers, extra_header);
    }

    curl_easy_setopt(easy, CURLOPT_URL, url);
    curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(easy, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, &wb);
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(easy, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(easy, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(easy, CURLOPT_XFERINFOFUNCTION, curl_xfer_cancel_cb);

    curl_multi_add_handle(multi, easy);
    int running = 1;
    while (running > 0 && !aos_io_cancelled()) {
        CURLMcode mc = curl_multi_perform(multi, &running);
        if (mc != CURLM_OK) {
            break;
        }
        if (running > 0) {
            curl_multi_poll(multi, NULL, 0, 50, NULL);
        }
    }

    if (!aos_io_cancelled()) {
        int msgs_left = 0;
        CURLMsg *msg;
        while ((msg = curl_multi_info_read(multi, &msgs_left)) != NULL) {
            if (msg->msg == CURLMSG_DONE && msg->data.result == CURLE_OK) {
                long code = 0;
                curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &code);
                if (http_status != NULL) {
                    *http_status = (int)code;
                }
                rc = 0;
            }
        }
    }

    curl_multi_remove_handle(multi, easy);
    curl_slist_free_all(headers);
    curl_easy_cleanup(easy);
    curl_multi_cleanup(multi);
    return rc;
}
#else
static int write_temp_file(const char *path, const char *content) {
    FILE *f = fopen(path, "w");
    if (f == NULL) {
        return -1;
    }
    fputs(content, f);
    fclose(f);
    return 0;
}

static int http_post_once(const char *url,
                          const char *auth_header,
                          const char *extra_header,
                          const char *body,
                          char *response,
                          size_t response_cap,
                          int *http_status) {
    char body_template[] = "/tmp/agentos_body_XXXXXX";
    char cfg_template[] = "/tmp/agentos_curl_XXXXXX";
    int body_fd = mkstemp(body_template);
    int cfg_fd = mkstemp(cfg_template);
    FILE *cfg = NULL;
    char command[512];
    int rc = -1;
    size_t used = 0;

    if (http_status != NULL) {
        *http_status = 0;
    }
    if (body_fd == -1 || cfg_fd == -1) {
        goto cleanup;
    }
    close(body_fd);
    close(cfg_fd);
    chmod(body_template, 0600);
    chmod(cfg_template, 0600);
    if (write_temp_file(body_template, body) != 0) {
        goto cleanup;
    }

    cfg = fopen(cfg_template, "w");
    if (cfg == NULL) {
        goto cleanup;
    }
    fprintf(cfg, "silent\nshow-error\nlocation\nconnect-timeout = 10\nmax-time = 60\nrequest = POST\n");
    fprintf(cfg, "url = \"%s\"\n", url);
    fprintf(cfg, "header = \"Content-Type: application/json\"\n");
    if (auth_header != NULL && auth_header[0] != '\0') {
        fprintf(cfg, "header = \"%s\"\n", auth_header);
    }
    if (extra_header != NULL && extra_header[0] != '\0') {
        fprintf(cfg, "header = \"%s\"\n", extra_header);
    }
    fprintf(cfg, "data-binary = \"@%s\"\n", body_template);
    fprintf(cfg, "write-out = \"\\nAGENTOS_HTTP_STATUS:%%{http_code}\\n\"\n");
    fclose(cfg);
    cfg = NULL;

    snprintf(command, sizeof(command), "curl -K '%s'", cfg_template);
    FILE *pipe = popen(command, "r");
    if (pipe == NULL) {
        goto cleanup;
    }
    while (used + 1 < response_cap) {
        size_t n = fread(response + used, 1, response_cap - used - 1, pipe);
        used += n;
        if (n == 0) {
            break;
        }
    }
    response[used] = '\0';
    int status = pclose(pipe);
    if (status == -1 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        goto cleanup;
    }

    char *marker = strstr(response, "\nAGENTOS_HTTP_STATUS:");
    if (marker != NULL) {
        if (http_status != NULL) {
            *http_status = atoi(marker + strlen("\nAGENTOS_HTTP_STATUS:"));
        }
        *marker = '\0';
    }
    rc = 0;

cleanup:
    if (cfg != NULL) {
        fclose(cfg);
    }
    if (body_fd != -1) {
        unlink(body_template);
    }
    if (cfg_fd != -1) {
        unlink(cfg_template);
    }
    return rc;
}
#endif

static int http_post_with_retry(const char *url,
                                const char *auth_header,
                                const char *extra_header,
                                const char *body,
                                char *response,
                                size_t response_cap,
                                int *http_status) {
    const int max_attempts = 3;
    uint64_t backoff_ns = 200000000ull; /* 200 ms */
    for (int attempt = 0; attempt < max_attempts; attempt++) {
        if (aos_io_cancelled()) {
            return -1;
        }
        int status = 0;
        int rc = http_post_once(url, auth_header, extra_header, body,
                                response, response_cap, &status);
        if (http_status != NULL) {
            *http_status = status;
        }
        bool retryable = (rc != 0) || status == 429 || (status >= 500 && status <= 599);
        if (!retryable || attempt + 1 == max_attempts || aos_io_cancelled()) {
            return rc;
        }
        aos_sleep_ns(backoff_ns);
        backoff_ns *= 2u;
    }
    return -1;
}

static int real_generate(void *vctx,
                         const char *prompt,
                         char *out,
                         size_t out_cap,
                         llm_stats_t *stats) {
    real_provider_ctx_t *ctx = vctx;
    char escaped_prompt[4096];
    char body[8192];
    char url[512];
    char auth_header[320];
    char response[32768];
    int http_status = 0;

    if (ctx == NULL || prompt == NULL || out == NULL || out_cap == 0) {
        return -1;
    }
    if ((ctx->kind == PROVIDER_ANTHROPIC || ctx->kind == PROVIDER_OPENAI) &&
        ctx->api_key[0] == '\0') {
        snprintf(out, out_cap, "%s provider missing API key", ctx->name);
        return -1;
    }

    auth_header[0] = '\0';
    aos_json_escape_str(prompt, escaped_prompt, sizeof(escaped_prompt));
    if (ctx->kind == PROVIDER_OLLAMA) {
        snprintf(url, sizeof(url), "%s/api/generate",
                 ctx->base_url[0] != '\0' ? ctx->base_url : "http://localhost:11434");
        snprintf(body, sizeof(body),
                 "{\"model\":\"%s\",\"prompt\":\"%s\",\"stream\":false}",
                 ctx->model[0] != '\0' ? ctx->model : "llama3.2",
                 escaped_prompt);
    } else if (ctx->kind == PROVIDER_ANTHROPIC) {
        snprintf(url, sizeof(url), "https://api.anthropic.com/v1/messages");
        snprintf(auth_header, sizeof(auth_header), "x-api-key: %s", ctx->api_key);
        snprintf(body, sizeof(body),
                 "{\"model\":\"%s\",\"max_tokens\":256,\"messages\":[{\"role\":\"user\",\"content\":\"%s\"}]}",
                 ctx->model[0] != '\0' ? ctx->model : "claude-haiku-4-5",
                 escaped_prompt);
    } else {
        snprintf(url, sizeof(url), "https://api.openai.com/v1/responses");
        snprintf(auth_header, sizeof(auth_header), "Authorization: Bearer %s", ctx->api_key);
        snprintf(body, sizeof(body),
                 "{\"model\":\"%s\",\"input\":\"%s\",\"max_output_tokens\":256}",
                 ctx->model[0] != '\0' ? ctx->model : "gpt-5.4-mini",
                 escaped_prompt);
    }

    const char *extra_header = ctx->kind == PROVIDER_ANTHROPIC
                                   ? "anthropic-version: 2023-06-01"
                                   : NULL;
    if (http_post_with_retry(url,
                             auth_header[0] != '\0' ? auth_header : NULL,
                             extra_header,
                             body,
                             response,
                             sizeof(response),
                             &http_status) != 0) {
        snprintf(out, out_cap, "%s provider HTTP request failed", ctx->name);
        return -1;
    }
    if (stats != NULL) {
        memset(stats, 0, sizeof(*stats));
        stats->http_status = http_status;
    }
    if (http_status >= 400) {
        snprintf(out, out_cap, "%s provider HTTP %d", ctx->name, http_status);
        return -1;
    }

    int parsed = -1;
    uint64_t in_tok = 0;
    uint64_t out_tok = 0;
    if (ctx->kind == PROVIDER_OLLAMA) {
        parsed = aos_json_get_string(response, "response", out, out_cap);
        (void)aos_json_get_uint64(response, "prompt_eval_count", &in_tok);
        (void)aos_json_get_uint64(response, "eval_count", &out_tok);
    } else if (ctx->kind == PROVIDER_ANTHROPIC) {
        parsed = aos_json_get_string(response, "content.0.text", out, out_cap);
        (void)aos_json_get_uint64(response, "usage.input_tokens", &in_tok);
        (void)aos_json_get_uint64(response, "usage.output_tokens", &out_tok);
    } else {
        parsed = aos_json_get_string(response, "output_text", out, out_cap);
        if (parsed != 0) {
            parsed = aos_json_get_string(response, "output.0.content.0.text", out, out_cap);
        }
        if (parsed != 0) {
            parsed = aos_json_get_string(response, "choices.0.message.content", out, out_cap);
        }
        (void)aos_json_get_uint64(response, "usage.input_tokens", &in_tok);
        (void)aos_json_get_uint64(response, "usage.output_tokens", &out_tok);
    }
    if (stats != NULL) {
        stats->input_tokens = (uint32_t)in_tok;
        stats->output_tokens = (uint32_t)out_tok;
    }
    if (parsed != 0) {
        snprintf(out, out_cap, "%.200s", response);
    }
    return 0;
}
#else
static int disabled_generate(void *vctx,
                             const char *prompt,
                             char *out,
                             size_t out_cap,
                             llm_stats_t *stats) {
    real_provider_ctx_t *ctx = vctx;
    (void)prompt;
    if (stats != NULL) {
        memset(stats, 0, sizeof(*stats));
        stats->http_status = 0;
    }
    if (out != NULL && out_cap != 0) {
        snprintf(out, out_cap,
                 "%s provider unavailable: rebuild with AGENTOS_LLM_REAL=1 and configure credentials",
                 ctx != NULL ? ctx->name : "real");
    }
    return -1;
}
#define real_generate disabled_generate
#endif

llm_provider_t *llm_ollama_new(const char *base_url, const char *model) {
    real_provider_ctx_t *ctx = ctx_new(PROVIDER_OLLAMA, "ollama",
                                       base_url != NULL ? base_url : "http://localhost:11434",
                                       model != NULL ? model : "llama3.2", NULL);
    return ctx == NULL ? NULL : provider_new(ctx, real_generate, real_destroy);
}

llm_provider_t *llm_anthropic_new(const char *api_key, const char *model) {
    real_provider_ctx_t *ctx = ctx_new(PROVIDER_ANTHROPIC, "anthropic", NULL,
                                       model != NULL ? model : "claude-haiku-4-5",
                                       api_key);
    return ctx == NULL ? NULL : provider_new(ctx, real_generate, real_destroy);
}

llm_provider_t *llm_openai_new(const char *api_key, const char *model) {
    real_provider_ctx_t *ctx = ctx_new(PROVIDER_OPENAI, "openai", NULL,
                                       model != NULL ? model : "gpt-5.4-mini",
                                       api_key);
    return ctx == NULL ? NULL : provider_new(ctx, real_generate, real_destroy);
}
