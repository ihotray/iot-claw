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
    const char *env_api_key = getenv("IOT_CLAW_API_KEY");
    int has_env_api_key = (env_api_key && env_api_key[0] != '\0');
    int require_api_key = !cfg->gateway.enabled;
    if (resolve_env_field("IOT_CLAW_API_KEY", cfg->api_key, sizeof(cfg->api_key), require_api_key,
                          "missing API key: set IOT_CLAW_API_KEY or config api_key",
                          err, errlen) != 0) {
        return -1;
    }
    if (has_env_api_key && cfg->api_key[0] != '\0' && cfg->model_count > 0) {
        /* Environment key always overrides the active model, including after config_sync. */
        size_t active = config_model_target_index(cfg);
        snprintf(cfg->models[active].api_key, sizeof(cfg->models[active].api_key), "%s", cfg->api_key);
    }
    if (cfg->gateway.enabled &&
        resolve_env_field("IOT_CLAW_GATEWAY_TOKEN", cfg->gateway.auth_token,
                          sizeof(cfg->gateway.auth_token), 0, "", err, errlen) != 0) {
        return -1;
    }
    const char *wx_env = getenv("IOT_CLAW_WECHAT_TOKEN");
    /* A stored binding belongs to its stored token, not an injected replacement. */
    if (cfg->wechat.enabled && wx_env && *wx_env && strcmp(wx_env, cfg->wechat.token) != 0) {
        cfg->wechat.account_id[0] = 0;
        cfg->wechat.token_overridden = 1;
    }
    if (cfg->wechat.enabled && !config_valid_wechat_token(wx_env && *wx_env ? wx_env : cfg->wechat.token)) {
        /* Keep the gateway available for re-binding without using a malformed credential. */
        if (!cfg->gateway.enabled) {
            set_err(err, errlen, "missing or invalid WeChat token");
            return -1;
        }
        cfg->wechat.enabled = 0;
        cfg->wechat.token[0] = 0;
        cfg->wechat.account_id[0] = 0;
    }
    if (cfg->wechat.enabled &&
        resolve_env_field("IOT_CLAW_WECHAT_TOKEN", cfg->wechat.token, sizeof(cfg->wechat.token), 1,
                          "missing WeChat token: set IOT_CLAW_WECHAT_TOKEN or config wechat.token",
                          err, errlen) != 0) {
        return -1;
    }
    if (cfg->wecom.enabled &&
        resolve_env_field("IOT_CLAW_WECOM_SECRET", cfg->wecom.secret, sizeof(cfg->wecom.secret), 1,
                          "missing WeCom secret: set IOT_CLAW_WECOM_SECRET or config wecom.secret",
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

static void scrub_env_name(const char *name) {
    if (name) unsetenv(name);
}

void secret_scrub_env(const struct claw_config *cfg) {
    (void)cfg;
    scrub_env_name("IOT_CLAW_API_KEY");
    scrub_env_name("IOT_CLAW_WECHAT_TOKEN");
    scrub_env_name("IOT_CLAW_WECOM_SECRET");
    scrub_env_name("IOT_CLAW_MQTT_PASSWORD");
    scrub_env_name("IOT_CLAW_GATEWAY_TOKEN");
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
