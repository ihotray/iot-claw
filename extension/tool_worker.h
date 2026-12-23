#ifndef CLAW_TOOL_WORKER_H
#define CLAW_TOOL_WORKER_H

#include <stddef.h>

#include "extension/tools.h"
#include "utils/mongoose.h"

#define TOOL_EXECUTOR_DEFAULT_THREADS 2

struct tool_executor;

typedef void (*tool_done_fn)(void *userdata, int is_error, const char *result);

struct tool_executor *tool_executor_create(struct mg_mgr *mgr, const struct tool_registry *reg);
struct tool_executor *tool_executor_create_with_threads(struct mg_mgr *mgr,
                                                        const struct tool_registry *reg,
                                                        size_t num_threads);
void tool_executor_destroy(struct tool_executor *ex);
int tool_executor_run(struct tool_executor *ex, const char *name, const char *args_json,
                      tool_done_fn done, void *userdata);
int tool_executor_run_ex(struct tool_executor *ex, const char *name, const char *args_json,
                         tool_done_fn done, void *userdata, unsigned long *out_id);
int tool_executor_run_channel(struct tool_executor *ex, const char *channel, const char *name,
                              const char *args_json, tool_done_fn done, void *userdata,
                              unsigned long *out_id);
void tool_executor_cancel(struct tool_executor *ex, unsigned long job_id);

#endif
