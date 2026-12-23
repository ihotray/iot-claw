#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "utils/cJSON.h"
#include "utils/fs_util.h"

#define CONFIG_MAX_FILE_BYTES (1024L * 1024L)

static void set_err(char *err, size_t errlen, const char *msg) {
    if (err && errlen > 0) {
        snprintf(err, errlen, "%s", msg);
    }
}

int config_mqtt_topic_matches(const char *filter, const char *topic) {
    if (!filter || !topic) return 0;
    const char *f = filter;
    const char *t = topic;
    while (*f) {
        if (*f == '#') return 1;
        if (*f == '/' && f[1] == '#' && f[2] == '\0' && *t == '\0') return 1;
        if (*f == '+') {
            while (*t && *t != '/') t++;
            f++;
            if (*f == '/' && f[1] == '#' && f[2] == '\0' && *t == '\0') return 1;
            if (*f == '/' && *t == '/') {
                f++;
                t++;
            }
            continue;
        }
        if (*t != *f) return 0;
        f++;
        t++;
    }
    return *t == '\0';
}

void config_defaults(struct claw_config *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    snprintf(cfg->model, sizeof(cfg->model), "%s", "gpt-4o-mini");
    snprintf(cfg->api_base, sizeof(cfg->api_base), "%s", "https://api.openai.com/v1");
    snprintf(cfg->workspace, sizeof(cfg->workspace), "%s", "./workspace");
    cfg->tui.enabled = 1;
    snprintf(cfg->tui.session, sizeof(cfg->tui.session), "%s", "tui");
    cfg->max_tool_iterations = 128;
    cfg->max_history_messages = 128;
    cfg->max_history_bytes = 65536;
    cfg->request_timeout_sec = 60;
    cfg->shell.enabled = 1;
    cfg->shell.timeout_sec = 600;
    cfg->shell.max_output_bytes = 65536;
    static const char *const default_deny[] = {
        "rm -rf", "rm -fr", "mkfs", "dd if=",
        "/dev/sd", "/dev/nvme", "/dev/mmcblk",
        "shutdown", "reboot", "poweroff", "halt", ":(){ :|:& };:",
    };
    cfg->shell.deny_pattern_count = sizeof(default_deny) / sizeof(default_deny[0]);
    for (size_t i = 0; i < cfg->shell.deny_pattern_count; i++) {
        snprintf(cfg->shell.deny_patterns[i], SHELL_DENY_PATTERN_MAX, "%s", default_deny[i]);
    }

    cfg->mqtt.enabled = 0;
    snprintf(cfg->mqtt.client_id, sizeof(cfg->mqtt.client_id), "%s", "iot-claw");
    snprintf(cfg->mqtt.req_topic, sizeof(cfg->mqtt.req_topic), "%s", "iot-claw/request");
    snprintf(cfg->mqtt.resp_topic, sizeof(cfg->mqtt.resp_topic), "%s", "iot-claw/response");
    cfg->mqtt.qos = 1;
    cfg->mqtt.keepalive = 30;
    snprintf(cfg->mqtt.session, sizeof(cfg->mqtt.session), "%s", "mqtt");

    cfg->wechat.enabled = 0;
    snprintf(cfg->wechat.base_url, sizeof(cfg->wechat.base_url), "%s", "https://ilinkai.weixin.qq.com");
    cfg->wechat.poll_timeout_sec = 35;
    snprintf(cfg->wechat.session, sizeof(cfg->wechat.session), "%s", "wechat");

    cfg->wecom.enabled = 0;
    snprintf(cfg->wecom.url, sizeof(cfg->wecom.url), "%s", "wss://openws.work.weixin.qq.com");
    snprintf(cfg->wecom.session, sizeof(cfg->wecom.session), "%s", "wecom");

    cfg->gateway.enabled = 0;
    snprintf(cfg->gateway.listen, sizeof(cfg->gateway.listen), "%s", "127.0.0.1:19980");
}

static char *read_entire_file(const char *path, size_t *out_len, char *err, size_t errlen) {
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT) return NULL;
        set_err(err, errlen, "cannot open config file");
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        set_err(err, errlen, "config file is not a regular file");
        return NULL;
    }
    if (st.st_size < 0) {
        close(fd);
        set_err(err, errlen, "cannot stat config file");
        return NULL;
    }
    if (st.st_size > CONFIG_MAX_FILE_BYTES) {
        close(fd);
        set_err(err, errlen, "config file is too large");
        return NULL;
    }
    size_t size = (size_t)st.st_size;
    char *buf = (char *)malloc(size + 1);
    if (!buf) {
        close(fd);
        set_err(err, errlen, "out of memory reading config");
        return NULL;
    }
    size_t off = 0;
    while (off < size) {
        ssize_t n = read(fd, buf + off, size - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        off += (size_t)n;
    }
    close(fd);
    if (off != size) {
        free(buf);
        set_err(err, errlen, "cannot read config file");
        return NULL;
    }
    buf[size] = '\0';
    *out_len = size;
    return buf;
}

static int parse_string_field(cJSON *root, const char *name, char *dst, size_t dstlen,
                              char *err, size_t errlen) {
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, name);
    if (!item) return 0;
    if (!cJSON_IsString(item) || !item->valuestring) {
        char msg[128];
        snprintf(msg, sizeof(msg), "config field '%s' must be a string", name);
        set_err(err, errlen, msg);
        return -1;
    }
    if (strlen(item->valuestring) >= dstlen) {
        char msg[128];
        snprintf(msg, sizeof(msg), "config field '%s' is too long", name);
        set_err(err, errlen, msg);
        return -1;
    }
    if (strchr(item->valuestring, '\r') || strchr(item->valuestring, '\n')) {
        char msg[128];
        snprintf(msg, sizeof(msg), "config field '%s' contains invalid control characters", name);
        set_err(err, errlen, msg);
        return -1;
    }
    snprintf(dst, dstlen, "%s", item->valuestring);
    return 0;
}

static int parse_int_field(cJSON *root, const char *name, int *dst, char *err, size_t errlen) {
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, name);
    if (!item) return 0;
    if (!cJSON_IsNumber(item)) {
        char msg[128];
        snprintf(msg, sizeof(msg), "config field '%s' must be a number", name);
        set_err(err, errlen, msg);
        return -1;
    }
    double v = cJSON_GetNumberValue(item);
    if (v < INT_MIN || v > INT_MAX || v != (double)(int)v) {
        char msg[128];
        snprintf(msg, sizeof(msg), "config field '%s' must be an integer", name);
        set_err(err, errlen, msg);
        return -1;
    }
    *dst = (int)v;
    return 0;
}

static int parse_size_field(cJSON *root, const char *name, size_t *dst, char *err, size_t errlen) {
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, name);
    if (!item) return 0;
    if (!cJSON_IsNumber(item)) {
        char msg[128];
        snprintf(msg, sizeof(msg), "config field '%s' must be a number", name);
        set_err(err, errlen, msg);
        return -1;
    }
    double v = cJSON_GetNumberValue(item);
    if (!(v >= 0 && v <= 1e15) || v > (double)SIZE_MAX || v != (double)(size_t)v) {
        char msg[128];
        snprintf(msg, sizeof(msg), "config field '%s' must be a non-negative integer", name);
        set_err(err, errlen, msg);
        return -1;
    }
    *dst = (size_t)v;
    return 0;
}

