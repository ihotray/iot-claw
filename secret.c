#include "secret.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set_err(char *err, size_t errlen, const char *msg) {
    if (err && errlen > 0) snprintf(err, errlen, "%s", msg);
}

static int resolve_env_field(const char *env_name, char *dst, size_t dstlen, int required,
                             const char *missing_msg, char *err, size_t errlen) {
    const char *env = getenv(env_name);
    if (env && env[0] != '\0') {
        if (strlen(env) >= dstlen) {
            char msg[128];
            snprintf(msg, sizeof(msg), "%s is too long", env_name);
            set_err(err, errlen, msg);
            return -1;
        }
        if (strchr(env, '\r') || strchr(env, '\n')) {
            char msg[128];
            snprintf(msg, sizeof(msg), "%s contains invalid control characters", env_name);
            set_err(err, errlen, msg);
            return -1;
        }
        snprintf(dst, dstlen, "%s", env);
        return 0;
    }
    if (required && dst[0] == '\0') {
        set_err(err, errlen, missing_msg);
        return -1;
    }
    return 0;
}

int secret_resolve_all(struct claw_config *cfg, char *err, size_t errlen) {
    if (err && errlen > 0) err[0] = '\0';
    if (!cfg) {
        set_err(err, errlen, "null config");
        return -1;
    }
    if (resolve_env_field("IOT_CLAW_API_KEY", cfg->api_key, sizeof(cfg->api_key), 1,
                          "missing API key: set IOT_CLAW_API_KEY or config api_key",
                          err, errlen) != 0) {
        return -1;
    }
    if (cfg->wechat.enabled &&
        resolve_env_field("IOT_CLAW_WECHAT_TOKEN", cfg->wechat.token, sizeof(cfg->wechat.token), 1,
                          "missing WeChat token: set IOT_CLAW_WECHAT_TOKEN or config wechat.token",
                          err, errlen) != 0) {
        return -1;
    }
    if (cfg->mqtt.enabled &&
        resolve_env_field("IOT_CLAW_MQTT_PASSWORD", cfg->mqtt.password, sizeof(cfg->mqtt.password), 0,
                          "", err, errlen) != 0) {
        return -1;
    }
    return 0;
}

extern char **environ;

static void scrub_secret_from_environ(const char *secret) {
    if (!secret || !secret[0]) return;
    for (char **e = environ; e && *e; e++) {
        char *eq = strchr(*e, '=');
        if (!eq) continue;
        char *val = eq + 1;
        if (strstr(val, secret)) {
            memset(val, 0, strlen(val));
        }
    }
}

void secret_scrub_env(const struct claw_config *cfg) {
    if (!cfg) return;
    scrub_secret_from_environ(cfg->api_key);
    scrub_secret_from_environ(cfg->wechat.token);
    scrub_secret_from_environ(cfg->mqtt.password);
    unsetenv("IOT_CLAW_API_KEY");
    unsetenv("IOT_CLAW_WECHAT_TOKEN");
    unsetenv("IOT_CLAW_MQTT_PASSWORD");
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
