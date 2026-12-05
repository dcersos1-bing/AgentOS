#include "util/json.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size == 0 || size > 16384u) {
        return 0;
    }
    char *buf = malloc(size + 1u);
    if (buf == NULL) {
        return 0;
    }
    memcpy(buf, data, size);
    buf[size] = '\0';

    char escaped[256];
    char out[256];
    uint64_t val = 0;

    aos_json_escape_str(buf, escaped, sizeof(escaped));
    (void)aos_json_get_string(buf, "response", out, sizeof(out));
    (void)aos_json_get_string(buf, "content.0.text", out, sizeof(out));
    (void)aos_json_get_string(buf, "output.0.content.0.text", out, sizeof(out));
    (void)aos_json_get_uint64(buf, "usage.output_tokens", &val);

    free(buf);
    return 0;
}

#ifndef AGENTOS_LIBFUZZER
#include <stdio.h>

int main(void) {
    static const char *seeds[] = {
        "",
        "{}",
        "{\"response\":\"ok\"}",
        "{\"content\":[{\"text\":\"hi\\u0041\\n\"}]}",
        "{\"output\":[{\"content\":[{\"text\":\"nested\"}]}],\"usage\":{\"output_tokens\":42}}",
        "{\"a\":{\"b\":[1,2,true,false,null,-3.14e+2]}}",
        "{\"unterminated\":\"abc",
        "{\"bad_esc\":\"\\x\"}",
        "{\"bad_uni\":\"\\u12zz\"}",
        "[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]",
    };

    for (size_t i = 0; i < sizeof(seeds) / sizeof(seeds[0]); i++) {
        LLVMFuzzerTestOneInput((const uint8_t *)seeds[i], strlen(seeds[i]));
    }

    uint64_t rng = 0x9e3779b97f4a7c15ull;
    uint8_t mut[256];
    for (int iter = 0; iter < 5000; iter++) {
        rng = rng * 6364136223846793005ull + 1ull;
        size_t len = (size_t)(rng % sizeof(mut));
        for (size_t j = 0; j < len; j++) {
            rng = rng * 6364136223846793005ull + 1ull;
            mut[j] = (uint8_t)(rng >> 56);
        }
        LLVMFuzzerTestOneInput(mut, len);
    }

    puts("fuzz_json smoke passed");
    return 0;
}
#endif