static int parse_bool_field(cJSON *root, const char *name, int *dst, char *err, size_t errlen) {
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, name);
    if (!item) return 0;
    if (!cJSON_IsBool(item)) {
        char msg[128];
        snprintf(msg, sizeof(msg), "config field '%s' must be a boolean", name);
        set_err(err, errlen, msg);
        return -1;
    }
    *dst = cJSON_IsTrue(item) ? 1 : 0;
    return 0;
}

static int parse_shell(cJSON *root, struct shell_config *shell, char *err, size_t errlen) {
    cJSON *sh = cJSON_GetObjectItemCaseSensitive(root, "shell");
    if (!sh) return 0;
    if (!cJSON_IsObject(sh)) {
        set_err(err, errlen, "config field 'shell' must be an object");
        return -1;
    }
    if (parse_bool_field(sh, "enabled", &shell->enabled, err, errlen) != 0) return -1;
    if (parse_int_field(sh, "timeout_sec", &shell->timeout_sec, err, errlen) != 0) return -1;
    if (parse_size_field(sh, "max_output_bytes", &shell->max_output_bytes, err, errlen) != 0) return -1;
    if (parse_string_field(sh, "cwd", shell->cwd, sizeof(shell->cwd), err, errlen) != 0) return -1;
    cJSON *dp = cJSON_GetObjectItemCaseSensitive(sh, "deny_patterns");
    if (dp) {
        if (!cJSON_IsArray(dp)) {
            set_err(err, errlen, "config field 'shell.deny_patterns' must be an array");
            return -1;
        }
        shell->deny_pattern_count = 0;
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, dp) {
            if (!cJSON_IsString(item) || !item->valuestring || !item->valuestring[0]) {
                set_err(err, errlen, "config field 'shell.deny_patterns' items must be non-empty strings");
                return -1;
            }
            if (strlen(item->valuestring) >= SHELL_DENY_PATTERN_MAX) {
                set_err(err, errlen, "config field 'shell.deny_patterns' item is too long");
                return -1;
            }
            if (shell->deny_pattern_count >= SHELL_MAX_DENY_PATTERNS) {
                set_err(err, errlen, "config field 'shell.deny_patterns' has too many entries");
                return -1;
            }
            snprintf(shell->deny_patterns[shell->deny_pattern_count++],
                     SHELL_DENY_PATTERN_MAX, "%s", item->valuestring);
        }
    }
    return 0;
}

static int parse_tui(cJSON *root, struct tui_config *tui, char *err, size_t errlen) {
    cJSON *obj = cJSON_GetObjectItemCaseSensitive(root, "tui");
    if (!obj) return 0;
    if (!cJSON_IsObject(obj)) {
        set_err(err, errlen, "config field 'tui' must be an object");
        return -1;
    }
    if (parse_bool_field(obj, "enabled", &tui->enabled, err, errlen) != 0) return -1;
    if (parse_string_field(obj, "session", tui->session, sizeof(tui->session), err, errlen) != 0) return -1;
    return 0;
}

static int parse_mqtt(cJSON *root, struct mqtt_config *mqtt, char *err, size_t errlen) {
    cJSON *obj = cJSON_GetObjectItemCaseSensitive(root, "mqtt");
    if (!obj) return 0;
    if (!cJSON_IsObject(obj)) {
        set_err(err, errlen, "config field 'mqtt' must be an object");
        return -1;
    }
    if (parse_bool_field(obj, "enabled", &mqtt->enabled, err, errlen) != 0) return -1;
    if (parse_string_field(obj, "url", mqtt->url, sizeof(mqtt->url), err, errlen) != 0) return -1;
    if (parse_string_field(obj, "client_id", mqtt->client_id, sizeof(mqtt->client_id), err, errlen) != 0) return -1;
    if (parse_string_field(obj, "username", mqtt->username, sizeof(mqtt->username), err, errlen) != 0) return -1;
    if (parse_string_field(obj, "password", mqtt->password, sizeof(mqtt->password), err, errlen) != 0) return -1;
    if (parse_string_field(obj, "req_topic", mqtt->req_topic, sizeof(mqtt->req_topic), err, errlen) != 0) return -1;
    if (parse_string_field(obj, "resp_topic", mqtt->resp_topic, sizeof(mqtt->resp_topic), err, errlen) != 0) return -1;
    if (parse_int_field(obj, "qos", &mqtt->qos, err, errlen) != 0) return -1;
    if (parse_int_field(obj, "keepalive", &mqtt->keepalive, err, errlen) != 0) return -1;
    if (parse_string_field(obj, "session", mqtt->session, sizeof(mqtt->session), err, errlen) != 0) return -1;
    return 0;
}

static int parse_wechat(cJSON *root, struct wechat_config *wechat, char *err, size_t errlen) {
    cJSON *obj = cJSON_GetObjectItemCaseSensitive(root, "wechat");
    if (!obj) return 0;
    if (!cJSON_IsObject(obj)) {
        set_err(err, errlen, "config field 'wechat' must be an object");
        return -1;
    }
    if (parse_bool_field(obj, "enabled", &wechat->enabled, err, errlen) != 0) return -1;
    if (parse_string_field(obj, "base_url", wechat->base_url, sizeof(wechat->base_url), err, errlen) != 0) return -1;
    if (parse_string_field(obj, "token", wechat->token, sizeof(wechat->token), err, errlen) != 0) return -1;
    if (parse_string_field(obj, "account_id", wechat->account_id, sizeof(wechat->account_id), err, errlen) != 0) return -1;
    if (parse_string_field(obj, "pending_cleanup", wechat->pending_cleanup,
                           sizeof(wechat->pending_cleanup), err, errlen) != 0) return -1;
    if (wechat->pending_cleanup[0] && (strlen(wechat->pending_cleanup) != 192 ||
        strspn(wechat->pending_cleanup, "0123456789abcdef") != 192)) {
        set_err(err, errlen, "invalid wechat.pending_cleanup");
        return -1;
    }
    if (parse_int_field(obj, "poll_timeout_sec", &wechat->poll_timeout_sec, err, errlen) != 0) return -1;
    if (parse_string_field(obj, "session", wechat->session, sizeof(wechat->session), err, errlen) != 0) return -1;
    return 0;
}

