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
    char account_id[128];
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

#define CLAW_MAX_MODELS 8

struct model_config {
    char model_name[128];
    char model[128];
    char provider[64];
    char api_base[512];
    char api_key[512];
    int enabled;
};

struct gateway_config {
    int enabled;
    char listen[128];
    char auth_token[256];
};

struct claw_config {
    char model[128];
    char api_base[512];
    char api_key[512];
    struct model_config models[CLAW_MAX_MODELS];
    size_t model_count;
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
    struct gateway_config gateway;
};

void config_defaults(struct claw_config *cfg);
int config_load_file(struct claw_config *cfg, const char *path, char *err, size_t errlen);
int config_save_wechat_credentials(const char *path, const char *token, const char *base_url,
                                   char *err, size_t errlen);
int config_save_wechat_binding(const char *path, int enabled, const char *token,
                               const char *base_url, const char *account_id,
                               char *err, size_t errlen);
int config_save_models(const char *path, const struct claw_config *cfg, char *err, size_t errlen);
size_t config_active_model_index(const struct claw_config *cfg);
void config_sync_active_model(struct claw_config *cfg);
int config_has_enabled_model(const struct claw_config *cfg);
int config_validate(const struct claw_config *cfg, char *err, size_t errlen);
int config_mqtt_topic_matches(const char *filter, const char *topic);

#endif
