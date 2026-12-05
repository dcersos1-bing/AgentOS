#include "util/json.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void aos_json_escape_str(const char *src, char *dst, size_t cap) {
    size_t out = 0;
    if (cap == 0) {
        return;
    }
    for (size_t i = 0; src != NULL && src[i] != '\0'; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            if (out + 2 >= cap) break;
            dst[out++] = '\\';
            dst[out++] = (char)c;
        } else if (c == '\b') {
            if (out + 2 >= cap) break;
            dst[out++] = '\\';
            dst[out++] = 'b';
        } else if (c == '\f') {
            if (out + 2 >= cap) break;
            dst[out++] = '\\';
            dst[out++] = 'f';
        } else if (c == '\n') {
            if (out + 2 >= cap) break;
            dst[out++] = '\\';
            dst[out++] = 'n';
        } else if (c == '\r') {
            if (out + 2 >= cap) break;
            dst[out++] = '\\';
            dst[out++] = 'r';
        } else if (c == '\t') {
            if (out + 2 >= cap) break;
            dst[out++] = '\\';
            dst[out++] = 't';
        } else if (c < 0x20u) {
            if (out + 6 >= cap) break;
            int n = snprintf(dst + out, cap - out, "\\u%04x", (unsigned)c);
            if (n > 0) out += (size_t)n;
        } else {
            if (out + 1 >= cap) break;
            dst[out++] = (char)c;
        }
    }
    dst[out] = '\0';
}

typedef struct {
    const char *p;
} json_cursor_t;

static void skip_ws(json_cursor_t *c) {
    while (*c->p == ' ' || *c->p == '\t' || *c->p == '\r' || *c->p == '\n') {
        c->p++;
    }
}

static int hex_val(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
    if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
    return -1;
}