static int parse_wecom(cJSON *root, struct wecom_config *wecom, char *err, size_t errlen) {
    cJSON *obj = cJSON_GetObjectItemCaseSensitive(root, "wecom");
    if (!obj) return 0;
    if (!cJSON_IsObject(obj)) {
        set_err(err, errlen, "config field 'wecom' must be an object");
        return -1;
    }
    if (parse_bool_field(obj, "enabled", &wecom->enabled, err, errlen) != 0) return -1;
    if (parse_string_field(obj, "url", wecom->url, sizeof(wecom->url), err, errlen) != 0) return -1;
    if (parse_string_field(obj, "bot_id", wecom->bot_id, sizeof(wecom->bot_id), err, errlen) != 0) return -1;
    if (parse_string_field(obj, "secret", wecom->secret, sizeof(wecom->secret), err, errlen) != 0) return -1;
    if (parse_string_field(obj, "session", wecom->session, sizeof(wecom->session), err, errlen) != 0) return -1;
    return 0;
}

static int parse_gateway(cJSON *root, struct gateway_config *gw, char *err, size_t errlen) {
    cJSON *obj = cJSON_GetObjectItemCaseSensitive(root, "gateway");
    if (!obj) return 0;
    if (!cJSON_IsObject(obj)) {
        set_err(err, errlen, "config field 'gateway' must be an object");
        return -1;
    }
    if (parse_bool_field(obj, "enabled", &gw->enabled, err, errlen) != 0) return -1;
    if (parse_string_field(obj, "listen", gw->listen, sizeof(gw->listen), err, errlen) != 0) return -1;
    if (parse_string_field(obj, "auth_token", gw->auth_token, sizeof(gw->auth_token), err, errlen) != 0) return -1;
    if (parse_string_field(obj, "skill_signing_key", gw->skill_signing_key,
                           sizeof(gw->skill_signing_key), err, errlen) != 0) return -1;
    if (parse_string_field(obj, "prompt_signing_key", gw->prompt_signing_key,
                           sizeof(gw->prompt_signing_key), err, errlen) != 0) return -1;
    return 0;
}

static int parse_str_array(cJSON *obj, const char *key, char *dst, size_t stride,
                           size_t max_items, size_t *out_count, char *err, size_t errlen) {
    cJSON *arr = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!arr) return 0;
    if (!cJSON_IsArray(arr)) {
        char msg[128];
        snprintf(msg, sizeof(msg), "config field 'security.%s' must be an array", key);
        set_err(err, errlen, msg);
        return -1;
    }
    *out_count = 0;
    const cJSON *item = NULL;
    size_t index = 0;
    cJSON_ArrayForEach(item, arr) {
        index++;
        const char *s = cJSON_IsString(item) ? item->valuestring : NULL;
        if (!s || !s[strspn(s, " \t\r\n")]) {
            /* Older releases ignored placeholders in the original three lists. */
            if (!strcmp(key, "commands_allow") || !strcmp(key, "commands_deny") ||
                !strcmp(key, "prompt_guard")) continue;
            char msg[128];
            snprintf(msg, sizeof(msg), "security.%s[%zu] must be a non-empty string", key, index - 1);
            set_err(err, errlen, msg);
            return -1;
        }
        if (strlen(item->valuestring) >= stride || *out_count >= max_items) {
            char msg[128];
            snprintf(msg, sizeof(msg), "config field 'security.%s' entry too long or too many", key);
            set_err(err, errlen, msg);
            return -1;
        }
        snprintf(dst + (*out_count) * stride, stride, "%s", item->valuestring);
        (*out_count)++;
    }
    return 0;
}

static int parse_security(cJSON *root, struct security_config *sec, char *err, size_t errlen) {
    cJSON *obj = cJSON_GetObjectItemCaseSensitive(root, "security");
    if (!obj) return 0;
    if (!cJSON_IsObject(obj)) {
        set_err(err, errlen, "config field 'security' must be an object");
        return -1;
    }
    if (parse_bool_field(obj, "roles_enabled", &sec->roles_enabled, err, errlen) != 0) return -1;
    sec->user_tools_configured = cJSON_GetObjectItemCaseSensitive(obj, "tools_user_allow") != NULL;
    if (sec->user_tools_configured || cJSON_GetObjectItemCaseSensitive(obj, "commands_user_allow") ||
        cJSON_GetObjectItemCaseSensitive(obj, "channels_role")) sec->roles_enabled = 1;
    if (parse_str_array(obj, "tools_user_allow", &sec->tools_user_allow[0][0],
                        SHELL_DENY_PATTERN_MAX, SECURITY_MAX_RULES,
                        &sec->tools_user_allow_count, err, errlen) != 0) return -1;
    if (parse_str_array(obj, "commands_allow", &sec->commands_allow[0][0],
                        SHELL_DENY_PATTERN_MAX, SECURITY_MAX_RULES,
                        &sec->commands_allow_count, err, errlen) != 0) return -1;
    if (parse_str_array(obj, "commands_user_allow", &sec->commands_user_allow[0][0],
                        SHELL_DENY_PATTERN_MAX, SECURITY_MAX_RULES,
                        &sec->commands_user_allow_count, err, errlen) != 0) return -1;
    if (parse_str_array(obj, "commands_deny", &sec->commands_deny[0][0],
                        SHELL_DENY_PATTERN_MAX, SECURITY_MAX_RULES,
                        &sec->commands_deny_count, err, errlen) != 0) return -1;
    if (parse_str_array(obj, "prompt_guard", &sec->prompt_guard[0][0],
                        SECURITY_RULE_MAX, SECURITY_MAX_RULES,
                        &sec->prompt_guard_count, err, errlen) != 0) return -1;
    if (parse_str_array(obj, "channels_role", &sec->channels_role[0][0],
                        SHELL_DENY_PATTERN_MAX, SECURITY_MAX_ROLES,
                        &sec->channels_role_count, err, errlen) != 0) return -1;
    return 0;
}

static int parse_model_list(cJSON *root, struct claw_config *cfg, char *err, size_t errlen) {
    cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "model_list");
    if (!arr) return 0;
    if (!cJSON_IsArray(arr)) {
        set_err(err, errlen, "config field 'model_list' must be an array");
        return -1;
    }
    cfg->model_count = 0;
    cJSON *item = NULL;
    cJSON_ArrayForEach(item, arr) {
        if (!cJSON_IsObject(item)) {
            set_err(err, errlen, "config field 'model_list' items must be objects");
            return -1;
        }
        if (cfg->model_count >= CLAW_MAX_MODELS) {
            set_err(err, errlen, "config field 'model_list' has too many entries");
            return -1;
        }
        struct model_config *m = &cfg->models[cfg->model_count];
        memset(m, 0, sizeof(*m));
        snprintf(m->provider, sizeof(m->provider), "%s", "openai");
        m->enabled = 1;
        if (parse_string_field(item, "model_name", m->model_name, sizeof(m->model_name), err, errlen) != 0 ||
            parse_string_field(item, "model", m->model, sizeof(m->model), err, errlen) != 0 ||
            parse_string_field(item, "provider", m->provider, sizeof(m->provider), err, errlen) != 0 ||
            parse_string_field(item, "api_base", m->api_base, sizeof(m->api_base), err, errlen) != 0 ||
            parse_string_field(item, "api_key", m->api_key, sizeof(m->api_key), err, errlen) != 0 ||
            parse_bool_field(item, "enabled", &m->enabled, err, errlen) != 0) {
            return -1;
        }
        if (m->model_name[0] == '\0' && m->model[0] != '\0') {
            memcpy(m->model_name, m->model, sizeof(m->model_name));
            m->model_name[sizeof(m->model_name) - 1] = '\0';
        }
        cfg->model_count++;
    }
    return 0;
}

