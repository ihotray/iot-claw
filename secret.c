#include "secret.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set_err(char *err, size_t errlen, const char *msg) {
    if (err && errlen > 0) snprintf(err, errlen, "%s", msg);
}

int secret_resolve_api_key(struct claw_config *cfg, char *err, size_t errlen) {
    if (err && errlen > 0) err[0] = '\0';
    if (!cfg) {
        set_err(err, errlen, "null config");
        return -1;
    }
    const char *env = getenv("IOT_CLAW_API_KEY");
    if (env && env[0] != '\0') {
        if (strlen(env) >= sizeof(cfg->api_key)) {
            set_err(err, errlen, "IOT_CLAW_API_KEY is too long");
            return -1;
        }
        snprintf(cfg->api_key, sizeof(cfg->api_key), "%s", env);
        return 0;
    }
    if (cfg->api_key[0] == '\0') {
        set_err(err, errlen, "missing API key: set IOT_CLAW_API_KEY or config api_key");
        return -1;
    }
    return 0;
}

char *secret_redact_dup(const char *secret, const char *input) {
    if (!input) return strdup("");
    if (!secret || secret[0] == '\0') return strdup(input);

    size_t input_len = strlen(input);
    size_t secret_len = strlen(secret);
    char *out = (char *)malloc(input_len * 3 + 1);
    if (!out) return NULL;

    size_t out_pos = 0;
    const char *p = input;
    while (*p) {
        const char *hit = strstr(p, secret);
        if (!hit) {
            size_t rest = strlen(p);
            memcpy(out + out_pos, p, rest);
            out_pos += rest;
            break;
        }
        size_t before = (size_t)(hit - p);
        memcpy(out + out_pos, p, before);
        out_pos += before;
        memcpy(out + out_pos, "***", 3);
        out_pos += 3;
        p = hit + secret_len;
    }
    out[out_pos] = '\0';
    return out;
}
