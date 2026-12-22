#ifndef CLAW_AGENT_H
#define CLAW_AGENT_H

#include "channel/channel.h"
#include "config.h"
#include "extension/cron.h"
#include "extension/memory.h"
#include "extension/skills.h"
#include "extension/tool_worker.h"
#include "extension/tools.h"
#include "provider/provider.h"

struct agent_core;
struct agent_session;

#define AGENT_TRIGGER_OK 0
#define AGENT_TRIGGER_BUSY -1
#define AGENT_TRIGGER_BLOCKED -2

enum agent_state {
    AGENT_IDLE = 0,
    AGENT_COMPACTING,
    AGENT_WAIT_LLM,
    AGENT_WAIT_TOOL,
};

typedef void (*agent_exit_fn)(void *ud);

struct agent_deps {
    const struct claw_config *cfg;
    const struct skills *skills;
    struct tool_registry *tools;
    struct cron_store *cron;
    struct tool_executor *executor;
    struct provider *provider;
    agent_exit_fn request_exit;
    void *exit_ud;
};

struct agent_core *agent_core_create(const struct agent_deps *deps);
struct agent_core *agent_prepare_prompt(const struct claw_config *cfg, const struct skills *skills);
void agent_commit_prompt(struct agent_core *core, struct agent_core *candidate);
int agent_core_invalidate_prompt(struct agent_core *core);
void agent_core_destroy(struct agent_core *core);

struct agent_session *agent_session_create(struct agent_core *core, struct channel *ch,
                                           struct memory *mem, const char *session_key);
void agent_session_destroy(struct agent_session *session);
void agent_session_cancel(struct agent_session *session);
int agent_session_trigger_cron(struct agent_session *session, const struct cron_due_job *job);

#endif