static int model_is_usable(const struct model_config *m) {
    return m && m->enabled && m->model[0] != '\0' && m->api_base[0] != '\0' && m->api_key[0] != '\0';
}

size_t config_active_model_index(const struct claw_config *cfg) {
    if (!cfg || cfg->model_count == 0) return 0;
    for (size_t i = 0; i < cfg->model_count; i++) {
        if (model_is_usable(&cfg->models[i])) return i;
    }
    return cfg->model_count;
}

/* Before resolving environment keys we may only have a placeholder. */
size_t config_model_target_index(const struct claw_config *cfg) {
    if (!cfg) return 0;
    size_t active = config_active_model_index(cfg);
    if (active < cfg->model_count) return active;
    for (size_t i = 0; i < cfg->model_count; i++) {
        if (cfg->models[i].enabled) return i;
    }
    return 0;
}

void config_sync_active_model(struct claw_config *cfg) {
    if (!cfg) return;
    if (cfg->model_count == 0) {
        struct model_config *m = &cfg->models[0];
        memset(m, 0, sizeof(*m));
        snprintf(m->model_name, sizeof(m->model_name), "%s", cfg->model);
        snprintf(m->model, sizeof(m->model), "%s", cfg->model);
        snprintf(m->provider, sizeof(m->provider), "%s", "openai");
        snprintf(m->api_base, sizeof(m->api_base), "%s", cfg->api_base);
        snprintf(m->api_key, sizeof(m->api_key), "%s", cfg->api_key);
        m->enabled = 1;
        cfg->model_count = 1;
        return;
    }
    const struct model_config *active = &cfg->models[config_model_target_index(cfg)];
    if (active->model[0]) {
        memcpy(cfg->model, active->model, sizeof(cfg->model));
        cfg->model[sizeof(cfg->model) - 1] = '\0';
    }
    if (active->api_base[0]) {
        memcpy(cfg->api_base, active->api_base, sizeof(cfg->api_base));
        cfg->api_base[sizeof(cfg->api_base) - 1] = '\0';
    }
    memcpy(cfg->api_key, active->api_key, sizeof(cfg->api_key));
    cfg->api_key[sizeof(cfg->api_key) - 1] = '\0';
}

int config_has_enabled_model(const struct claw_config *cfg) {
    if (!cfg) return 0;
    if (cfg->model_count == 0) {
        return cfg->model[0] != '\0' && cfg->api_base[0] != '\0' && cfg->api_key[0] != '\0';
    }
    return config_active_model_index(cfg) < cfg->model_count;
}

int config_load_file(struct claw_config *cfg, const char *path, char *err, size_t errlen) {
    if (err && errlen > 0) err[0] = '\0';
    if (!cfg) return -1;
    if (!path || !*path) return 0;

    errno = 0;
    size_t len = 0;
    char *text = read_entire_file(path, &len, err, errlen);
    if (!text) {
        if (errno == ENOENT) return 0;
        /* read_entire_file returns NULL for ENOENT without setting error */
        if (err && errlen > 0 && err[0] == '\0') set_err(err, errlen, "cannot open config file");
        return -1;
    }
    (void)len;

    cJSON *root = cJSON_Parse(text);
    free(text);
    if (!root) {
        set_err(err, errlen, "invalid JSON in config file");
        return -1;
    }
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        set_err(err, errlen, "config root must be a JSON object");
        return -1;
    }

    int rc = 0;
    if (parse_string_field(root, "model", cfg->model, sizeof(cfg->model), err, errlen) != 0) rc = -1;
    else if (parse_string_field(root, "api_base", cfg->api_base, sizeof(cfg->api_base), err, errlen) != 0) rc = -1;
    else if (parse_string_field(root, "api_key", cfg->api_key, sizeof(cfg->api_key), err, errlen) != 0) rc = -1;
    else if (parse_string_field(root, "workspace", cfg->workspace, sizeof(cfg->workspace), err, errlen) != 0) rc = -1;
    else if (parse_string_field(root, "sessions_dir", cfg->sessions_dir, sizeof(cfg->sessions_dir), err, errlen) != 0) rc = -1;
    else if (parse_string_field(root, "system_prompt_path", cfg->system_prompt_path, sizeof(cfg->system_prompt_path), err, errlen) != 0) rc = -1;
    else if (parse_string_field(root, "tls_ca_file", cfg->tls_ca_file, sizeof(cfg->tls_ca_file), err, errlen) != 0) rc = -1;
    else if (parse_string_field(root, "session", cfg->tui.session, sizeof(cfg->tui.session), err, errlen) != 0) rc = -1;
    else if (parse_bool_field(root, "tui_enabled", &cfg->tui.enabled, err, errlen) != 0) rc = -1;
    else if (parse_int_field(root, "max_tool_iterations", &cfg->max_tool_iterations, err, errlen) != 0) rc = -1;
    else if (parse_int_field(root, "max_history_messages", &cfg->max_history_messages, err, errlen) != 0) rc = -1;
    else if (parse_size_field(root, "max_history_bytes", &cfg->max_history_bytes, err, errlen) != 0) rc = -1;
    else if (parse_int_field(root, "request_timeout_sec", &cfg->request_timeout_sec, err, errlen) != 0) rc = -1;
    else if (parse_shell(root, &cfg->shell, err, errlen) != 0) rc = -1;
    else if (parse_tui(root, &cfg->tui, err, errlen) != 0) rc = -1;
    else if (parse_mqtt(root, &cfg->mqtt, err, errlen) != 0) rc = -1;
    else if (parse_wechat(root, &cfg->wechat, err, errlen) != 0) rc = -1;
    else if (parse_wecom(root, &cfg->wecom, err, errlen) != 0) rc = -1;
    else if (parse_gateway(root, &cfg->gateway, err, errlen) != 0) rc = -1;
    else if (parse_security(root, &cfg->security, err, errlen) != 0) rc = -1;
    else if (parse_model_list(root, cfg, err, errlen) != 0) rc = -1;

    cJSON_Delete(root);
    if (rc == 0) config_sync_active_model(cfg);
    return rc;
}

/* The wire protocol calls the WeChat channel "weixin". */
static const char *canonical_channel(const char *name) {
    if (!name) return "";
    return strcmp(name, "weixin") == 0 ? "wechat" : name;
}

static int parse_role(const char *entry, char *channel) {
    const char *eq = strchr(entry, '=');
    if (!eq || eq == entry || eq - entry >= SHELL_DENY_PATTERN_MAX) return -1;
    for (const char *p = entry; p < eq; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') ||
              *p == '_' || *p == '-')) return -1;
    }
    memcpy(channel, entry, eq - entry);
    channel[eq - entry] = '\0';
    if (!strcmp(eq + 1, "admin")) return 1;
    if (!strcmp(eq + 1, "user")) return 0;
    return -1;
}

