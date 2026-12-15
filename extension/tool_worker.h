#ifndef CLAW_TOOL_WORKER_H
#define CLAW_TOOL_WORKER_H

#include "extension/tools.h"
#include "utils/mongoose.h"

struct tool_executor;

typedef void (*tools_done_fn)(void *userdata, int is_error, const char *result);

struct tool_executor *tool_executor_create(struct mg_mgr *mgr, const struct tool_registry *reg);
void tool_executor_destroy(struct tool_executor *ex);
int tool_executor_run(struct tool_executor *ex, const char *name, const char *args_json,
                      tools_done_fn done, void *userdata);

#endif
