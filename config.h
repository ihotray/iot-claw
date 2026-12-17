#ifndef CLAW_CONFIG_H
#define CLAW_CONFIG_H

#include <stddef.h>

struct tui_config {
    int enabled;
    char session[128];
};

#define SHELL_MAX_DENY_PATTERNS 32
#define SHELL_DENY_PATTERN_MAX 64

struct shell_config {
    int enabled;
    int timeout_sec;
    size_t max_output_bytes;
    char cwd[512];
    char deny_patterns[SHELL_MAX_DENY_PATTERNS][SHELL_DENY_PATTERN_MAX];
    size_t deny_pattern_count;
};

struct mqtt_config {
    int enabled;
    char url[256];
    char client_id[128];
    char username[128];
    char password[128];
    char req_topic[256];
    char resp_topic[256];
    int qos;
    int keepalive;
    char session[128];
};

struct wechat_config {
    int enabled;
    char base_url[256];
    char token[512];
    int poll_timeout_sec;
    char session[128];
};

struct wecom_config {
    int enabled;
    char url[256];
    char bot_id[128];
    char secret[256];
    char session[128];
};

struct claw_config {
    char model[128];
    char api_base[512];
    char api_key[512];
    char workspace[512];
    char sessions_dir[512];
    int max_tool_iterations;
    int max_history_messages;
    size_t max_history_bytes;
    int request_timeout_sec;
    struct shell_config shell;
    struct tui_config tui;
    struct mqtt_config mqtt;
    struct wechat_config wechat;
    struct wecom_config wecom;
};

void config_defaults(struct claw_config *cfg);
int config_load_file(struct claw_config *cfg, const char *path, char *err, size_t errlen);
int config_save_wechat_credentials(const char *path, const char *token, const char *base_url,
                                   char *err, size_t errlen);
int config_validate(const struct claw_config *cfg, char *err, size_t errlen);
int config_mqtt_topic_matches(const char *filter, const char *topic);

#endif