int config_validate_roles(const struct security_config *sec, char *err, size_t errlen) {
    char names[SECURITY_MAX_ROLES][SHELL_DENY_PATTERN_MAX];
    if (sec->tools_user_allow_count > SECURITY_MAX_RULES ||
        sec->channels_role_count > SECURITY_MAX_ROLES ||
        sec->commands_user_allow_count > SECURITY_MAX_RULES) {
        set_err(err, errlen, "too many channel roles or user rules");
        return -1;
    }
    for (size_t i = 0; i < sec->commands_user_allow_count; i++) {
        if (!sec->commands_user_allow[i][0]) {
            set_err(err, errlen, "empty user command rule");
            return -1;
        }
    }
    for (size_t i = 0; i < sec->channels_role_count; i++) {
        if (parse_role(sec->channels_role[i], names[i]) < 0) {
            set_err(err, errlen, "expected channel=admin or channel=user");
            return -1;
        }
        const char *ch = canonical_channel(names[i]);
        /* pico is a reserved legacy transport, not an alias for the local TUI. */
        if (strcmp(ch, "wechat") && strcmp(ch, "wecom") && strcmp(ch, "mqtt") &&
            strcmp(ch, "tui") && strcmp(ch, "pico")) {
            char msg[128];
            snprintf(msg, sizeof(msg), "unknown channel in security.channels_role[%zu]", i);
            set_err(err, errlen, msg);
            return -1;
        }
        for (size_t j = 0; j < i; j++) {
            if (!strcmp(canonical_channel(names[i]), canonical_channel(names[j]))) {
                set_err(err, errlen, "duplicate channel role");
                return -1;
            }
        }
    }
    return 0;
}

int config_roles_enabled(const struct security_config *sec) {
    return sec->roles_enabled || sec->channels_role_count || sec->commands_user_allow_count ||
           sec->user_tools_configured;
}

int config_tool_allowed(const struct security_config *sec, const char *channel, const char *name) {
    if (!config_roles_enabled(sec)) return 1;
    int admin = config_shell_is_admin(sec, channel);
    if (!strcmp(name, "shell") && !(admin ? sec->commands_allow_count : sec->commands_user_allow_count))
        return 0;
    if (admin) return 1;
    if (!sec->user_tools_configured) return !strcmp(name, "shell") || !strcmp(name, "read_file");
    for (size_t i = 0; i < sec->tools_user_allow_count; ++i) {
        if (!strcmp(name, sec->tools_user_allow[i])) return 1;
    }
    return 0;
}

int config_shell_is_admin(const struct security_config *sec, const char *channel) {
    /* Preserve single-list behavior only for configurations without role policies. */
    if (!config_roles_enabled(sec)) return 1;
    for (size_t i = 0; i < sec->channels_role_count; i++) {
        char name[SHELL_DENY_PATTERN_MAX];
        int role = parse_role(sec->channels_role[i], name);
        if (role >= 0 && !strcmp(canonical_channel(channel), canonical_channel(name))) return role;
    }
    return 0;
}

int config_validate(const struct claw_config *cfg, char *err, size_t errlen) {
    if (err && errlen > 0) err[0] = '\0';
    if (!cfg) {
        set_err(err, errlen, "null config");
        return -1;
    }
    if (cfg->model[0] == '\0') {
        set_err(err, errlen, "config 'model' must not be empty");
        return -1;
    }
    if (cfg->api_base[0] == '\0') {
        set_err(err, errlen, "config 'api_base' must not be empty");
        return -1;
    }
    if (strncmp(cfg->api_base, "http://", 7) != 0 &&
        strncmp(cfg->api_base, "https://", 8) != 0) {
        set_err(err, errlen, "config 'api_base' must start with http:// or https://");
        return -1;
    }
    if (strchr(cfg->api_base, '\r') || strchr(cfg->api_base, '\n') ||
        strchr(cfg->api_key, '\r') || strchr(cfg->api_key, '\n')) {
        set_err(err, errlen, "config URL/key contains invalid control characters");
        return -1;
    }
    if (cfg->workspace[0] == '\0') {
        set_err(err, errlen, "config 'workspace' must not be empty");
        return -1;
    }
    if (strchr(cfg->workspace, '\r') || strchr(cfg->workspace, '\n') ||
        strchr(cfg->sessions_dir, '\r') || strchr(cfg->sessions_dir, '\n')) {
        set_err(err, errlen, "config paths contain invalid control characters");
        return -1;
    }
    if (cfg->tui.enabled && cfg->tui.session[0] == '\0') {
        set_err(err, errlen, "config 'tui.session' must not be empty");
        return -1;
    }
    if (cfg->max_tool_iterations < 1 || cfg->max_tool_iterations > 256) {
        set_err(err, errlen, "config 'max_tool_iterations' must be between 1 and 256");
        return -1;
    }
    if (cfg->max_history_messages < 1 || cfg->max_history_messages > 1000) {
        set_err(err, errlen, "config 'max_history_messages' must be between 1 and 1000");
        return -1;
    }
    if (cfg->max_history_bytes < 4096 || cfg->max_history_bytes > 1024 * 1024) {
        set_err(err, errlen, "config 'max_history_bytes' must be between 4096 and 1048576");
        return -1;
    }
    if (cfg->request_timeout_sec < 1 || cfg->request_timeout_sec > 300) {
        set_err(err, errlen, "config 'request_timeout_sec' must be between 1 and 300");
        return -1;
    }
    if (cfg->shell.timeout_sec < 1 || cfg->shell.timeout_sec > 1800) {
        set_err(err, errlen, "config 'shell.timeout_sec' must be between 1 and 1800");
        return -1;
    }
    if (cfg->shell.max_output_bytes < 1 || cfg->shell.max_output_bytes > 512 * 1024) {
        set_err(err, errlen, "config 'shell.max_output_bytes' must be between 1 and 524288");
        return -1;
    }
    if (config_validate_roles(&cfg->security, err, errlen) != 0) return -1;
    if (cfg->shell.cwd[0] != '\0') {
        struct stat st;
        if (stat(cfg->shell.cwd, &st) != 0 || !S_ISDIR(st.st_mode)) {
            set_err(err, errlen, "config 'shell.cwd' must be an existing directory");
            return -1;
        }
    }
    if (!cfg->tui.enabled && !cfg->mqtt.enabled && !cfg->wechat.enabled &&
        !cfg->wecom.enabled && !cfg->gateway.enabled) {
        set_err(err, errlen, "no channel enabled: enable mqtt/wechat/wecom/gateway in config or pass tui for TUI mode");
        return -1;
    }
    if (cfg->gateway.enabled && cfg->gateway.listen[0] == '\0') {
        set_err(err, errlen, "config 'gateway.listen' must not be empty when gateway is enabled");
        return -1;
    }
    if (cfg->mqtt.enabled) {
        if (cfg->mqtt.url[0] == '\0') {
            set_err(err, errlen, "config 'mqtt.url' must not be empty when mqtt is enabled");
            return -1;
        }
        if (strncmp(cfg->mqtt.url, "mqtt://", 7) != 0 &&
            strncmp(cfg->mqtt.url, "mqtts://", 8) != 0) {
            set_err(err, errlen, "config 'mqtt.url' must start with mqtt:// or mqtts://");
            return -1;
        }
        if (cfg->mqtt.req_topic[0] == '\0' || cfg->mqtt.resp_topic[0] == '\0') {
            set_err(err, errlen, "config 'mqtt.req_topic' and 'mqtt.resp_topic' must not be empty");
            return -1;
        }
        if (cfg->mqtt.resp_topic[0] == '$' ||
            strchr(cfg->mqtt.resp_topic, '#') || strchr(cfg->mqtt.resp_topic, '+')) {
            set_err(err, errlen, "config 'mqtt.resp_topic' must be a valid concrete publish topic");
            return -1;
        }
        if (config_mqtt_topic_matches(cfg->mqtt.req_topic, cfg->mqtt.resp_topic)) {
            set_err(err, errlen, "config 'mqtt.resp_topic' must not match 'mqtt.req_topic'");
            return -1;
        }
        if (cfg->mqtt.qos < 0 || cfg->mqtt.qos > 1) {
            set_err(err, errlen, "config 'mqtt.qos' must be 0 or 1");
            return -1;
        }
        if (cfg->mqtt.keepalive < 0 || cfg->mqtt.keepalive > 3600) {
            set_err(err, errlen, "config 'mqtt.keepalive' must be between 0 and 3600");
            return -1;
        }
        if (cfg->mqtt.session[0] == '\0') {
            set_err(err, errlen, "config 'mqtt.session' must not be empty");
            return -1;
        }
    }
    if (cfg->wechat.enabled) {
        if (cfg->wechat.base_url[0] == '\0') {
            set_err(err, errlen, "config 'wechat.base_url' must not be empty when wechat is enabled");
            return -1;
        }
        if (strncmp(cfg->wechat.base_url, "http://", 7) != 0 &&
            strncmp(cfg->wechat.base_url, "https://", 8) != 0) {
            set_err(err, errlen, "config 'wechat.base_url' must start with http:// or https://");
            return -1;
        }
        if (cfg->wechat.poll_timeout_sec < 1 || cfg->wechat.poll_timeout_sec > 300) {
            set_err(err, errlen, "config 'wechat.poll_timeout_sec' must be between 1 and 300");
            return -1;
        }
        if (cfg->wechat.session[0] == '\0') {
            set_err(err, errlen, "config 'wechat.session' must not be empty");
            return -1;
        }
    }
    if (cfg->wecom.enabled) {
        if (cfg->wecom.url[0] == '\0') {
            set_err(err, errlen, "config 'wecom.url' must not be empty when wecom is enabled");
            return -1;
        }
        if (strncmp(cfg->wecom.url, "ws://", 5) != 0 &&
            strncmp(cfg->wecom.url, "wss://", 6) != 0) {
            set_err(err, errlen, "config 'wecom.url' must start with ws:// or wss://");
            return -1;
        }
        if (cfg->wecom.bot_id[0] == '\0') {
            set_err(err, errlen, "config 'wecom.bot_id' must not be empty when wecom is enabled");
            return -1;
        }
        if (cfg->wecom.session[0] == '\0') {
            set_err(err, errlen, "config 'wecom.session' must not be empty");
            return -1;
        }
    }
    return 0;
}

