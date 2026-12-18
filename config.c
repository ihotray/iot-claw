#include "config.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "utils/cJSON.h"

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
}

static char *read_entire_file(const char *path, size_t *out_len, char *err, size_t errlen) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (errno == ENOENT) return NULL;
        set_err(err, errlen, "cannot open config file");
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        set_err(err, errlen, "cannot seek config file");
        return NULL;
    }
    long size = ftell(f);
    if (size < 0) {
        fclose(f);
        set_err(err, errlen, "cannot stat config file");
        return NULL;
    }
    if (size > CONFIG_MAX_FILE_BYTES) {
        fclose(f);
        set_err(err, errlen, "config file is too large");
        return NULL;
    }
    rewind(f);
    char *buf = (char *)malloc((size_t)size + 1);
    if (!buf) {
        fclose(f);
        set_err(err, errlen, "out of memory reading config");
        return NULL;
    }
    size_t n = fread(buf, 1, (size_t)size, f);
    fclose(f);
    if (n != (size_t)size) {
        free(buf);
        set_err(err, errlen, "cannot read config file");
        return NULL;
    }
    buf[n] = '\0';
    *out_len = n;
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
    if (v < 0 || v > 1e15 || v != (double)(size_t)v) {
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

    cJSON_Delete(root);
    return rc;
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
    if (cfg->shell.cwd[0] != '\0') {
        struct stat st;
        if (stat(cfg->shell.cwd, &st) != 0 || !S_ISDIR(st.st_mode)) {
            set_err(err, errlen, "config 'shell.cwd' must be an existing directory");
            return -1;
        }
    }
    if (!cfg->tui.enabled && !cfg->mqtt.enabled && !cfg->wechat.enabled && !cfg->wecom.enabled) {
        set_err(err, errlen, "no channel enabled: enable mqtt/wechat/wecom in config or pass tui for TUI mode");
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

int config_save_wechat_credentials(const char *path, const char *token, const char *base_url,
                                   char *err, size_t errlen) {
    if (!path || !path[0]) {
        set_err(err, errlen, "config path is empty");
        return -1;
    }
    if (!token || !token[0] || strlen(token) >= sizeof(((struct wechat_config *)0)->token)) {
        set_err(err, errlen, "wechat token is empty or too long");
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

    char read_err[256];
    read_err[0] = '\0';
    size_t raw_len = 0;
    char *raw = read_entire_file(path, &raw_len, read_err, sizeof(read_err));
    cJSON *root = NULL;
    if (raw) {
        root = cJSON_ParseWithLength(raw, raw_len);
        free(raw);
        if (!root || !cJSON_IsObject(root)) {
            cJSON_Delete(root);
            set_err(err, errlen, "existing config file is not a valid JSON object");
            return -1;
        }
    } else if (read_err[0] != '\0') {
        set_err(err, errlen, read_err);
        return -1;
    } else {
        root = cJSON_CreateObject();
        if (!root) {
            set_err(err, errlen, "out of memory creating config JSON");
            return -1;
        }
    }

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
        (base_url && base_url[0] && set_json_string(wx, "base_url", base_url) != 0)) {
        cJSON_Delete(root);
        set_err(err, errlen, "out of memory setting wechat credentials");
        return -1;
    }

    char *printed = cJSON_Print(root);
    cJSON_Delete(root);
    if (!printed) {
        set_err(err, errlen, "failed to serialize config JSON");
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
                     write_all_fd(fd, printed, strlen(printed)) != 0 ||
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
    return 0;
}
