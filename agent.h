#ifndef CLAW_AGENT_H
#define CLAW_AGENT_H

#include "channel/channel.h"
#include "config.h"
#include "extension/memory.h"
#include "extension/skills.h"
#include "extension/tool_worker.h"
#include "extension/tools.h"
#include "provider/openai.h"
#include "utils/mongoose.h"

struct agent;

typedef void (*agent_exit_fn)(void *ud);

struct agent *agent_create(struct mg_mgr *mgr, struct channel *ch, const struct claw_config *cfg,
                           struct memory *mem, const struct skills *sk, struct tool_registry *tools,
                           struct tool_executor *executor, struct openai_provider *provider,
                           agent_exit_fn request_exit, void *exit_ud);
void agent_destroy(struct agent *a);
int agent_busy(const struct agent *a);
void agent_handle_message(struct channel *ch, const char *text, void *ud);
void agent_handle_eof(struct channel *ch, void *ud);

#endif