static int set_json_string(cJSON *obj, const char *key, const char *val) {
    cJSON *str = cJSON_CreateString(val);
    if (!str) return -1;
    if (cJSON_GetObjectItemCaseSensitive(obj, key)) {
        if (!cJSON_ReplaceItemInObjectCaseSensitive(obj, key, str)) {
            cJSON_Delete(str);
            return -1;
        }
    } else if (!cJSON_AddItemToObject(obj, key, str)) {
        cJSON_Delete(str);
        return -1;
    }
    return 0;
}

static int set_json_bool(cJSON *obj, const char *key, int val) {
    cJSON *b = cJSON_CreateBool(val ? 1 : 0);
    if (!b) return -1;
    if (cJSON_GetObjectItemCaseSensitive(obj, key)) {
        if (!cJSON_ReplaceItemInObjectCaseSensitive(obj, key, b)) {
            cJSON_Delete(b);
            return -1;
        }
    } else if (!cJSON_AddItemToObject(obj, key, b)) {
        cJSON_Delete(b);
        return -1;
    }
    return 0;
}

static int write_all_fd(int fd, const char *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static int save_json_atomic(const char *path, cJSON *root, char *err, size_t errlen) {
    char *printed = cJSON_Print(root);
    if (!printed) {
        set_err(err, errlen, "failed to serialize config JSON");
        return -1;
    }

    /* The loader limit includes the newline appended to the JSON. */
    size_t len = strlen(printed);
    if (len >= CONFIG_MAX_FILE_BYTES) {
        free(printed);
        set_err(err, errlen, "config file is too large");
        return -1;
    }

    char tmp_path[1024];
    int tn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.XXXXXX", path);
    if (tn < 0 || (size_t)tn >= sizeof(tmp_path)) {
        free(printed);
        set_err(err, errlen, "config path is too long");
        return -1;
    }

    int fd = mkstemp(tmp_path);
    if (fd < 0) {
        free(printed);
        set_err(err, errlen, "cannot create temporary config file");
        return -1;
    }
    int write_err = (fchmod(fd, 0600) != 0 ||
                     write_all_fd(fd, printed, len) != 0 ||
                     write_all_fd(fd, "\n", 1) != 0 ||
                     fsync(fd) != 0);
    int close_err = (close(fd) != 0);
    free(printed);
    if (write_err || close_err) {
        unlink(tmp_path);
        set_err(err, errlen, "failed to write config file");
        return -1;
    }
    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        set_err(err, errlen, "failed to replace config file");
        return -1;
    }
    return fs_sync_parent(path) == 0 ? 0 : CONFIG_SYNC_PENDING;
}

int config_save_committed(int result, int *sync_pending) {
    /* A failed write cannot cancel an earlier outstanding directory sync. */
    if (result < 0) return 0;
    if (result == CONFIG_SYNC_PENDING && (!sync_pending || !*sync_pending))
        fprintf(stderr, "iot-claw: config replaced, directory sync pending\n");
    if (sync_pending) *sync_pending = result == CONFIG_SYNC_PENDING;
    return 1;
}

static cJSON *load_or_create_config_json(const char *path, char *err, size_t errlen) {
    char read_err[256];
    read_err[0] = '\0';
    size_t raw_len = 0;
    char *raw = read_entire_file(path, &raw_len, read_err, sizeof(read_err));
    if (raw) {
        cJSON *root = cJSON_ParseWithLength(raw, raw_len);
        free(raw);
        if (!root || !cJSON_IsObject(root)) {
            cJSON_Delete(root);
            set_err(err, errlen, "existing config file is not a valid JSON object");
            return NULL;
        }
        return root;
    }
    if (read_err[0] != '\0') {
        set_err(err, errlen, read_err);
        return NULL;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        set_err(err, errlen, "out of memory creating config JSON");
        return NULL;
    }
    return root;
}

