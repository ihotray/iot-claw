#include "claw.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agent.h"
#include "channel/channel.h"
#include "channel/tui.h"
#include "config.h"
#include "extension/memory.h"
#include "extension/skills.h"
#include "extension/tool_worker.h"
#include "extension/tools.h"
#include "provider/openai.h"
#include "secret.h"
#include "utils/fs_util.h"
#include "utils/http_client.h"
#include "utils/mongoose.h"

static volatile sig_atomic_t s_signo;

static void signal_handler(int signo) {
    s_signo = signo;
}

struct claw_private {
    struct claw_config cfg;
    struct mg_mgr mgr;
    int mgr_inited;
    struct memory *memory;
    struct skills *skills;
    struct tool_registry *tools;
    struct tool_executor *executor;
    struct openai_provider *provider;
    struct channel *channel;
    struct agent *agent;
    int stop;
};

static void on_request_exit(void *ud) {
    struct claw_private *p = (struct claw_private *)ud;
    if (p) p->stop = 1;
}

static void claw_cleanup(struct claw_private *p) {
    if (!p) return;
    if (p->channel) channel_stop(p->channel);
    if (p->executor) tool_executor_destroy(p->executor);
    if (p->mgr_inited) mg_mgr_free(&p->mgr);
    if (p->agent) agent_destroy(p->agent);
    if (p->tools) tools_registry_destroy(p->tools);
    if (p->provider) openai_destroy(p->provider);
    if (p->memory) memory_destroy(p->memory);
    if (p->skills) skills_destroy(p->skills);
}

int claw_init(void **priv, void *opts) {
    if (!priv) return -1;
    *priv = NULL;

    struct claw_option defaults;
    memset(&defaults, 0, sizeof(defaults));
    defaults.config_path = "./config.json";
    defaults.debug_level = MG_LL_INFO;
    struct claw_option *o = opts ? (struct claw_option *)opts : &defaults;
    const char *config_path = o->config_path ? o->config_path : "./config.json";

    s_signo = 0;
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    mg_log_set(o->debug_level);

    struct claw_private *p = (struct claw_private *)calloc(1, sizeof(*p));
    if (!p) return -1;
    config_defaults(&p->cfg);

    char err[512];
    if (config_load_file(&p->cfg, config_path, err, sizeof(err)) != 0) {
        fprintf(stderr, "iot-claw: error: %s\n", err);
        goto fail;
    }
    if (o->workspace && o->workspace[0]) {
        snprintf(p->cfg.workspace, sizeof(p->cfg.workspace), "%s", o->workspace);
    }
    if (o->session && o->session[0]) {
        snprintf(p->cfg.session, sizeof(p->cfg.session), "%s", o->session);
    }
    if (p->cfg.shell.cwd[0] == '\0') {
        snprintf(p->cfg.shell.cwd, sizeof(p->cfg.shell.cwd), "%s", p->cfg.workspace);
    }
    if (fs_mkdir_p(p->cfg.workspace) != 0) {
        fprintf(stderr, "iot-claw: error: cannot create workspace %s\n", p->cfg.workspace);
        goto fail;
    }
    if (config_validate(&p->cfg, err, sizeof(err)) != 0) {
        fprintf(stderr, "iot-claw: error: %s\n", err);
        goto fail;
    }
    if (secret_resolve_api_key(&p->cfg, err, sizeof(err)) != 0) {
        fprintf(stderr, "iot-claw: error: %s\n", err);
        goto fail;
    }

    mg_mgr_init(&p->mgr);
    p->mgr_inited = 1;
    http_client_init_tls_time();

    p->memory = memory_create(p->cfg.workspace, p->cfg.session, p->cfg.max_history_messages);
    if (!p->memory) {
        fprintf(stderr, "iot-claw: error: cannot open session memory\n");
        goto fail;
    }
    p->skills = skills_load(p->cfg.workspace);
    if (!p->skills) {
        fprintf(stderr, "iot-claw: error: cannot load skills\n");
        goto fail;
    }
    p->tools = tools_load(&p->cfg);
    if (!p->tools) {
        fprintf(stderr, "iot-claw: error: cannot load tools\n");
        goto fail;
    }
    p->executor = tool_executor_create(&p->mgr, p->tools);
    if (!p->executor) {
        fprintf(stderr, "iot-claw: error: cannot create tool executor\n");
        goto fail;
    }
    p->provider = openai_create(&p->mgr, &p->cfg);
    if (!p->provider) {
        fprintf(stderr, "iot-claw: error: cannot create provider\n");
        goto fail;
    }
    p->channel = channel_create_tui(&p->mgr);
    if (!p->channel) {
        fprintf(stderr, "iot-claw: error: cannot create TUI channel\n");
        goto fail;
    }
    p->agent = agent_create(&p->mgr, p->channel, &p->cfg, p->memory, p->skills, p->tools,
                            p->executor, p->provider, on_request_exit, p);
    if (!p->agent) {
        fprintf(stderr, "iot-claw: error: cannot create agent\n");
        goto fail;
    }
    if (channel_start(p->channel) != 0) {
        fprintf(stderr, "iot-claw: error: cannot start TUI channel\n");
        goto fail;
    }

    fprintf(stderr, "iot-claw: model=%s workspace=%s session=%s skills=%zu tools=%zu\n",
            p->cfg.model, p->cfg.workspace, p->cfg.session,
            skills_count(p->skills), tools_count(p->tools));
    fflush(stderr);

    *priv = p;
    return 0;

fail:
    claw_cleanup(p);
    free(p);
    return -1;
}

void claw_run(void *handle) {
    struct claw_private *p = (struct claw_private *)handle;
    if (!p) return;
    while (s_signo == 0 && !p->stop) {
        mg_mgr_poll(&p->mgr, 100);
    }
}

void claw_exit(void *handle) {
    struct claw_private *p = (struct claw_private *)handle;
    if (!p) return;
    claw_cleanup(p);
    free(p);
}

int claw_main(void *user_options) {
    void *handle = NULL;
    int ret = claw_init(&handle, user_options);
    if (ret) exit(EXIT_FAILURE);
    claw_run(handle);
    claw_exit(handle);
    return 0;
}