static void append_utf8(uint32_t cp, char *out, size_t out_cap, size_t *used) {
    if (out == NULL || out_cap == 0) {
        return;
    }
    if (cp <= 0x7Fu) {
        if (*used + 1 < out_cap) out[(*used)++] = (char)cp;
    } else if (cp <= 0x7FFu) {
        if (*used + 2 < out_cap) {
            out[(*used)++] = (char)(0xC0u | (cp >> 6));
            out[(*used)++] = (char)(0x80u | (cp & 0x3Fu));
        }
    } else if (cp <= 0xFFFFu) {
        if (*used + 3 < out_cap) {
            out[(*used)++] = (char)(0xE0u | (cp >> 12));
            out[(*used)++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            out[(*used)++] = (char)(0x80u | (cp & 0x3Fu));
        }
    }
}

static int parse_string(json_cursor_t *c, char *out, size_t out_cap) {
    size_t used = 0;
    skip_ws(c);
    if (*c->p != '"') {
        return -1;
    }
    c->p++;
    while (*c->p != '\0' && *c->p != '"') {
        unsigned char ch = (unsigned char)*c->p++;
        if (ch < 0x20u) {
            return -1;
        }
        if (ch == '\\') {
            char esc = *c->p++;
            switch (esc) {
            case '"': case '\\': case '/':
                if (out != NULL && used + 1 < out_cap) out[used++] = esc;
                break;
            case 'b':
                if (out != NULL && used + 1 < out_cap) out[used++] = '\b';
                break;
            case 'f':
                if (out != NULL && used + 1 < out_cap) out[used++] = '\f';
                break;
            case 'n':
                if (out != NULL && used + 1 < out_cap) out[used++] = '\n';
                break;
            case 'r':
                if (out != NULL && used + 1 < out_cap) out[used++] = '\r';
                break;
            case 't':
                if (out != NULL && used + 1 < out_cap) out[used++] = '\t';
                break;
            case 'u': {
                uint32_t cp = 0;
                for (int i = 0; i < 4; i++) {
                    int v = hex_val(c->p[i]);
                    if (v < 0) return -1;
                    cp = (cp << 4) | (uint32_t)v;
                }
                c->p += 4;
                append_utf8(cp, out, out_cap, &used);
                break;
            }
            default:
                return -1;
            }
        } else {
            if (out != NULL && used + 1 < out_cap) {
                out[used++] = (char)ch;
            }
        }
    }
    if (*c->p != '"') {
        return -1;
    }
    c->p++;
    if (out != NULL && out_cap > 0) {
        out[used] = '\0';
    }
    return 0;
}

static int skip_value(json_cursor_t *c, int depth);

static int skip_object(json_cursor_t *c, int depth) {
    if (depth > 64) return -1;
    c->p++; /* '{' */
    skip_ws(c);
    if (*c->p == '}') {
        c->p++;
        return 0;
    }
    while (true) {
        if (parse_string(c, NULL, 0) != 0) return -1;
        skip_ws(c);
        if (*c->p != ':') return -1;
        c->p++;
        if (skip_value(c, depth + 1) != 0) return -1;
        skip_ws(c);
        if (*c->p == ',') {
            c->p++;
            continue;
        }
        if (*c->p == '}') {
            c->p++;
            return 0;
        }
        return -1;
    }
}

static int skip_array(json_cursor_t *c, int depth) {
    if (depth > 64) return -1;
    c->p++; /* '[' */
    skip_ws(c);
    if (*c->p == ']') {
        c->p++;
        return 0;
    }
    while (true) {
        if (skip_value(c, depth + 1) != 0) return -1;
        skip_ws(c);
        if (*c->p == ',') {
            c->p++;
            continue;
        }
        if (*c->p == ']') {
            c->p++;
            return 0;
        }
        return -1;
    }
}

static int skip_number(json_cursor_t *c) {
    if (*c->p == '-') c->p++;
    if (!isdigit((unsigned char)*c->p)) return -1;
    while (isdigit((unsigned char)*c->p)) c->p++;
    if (*c->p == '.') {
        c->p++;
        if (!isdigit((unsigned char)*c->p)) return -1;
        while (isdigit((unsigned char)*c->p)) c->p++;
    }
    if (*c->p == 'e' || *c->p == 'E') {
        c->p++;
        if (*c->p == '+' || *c->p == '-') c->p++;
        if (!isdigit((unsigned char)*c->p)) return -1;
        while (isdigit((unsigned char)*c->p)) c->p++;
    }
    return 0;
}

static int skip_value(json_cursor_t *c, int depth) {
    skip_ws(c);
    if (*c->p == '"') return parse_string(c, NULL, 0);
    if (*c->p == '{') return skip_object(c, depth);
    if (*c->p == '[') return skip_array(c, depth);
    if (*c->p == '-' || isdigit((unsigned char)*c->p)) return skip_number(c);
    if (strncmp(c->p, "true", 4) == 0) { c->p += 4; return 0; }
    if (strncmp(c->p, "false", 5) == 0) { c->p += 5; return 0; }
    if (strncmp(c->p, "null", 4) == 0) { c->p += 4; return 0; }
    return -1;
}

static int find_path(json_cursor_t *c, const char *path) {
    if (path == NULL || path[0] == '\0') {
        skip_ws(c);
        return 0;
    }

    const char *dot = strchr(path, '.');
    size_t seg_len = dot != NULL ? (size_t)(dot - path) : strlen(path);
    const char *rest = dot != NULL ? dot + 1 : "";

    skip_ws(c);
    if (*c->p == '{') {
        c->p++;
        skip_ws(c);
        if (*c->p == '}') return -1;
        while (true) {
            char key[128];
            if (parse_string(c, key, sizeof(key)) != 0) return -1;
            skip_ws(c);
            if (*c->p != ':') return -1;
            c->p++;
            if (strlen(key) == seg_len && memcmp(key, path, seg_len) == 0) {
                return find_path(c, rest);
            }
            if (skip_value(c, 0) != 0) return -1;
            skip_ws(c);
            if (*c->p == ',') {
                c->p++;
                continue;
            }
            return -1;
        }
    } else if (*c->p == '[') {
        char numbuf[32];
        if (seg_len == 0 || seg_len >= sizeof(numbuf)) return -1;
        memcpy(numbuf, path, seg_len);
        numbuf[seg_len] = '\0';
        for (size_t i = 0; i < seg_len; i++) {
            if (!isdigit((unsigned char)numbuf[i])) return -1;
        }
        unsigned long target_idx = strtoul(numbuf, NULL, 10);
        unsigned long cur_idx = 0;
        c->p++;
        skip_ws(c);
        if (*c->p == ']') return -1;
        while (true) {
            if (cur_idx == target_idx) {
                return find_path(c, rest);
            }
            if (skip_value(c, 0) != 0) return -1;
            cur_idx++;
            skip_ws(c);
            if (*c->p == ',') {
                c->p++;
                continue;
            }
            return -1;
        }
    }
    return -1;
}

int aos_json_get_string(const char *json, const char *path, char *out, size_t out_cap) {
    if (json == NULL || path == NULL || out == NULL || out_cap == 0) {
        return -1;
    }
    json_cursor_t c = {json};
    if (find_path(&c, path) != 0) {
        return -1;
    }
    return parse_string(&c, out, out_cap);
}

int aos_json_get_uint64(const char *json, const char *path, uint64_t *out) {
    if (json == NULL || path == NULL || out == NULL) {
        return -1;
    }
    json_cursor_t c = {json};
    if (find_path(&c, path) != 0) {
        return -1;
    }
    skip_ws(&c);
    if (!isdigit((unsigned char)*c.p)) {
        return -1;
    }
    char *end = NULL;
    unsigned long long v = strtoull(c.p, &end, 10);
    if (end == c.p) {
        return -1;
    }
    *out = (uint64_t)v;
    return 0;
}