int config_valid_wechat_token(const char *token) {
    if (!token || !*token || strlen(token) >= sizeof(((struct wechat_config *)0)->token)) return 0;
    for (const unsigned char *p = (const unsigned char *)token; *p; p++) {
        if (*p <= 0x20 || *p == 0x7f) return 0;
    }
    return 1;
}

int config_save_wechat_credentials(const char *path, const char *token, const char *base_url,
                                   const char *account_id, char *err, size_t errlen) {
    if (!path || !path[0]) {
        set_err(err, errlen, "config path is empty");
        return -1;
    }
    if (!config_valid_wechat_token(token)) {
        set_err(err, errlen, "invalid wechat token");
        return -1;
    }
    if (account_id && strlen(account_id) >= sizeof(((struct wechat_config *)0)->account_id)) {
        set_err(err, errlen, "wechat account_id is too long");
        return -1;
    }
    if (base_url && base_url[0]) {
        if (strlen(base_url) >= sizeof(((struct wechat_config *)0)->base_url)) {
            set_err(err, errlen, "wechat base_url is too long");
            return -1;
        }
        if (strncmp(base_url, "http://", 7) != 0 &&
            strncmp(base_url, "https://", 8) != 0) {
            set_err(err, errlen, "wechat base_url must start with http:// or https://");
            return -1;
        }
    }

    cJSON *root = load_or_create_config_json(path, err, errlen);
    if (!root) return -1;

    cJSON *wx = cJSON_GetObjectItemCaseSensitive(root, "wechat");
    if (!wx) {
        wx = cJSON_CreateObject();
        if (!wx || !cJSON_AddItemToObject(root, "wechat", wx)) {
            cJSON_Delete(wx);
            cJSON_Delete(root);
            set_err(err, errlen, "out of memory updating wechat config");
            return -1;
        }
    } else if (!cJSON_IsObject(wx)) {
        cJSON_Delete(root);
        set_err(err, errlen, "config 'wechat' must be a JSON object");
        return -1;
    }

    if (set_json_string(wx, "token", token) != 0 ||
        set_json_string(wx, "account_id", account_id ? account_id : "") != 0 ||
        (base_url && base_url[0] && set_json_string(wx, "base_url", base_url) != 0)) {
        cJSON_Delete(root);
        set_err(err, errlen, "out of memory setting wechat credentials");
        return -1;
    }

    int rc = save_json_atomic(path, root, err, errlen);
    cJSON_Delete(root);
    return rc;
}

/* Preserve credentials changed by the login CLI after an interrupted unbind. */
int config_finish_wechat_cleanup(const char *path, const char *pending, char *err, size_t errlen) {
    cJSON *root = load_or_create_config_json(path, err, errlen);
    if (!root) return -1;
    cJSON *wx = cJSON_GetObjectItemCaseSensitive(root, "wechat");
    const cJSON *marker = cJSON_GetObjectItemCaseSensitive(wx, "pending_cleanup");
    if (!cJSON_IsString(marker) || strcmp(marker->valuestring, pending) != 0) {
        cJSON_Delete(root);
        set_err(err, errlen, "WeChat cleanup state changed, restart with the current configuration");
        return -1;
    }
    cJSON_DeleteItemFromObjectCaseSensitive(wx, "pending_cleanup");
    int rc = save_json_atomic(path, root, err, errlen);
    cJSON_Delete(root);
    return rc;
}

int config_save_wechat_binding(const char *path, int enabled, const char *token,
                               const char *base_url, const char *account_id, const char *pending_cleanup,
                               char *err, size_t errlen) {
    if (!path || !path[0]) {
        set_err(err, errlen, "config path is empty");
        return -1;
    }
    if ((enabled || (token && *token)) && !config_valid_wechat_token(token)) {
        set_err(err, errlen, "invalid wechat token");
        return -1;
    }
    if (account_id && strlen(account_id) >= sizeof(((struct wechat_config *)0)->account_id)) {
        set_err(err, errlen, "wechat account_id is too long");
        return -1;
    }
    if (base_url && base_url[0]) {
        if (strlen(base_url) >= sizeof(((struct wechat_config *)0)->base_url)) {
            set_err(err, errlen, "wechat base_url is too long");
            return -1;
        }
        if (strncmp(base_url, "http://", 7) != 0 &&
            strncmp(base_url, "https://", 8) != 0) {
            set_err(err, errlen, "wechat base_url must start with http:// or https://");
            return -1;
        }
    }

    cJSON *root = load_or_create_config_json(path, err, errlen);
    if (!root) return -1;

    cJSON *wx = cJSON_GetObjectItemCaseSensitive(root, "wechat");
    if (!wx) {
        wx = cJSON_CreateObject();
        if (!wx || !cJSON_AddItemToObject(root, "wechat", wx)) {
            cJSON_Delete(wx);
            cJSON_Delete(root);
            set_err(err, errlen, "out of memory updating wechat config");
            return -1;
        }
    } else if (!cJSON_IsObject(wx)) {
        cJSON_Delete(root);
        set_err(err, errlen, "config 'wechat' must be a JSON object");
        return -1;
    }

    cJSON_DeleteItemFromObjectCaseSensitive(wx, "pending_cleanup");
    if (pending_cleanup && pending_cleanup[0] &&
        !cJSON_AddStringToObject(wx, "pending_cleanup", pending_cleanup)) {
        cJSON_Delete(root);
        set_err(err, errlen, "failed to prepare WeChat cleanup");
        return -1;
    }
    if (set_json_bool(wx, "enabled", enabled ? 1 : 0) != 0 ||
        set_json_string(wx, "token", token ? token : "") != 0 ||
        set_json_string(wx, "account_id", account_id ? account_id : "") != 0 ||
        (base_url && base_url[0] && set_json_string(wx, "base_url", base_url) != 0)) {
        cJSON_Delete(root);
        set_err(err, errlen, "out of memory setting wechat binding");
        return -1;
    }

    int rc = save_json_atomic(path, root, err, errlen);
    cJSON_Delete(root);
    return rc;
}

