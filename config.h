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
    char password[256];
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
    int token_overridden; /* Runtime only: no matching persisted binding. */
    char pending_cleanup[193]; /* workspace, channel and cursor SHA-256 hex */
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

#define SECURITY_MAX_RULES 64
#define SECURITY_RULE_MAX 128
#define SECURITY_MAX_ROLES 16

struct security_config {
    int roles_enabled;
    int user_tools_configured;
    char tools_user_allow[SECURITY_MAX_RULES][SHELL_DENY_PATTERN_MAX];
    size_t tools_user_allow_count;
    char commands_allow[SECURITY_MAX_RULES][SHELL_DENY_PATTERN_MAX];
    size_t commands_allow_count;
    char commands_user_allow[SECURITY_MAX_RULES][SHELL_DENY_PATTERN_MAX];
    size_t commands_user_allow_count;
    char commands_deny[SECURITY_MAX_RULES][SHELL_DENY_PATTERN_MAX];
    size_t commands_deny_count;
    char prompt_guard[SECURITY_MAX_RULES][SECURITY_RULE_MAX];
    size_t prompt_guard_count;
    char channels_role[SECURITY_MAX_ROLES][SHELL_DENY_PATTERN_MAX];
    size_t channels_role_count;
};

int config_validate_roles(const struct security_config *sec, char *err, size_t errlen);
int config_roles_enabled(const struct security_config *sec);
int config_tool_allowed(const struct security_config *sec, const char *channel, const char *name);
int config_shell_is_admin(const struct security_config *sec, const char *channel);

struct gateway_config {
    int enabled;
    char listen[128];
    char auth_token[256];
    char skill_signing_key[256];
    char prompt_signing_key[256];
};

struct claw_config {
    char model[128];
    char api_base[512];
    char api_key[512];
    struct model_config models[CLAW_MAX_MODELS];
    size_t model_count;
    char workspace[512];
    char sessions_dir[512];
    char system_prompt_path[512];
    char tls_ca_file[512];
    int max_tool_iterations;
    int max_history_messages;
    size_t max_history_bytes;
    int request_timeout_sec;
    struct shell_config shell;
    struct security_config security;
    struct tui_config tui;
    struct mqtt_config mqtt;
    struct wechat_config wechat;
    struct wecom_config wecom;
    struct gateway_config gateway;
};

void config_defaults(struct claw_config *cfg);
int config_load_file(struct claw_config *cfg, const char *path, char *err, size_t errlen);
/* All config saves (including cleanup) return <0 before rename, 0 on
 * durable success, or CONFIG_SYNC_PENDING after a visible rename. */
enum { CONFIG_SYNC_PENDING = 1 };
int config_save_committed(int result, int *sync_pending);
int config_valid_wechat_token(const char *token);
int config_save_wechat_credentials(const char *path, const char *token, const char *base_url,
                                   const char *account_id, char *err, size_t errlen);
int config_finish_wechat_cleanup(const char *path, const char *pending, char *err, size_t errlen);
int config_save_wechat_binding(const char *path, int enabled, const char *token,
                               const char *base_url, const char *account_id, const char *pending_cleanup,
                               char *err, size_t errlen);
int config_save_models(const char *path, const struct claw_config *cfg,
                       const char *env_api_key, char *err, size_t errlen);
int config_save_security(const char *path, const struct security_config *sec, char *err, size_t errlen);
/* The configuration target may still need credentials or be disabled. */
size_t config_model_target_index(const struct claw_config *cfg);
/* Returns model_count if no model is usable for requests. */
size_t config_active_model_index(const struct claw_config *cfg);
void config_sync_active_model(struct claw_config *cfg);
int config_has_enabled_model(const struct claw_config *cfg);
int config_validate(const struct claw_config *cfg, char *err, size_t errlen);
int config_mqtt_topic_matches(const char *filter, const char *topic);

#endif
