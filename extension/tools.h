#ifndef CLAW_TOOLS_H
#define CLAW_TOOLS_H

#include <stdatomic.h>
#include <stddef.h>

#include "config.h"
#include "utils/cJSON.h"

struct tool_registry;

typedef char *(*tool_execute_fn)(void *ctx, const char *args_json, int *is_error,
                                  const _Atomic int *cancel);
typedef void (*tool_ctx_destroy_fn)(void *ctx);

struct tool_def {
    const char *name;
    const char *description;
    cJSON *parameters; /* ownership transferred on successful tools_register */
    tool_execute_fn execute;
    void *ctx;
    tool_ctx_destroy_fn destroy_ctx;
};

struct tool_registry *tools_registry_create(void);
int tools_register(struct tool_registry *reg, struct tool_def *def);
struct tool_registry *tools_load(const struct claw_config *cfg);
struct tool_registry *tools_load_ex(const struct claw_config *cfg, const char *config_path);
void tools_update_security(struct tool_registry *reg, const struct shell_config *shell,
                           const struct security_config *sec);
struct tool_paths;
struct tool_paths *tools_prepare_paths(struct tool_registry *reg, const struct claw_config *cfg,
                                       const char *config_path);
void tools_finish_paths(struct tool_paths *paths, int commit);
int tools_update_paths(struct tool_registry *reg, const struct claw_config *cfg,
                       const char *config_path);
void tools_destroy(struct tool_registry *reg);
cJSON *tools_openai_schema(const struct tool_registry *reg);
cJSON *tools_openai_schema_for_channel(const struct tool_registry *reg,
                                  const struct security_config *sec, const char *channel);
size_t tools_count(const struct tool_registry *reg);
char *tools_format_list(const struct tool_registry *reg);
char *tools_format_list_for_channel(const struct tool_registry *reg,
                                  const struct security_config *sec, const char *channel);
int tools_has(const struct tool_registry *reg, const char *name);
char *tools_execute_blocking(const struct tool_registry *reg, const char *name,
                             const char *args_json, int *is_error);
char *tools_execute_blocking_cancel(const struct tool_registry *reg, const char *name,
                                    const char *args_json, int *is_error,
                                    const _Atomic int *cancel);

char *tools_execute_channel(const struct tool_registry *reg, const char *channel, const char *name,
                            const char *args_json, int *is_error, const _Atomic int *cancel);

int tools_valid_name(const char *name);
char *tools_make_error_json(const char *fmt, ...);

#endif
