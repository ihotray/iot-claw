#ifndef CLAW_TOOLS_H
#define CLAW_TOOLS_H

#include <stddef.h>

#include "config.h"
#include "utils/cJSON.h"

struct tool_registry;

struct tool_registry *tools_load(const struct claw_config *cfg);
void tools_registry_destroy(struct tool_registry *reg);
cJSON *tools_openai_schema(const struct tool_registry *reg);
size_t tools_count(const struct tool_registry *reg);
int tools_has(const struct tool_registry *reg, const char *name);
char *tools_execute_blocking(const struct tool_registry *reg, const char *name,
                             const char *args_json, int *is_error);

#endif
