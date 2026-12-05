#ifndef AGENTOS_JSON_H
#define AGENTOS_JSON_H

#include <stddef.h>
#include <stdint.h>

void aos_json_escape_str(const char *src, char *dst, size_t cap);

/*
 * Extracts a JSON string or unsigned integer at a dot-separated path
 * (e.g. "content.0.text", "output.0.content.0.text", "response").
 * Returns 0 on success, -1 if not found or malformed JSON.
 */
int aos_json_get_string(const char *json, const char *path, char *out, size_t out_cap);
int aos_json_get_uint64(const char *json, const char *path, uint64_t *out);

#endif