int config_save_models(const char *path, const struct claw_config *cfg,
                       const char *env_api_key, char *err, size_t errlen) {
    if (!path || !path[0] || !cfg) {
        set_err(err, errlen, "invalid config save arguments");
        return -1;
    }
    cJSON *root = load_or_create_config_json(path, err, errlen);
    if (!root) return -1;

    const cJSON *old_api_key_j = cJSON_GetObjectItemCaseSensitive(root, "api_key");
    const char *old_api_key = (cJSON_IsString(old_api_key_j) && old_api_key_j->valuestring)
                                  ? old_api_key_j->valuestring
                                  : NULL;
    const cJSON *old_model_list = cJSON_GetObjectItemCaseSensitive(root, "model_list");
    int env_key_active = env_api_key && env_api_key[0];

    cJSON *arr = cJSON_CreateArray();
    if (!arr) {
        cJSON_Delete(root);
        set_err(err, errlen, "out of memory creating model_list");
        return -1;
    }
    for (size_t i = 0; i < cfg->model_count; i++) {
        const struct model_config *m = &cfg->models[i];
        cJSON *obj = cJSON_CreateObject();
        if (!obj) {
            cJSON_Delete(arr);
            cJSON_Delete(root);
            set_err(err, errlen, "out of memory creating model entry");
            return -1;
        }
        const char *key_to_save = m->api_key;
        if (env_key_active && key_to_save && strcmp(key_to_save, env_api_key) == 0) {
            key_to_save = "";
            int found_old = 0;
            if (cJSON_IsArray(old_model_list)) {
                const cJSON *old = NULL;
                cJSON_ArrayForEach(old, old_model_list) {
                    if (!cJSON_IsObject(old)) continue;
                    const cJSON *oname = cJSON_GetObjectItemCaseSensitive(old, "model_name");
                    if (!cJSON_IsString(oname) || !oname->valuestring ||
                        strcmp(oname->valuestring, m->model_name) != 0) continue;
                    const cJSON *okey = cJSON_GetObjectItemCaseSensitive(old, "api_key");
                    if (cJSON_IsString(okey) && okey->valuestring &&
                        strcmp(okey->valuestring, env_api_key) != 0) {
                        key_to_save = okey->valuestring;
                        found_old = 1;
                    }
                    break;
                }
            }
            if (!found_old && old_api_key && strcmp(old_api_key, env_api_key) != 0) {
                key_to_save = old_api_key;
            }
        }
        cJSON_AddStringToObject(obj, "model_name", m->model_name);
        cJSON_AddStringToObject(obj, "model", m->model);
        cJSON_AddStringToObject(obj, "provider", m->provider[0] ? m->provider : "openai");
        cJSON_AddStringToObject(obj, "api_base", m->api_base);
        cJSON_AddStringToObject(obj, "api_key", key_to_save ? key_to_save : "");
        cJSON_AddBoolToObject(obj, "enabled", m->enabled ? 1 : 0);
        cJSON_AddItemToArray(arr, obj);
    }

    if (cJSON_GetObjectItemCaseSensitive(root, "model_list")) {
        if (!cJSON_ReplaceItemInObjectCaseSensitive(root, "model_list", arr)) {
            cJSON_Delete(arr);
            cJSON_Delete(root);
            set_err(err, errlen, "out of memory updating model_list");
            return -1;
        }
    } else if (!cJSON_AddItemToObject(root, "model_list", arr)) {
        cJSON_Delete(arr);
        cJSON_Delete(root);
        set_err(err, errlen, "out of memory adding model_list");
        return -1;
    }

    const char *top_key = cfg->api_key;
    if (env_key_active && top_key && strcmp(top_key, env_api_key) == 0) {
        top_key = (old_api_key && strcmp(old_api_key, env_api_key) != 0) ? old_api_key : "";
    }
    if (set_json_string(root, "model", cfg->model) != 0 ||
        set_json_string(root, "api_base", cfg->api_base) != 0 ||
        set_json_string(root, "api_key", top_key ? top_key : "") != 0) {
        cJSON_Delete(root);
        set_err(err, errlen, "out of memory updating active model fields");
        return -1;
    }

    int rc = save_json_atomic(path, root, err, errlen);
    cJSON_Delete(root);
    return rc;
}

static int add_str_array_to_json(cJSON *obj, const char *key, const char *src,
                                 size_t stride, size_t count) {
    cJSON *arr = cJSON_CreateArray();
    if (!arr) return -1;
    for (size_t i = 0; i < count; i++) {
        cJSON *s = cJSON_CreateString(src + i * stride);
        if (!s || !cJSON_AddItemToArray(arr, s)) {
            cJSON_Delete(s);
            cJSON_Delete(arr);
            return -1;
        }
    }
    if (cJSON_GetObjectItemCaseSensitive(obj, key)) {
        if (!cJSON_ReplaceItemInObjectCaseSensitive(obj, key, arr)) {
            cJSON_Delete(arr);
            return -1;
        }
    } else if (!cJSON_AddItemToObject(obj, key, arr)) {
        cJSON_Delete(arr);
        return -1;
    }
    return 0;
}

int config_save_security(const char *path, const struct security_config *sec, char *err, size_t errlen) {
    if (!path || !path[0] || !sec) {
        set_err(err, errlen, "invalid security save arguments");
        return -1;
    }
    cJSON *root = load_or_create_config_json(path, err, errlen);
    if (!root) return -1;

    cJSON *obj = cJSON_CreateObject();
    if (!obj) {
        cJSON_Delete(root);
        set_err(err, errlen, "out of memory creating security object");
        return -1;
    }
    if (add_str_array_to_json(obj, "commands_allow", &sec->commands_allow[0][0],
                              SHELL_DENY_PATTERN_MAX, sec->commands_allow_count) != 0 ||
        (config_roles_enabled(sec) &&
         (set_json_bool(obj, "roles_enabled", 1) != 0 ||
          add_str_array_to_json(obj, "commands_user_allow", &sec->commands_user_allow[0][0],
                                SHELL_DENY_PATTERN_MAX, sec->commands_user_allow_count) != 0 ||
          add_str_array_to_json(obj, "channels_role", &sec->channels_role[0][0],
                                SHELL_DENY_PATTERN_MAX, sec->channels_role_count) != 0)) ||
        (sec->user_tools_configured &&
         add_str_array_to_json(obj, "tools_user_allow", &sec->tools_user_allow[0][0],
                               SHELL_DENY_PATTERN_MAX, sec->tools_user_allow_count) != 0) ||
        add_str_array_to_json(obj, "commands_deny", &sec->commands_deny[0][0],
                              SHELL_DENY_PATTERN_MAX, sec->commands_deny_count) != 0 ||
        add_str_array_to_json(obj, "prompt_guard", &sec->prompt_guard[0][0],
                              SECURITY_RULE_MAX, sec->prompt_guard_count) != 0) {
        cJSON_Delete(obj);
        cJSON_Delete(root);
        set_err(err, errlen, "out of memory building security JSON");
        return -1;
    }

    if (cJSON_GetObjectItemCaseSensitive(root, "security")) {
        if (!cJSON_ReplaceItemInObjectCaseSensitive(root, "security", obj)) {
            cJSON_Delete(obj);
            cJSON_Delete(root);
            set_err(err, errlen, "out of memory updating security config");
            return -1;
        }
    } else if (!cJSON_AddItemToObject(root, "security", obj)) {
        cJSON_Delete(obj);
        cJSON_Delete(root);
        set_err(err, errlen, "out of memory adding security config");
        return -1;
    }

    int rc = save_json_atomic(path, root, err, errlen);
    cJSON_Delete(root);
    return rc;
}
