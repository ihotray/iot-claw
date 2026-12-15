#ifndef CLAW_CONFIG_H
#define CLAW_CONFIG_H

#include <stddef.h>

struct shell_config {
    int enabled;
    int timeout_sec;
    size_t max_output_bytes;
    char cwd[512];
};

struct claw_config {
    char model[128];
    char api_base[512];
    char api_key[512];
    char tls_ca_file[512];
    char workspace[512];
    char session[128];
    int max_tool_iterations;
    int max_history_messages;
    int request_timeout_sec;
    struct shell_config shell;
};

void config_defaults(struct claw_config *cfg);
int config_load_file(struct claw_config *cfg, const char *path, char *err, size_t errlen);
int config_validate(const struct claw_config *cfg, char *err, size_t errlen);

#endif
