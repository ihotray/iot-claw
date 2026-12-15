#include "config.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "utils/cJSON.h"

static void set_err(char *err, size_t errlen, const char *msg) {
    if (err && errlen > 0) {
        snprintf(err, errlen, "%s", msg);
    }
}

void config_defaults(struct claw_config *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    snprintf(cfg->model, sizeof(cfg->model), "%s", "gpt-4o-mini");
    snprintf(cfg->api_base, sizeof(cfg->api_base), "%s", "https://api.openai.com/v1");
    snprintf(cfg->tls_ca_file, sizeof(cfg->tls_ca_file), "%s", "/etc/ssl/certs/ca-certificates.crt");
    snprintf(cfg->workspace, sizeof(cfg->workspace), "%s", "./workspace");
    snprintf(cfg->session, sizeof(cfg->session), "%s", "tui");
    cfg->max_tool_iterations = 8;
    cfg->max_history_messages = 40;
    cfg->request_timeout_sec = 60;
    cfg->shell.enabled = 1;
    cfg->shell.timeout_sec = 15;
    cfg->shell.max_output_bytes = 65536;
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

static int parse_shell(cJSON *root, struct shell_config *shell, char *err, size_t errlen) {
    cJSON *sh = cJSON_GetObjectItemCaseSensitive(root, "shell");
    if (!sh) return 0;
    if (!cJSON_IsObject(sh)) {
        set_err(err, errlen, "config field 'shell' must be an object");
        return -1;
    }
    cJSON *enabled = cJSON_GetObjectItemCaseSensitive(sh, "enabled");
    if (enabled) {
        if (!cJSON_IsBool(enabled)) {
            set_err(err, errlen, "config field 'shell.enabled' must be a boolean");
            return -1;
        }
        shell->enabled = cJSON_IsTrue(enabled) ? 1 : 0;
    }
    if (parse_int_field(sh, "timeout_sec", &shell->timeout_sec, err, errlen) != 0) return -1;
    if (parse_size_field(sh, "max_output_bytes", &shell->max_output_bytes, err, errlen) != 0) return -1;
    if (parse_string_field(sh, "cwd", shell->cwd, sizeof(shell->cwd), err, errlen) != 0) return -1;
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
    else if (parse_string_field(root, "tls_ca_file", cfg->tls_ca_file, sizeof(cfg->tls_ca_file), err, errlen) != 0) rc = -1;
    else if (parse_string_field(root, "workspace", cfg->workspace, sizeof(cfg->workspace), err, errlen) != 0) rc = -1;
    else if (parse_string_field(root, "session", cfg->session, sizeof(cfg->session), err, errlen) != 0) rc = -1;
    else if (parse_int_field(root, "max_tool_iterations", &cfg->max_tool_iterations, err, errlen) != 0) rc = -1;
    else if (parse_int_field(root, "max_history_messages", &cfg->max_history_messages, err, errlen) != 0) rc = -1;
    else if (parse_int_field(root, "request_timeout_sec", &cfg->request_timeout_sec, err, errlen) != 0) rc = -1;
    else if (parse_shell(root, &cfg->shell, err, errlen) != 0) rc = -1;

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
    if (cfg->workspace[0] == '\0') {
        set_err(err, errlen, "config 'workspace' must not be empty");
        return -1;
    }
    if (cfg->session[0] == '\0') {
        set_err(err, errlen, "config 'session' must not be empty");
        return -1;
    }
    if (cfg->max_tool_iterations < 1) {
        set_err(err, errlen, "config 'max_tool_iterations' must be >= 1");
        return -1;
    }
    if (cfg->max_history_messages < 1) {
        set_err(err, errlen, "config 'max_history_messages' must be >= 1");
        return -1;
    }
    if (cfg->request_timeout_sec < 1) {
        set_err(err, errlen, "config 'request_timeout_sec' must be >= 1");
        return -1;
    }
    if (cfg->shell.timeout_sec < 1) {
        set_err(err, errlen, "config 'shell.timeout_sec' must be >= 1");
        return -1;
    }
    if (cfg->shell.max_output_bytes < 1) {
        set_err(err, errlen, "config 'shell.max_output_bytes' must be >= 1");
        return -1;
    }
    if (cfg->shell.cwd[0] != '\0') {
        struct stat st;
        if (stat(cfg->shell.cwd, &st) != 0 || !S_ISDIR(st.st_mode)) {
            set_err(err, errlen, "config 'shell.cwd' must be an existing directory");
            return -1;
        }
    }
    return 0;
}
