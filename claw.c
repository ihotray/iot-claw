#include "claw.h"

#include <signal.h>
#include <stdio.h>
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

struct runtime_state {
    int stop;
};

static void on_request_exit(void *ud) {
    struct runtime_state *rt = (struct runtime_state *)ud;
    if (rt) rt->stop = 1;
}

int claw_main(struct claw_option *opts) {
    struct claw_option defaults;
    memset(&defaults, 0, sizeof(defaults));
    defaults.config_path = "./config.json";
    defaults.debug_level = MG_LL_INFO;
    if (!opts) opts = &defaults;
    if (!opts->config_path) opts->config_path = "./config.json";

    mg_log_set(opts->debug_level);
    s_signo = 0;
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    struct claw_config cfg;
    config_defaults(&cfg);
    char err[512];
    int rc = 1;

    struct mg_mgr mgr;
    int mgr_inited = 0;
    struct memory *mem = NULL;
    struct skills *sk = NULL;
    struct tool_registry *tools = NULL;
    struct tool_executor *executor = NULL;
    struct openai_provider *provider = NULL;
    struct channel *ch = NULL;
    struct agent *agent = NULL;
    struct runtime_state rt;
    memset(&rt, 0, sizeof(rt));

    if (config_load_file(&cfg, opts->config_path, err, sizeof(err)) != 0) {
        fprintf(stderr, "iot-claw: error: %s\n", err);
        goto cleanup;
    }
    if (opts->workspace && opts->workspace[0]) {
        snprintf(cfg.workspace, sizeof(cfg.workspace), "%s", opts->workspace);
    }
    if (opts->session && opts->session[0]) {
        snprintf(cfg.session, sizeof(cfg.session), "%s", opts->session);
    }
    if (cfg.shell.cwd[0] == '\0') {
        snprintf(cfg.shell.cwd, sizeof(cfg.shell.cwd), "%s", cfg.workspace);
    }
    if (fs_mkdir_p(cfg.workspace) != 0) {
        fprintf(stderr, "iot-claw: error: cannot create workspace %s\n", cfg.workspace);
        goto cleanup;
    }
    if (config_validate(&cfg, err, sizeof(err)) != 0) {
        fprintf(stderr, "iot-claw: error: %s\n", err);
        goto cleanup;
    }
    if (secret_resolve_api_key(&cfg, err, sizeof(err)) != 0) {
        fprintf(stderr, "iot-claw: error: %s\n", err);
        goto cleanup;
    }

    mg_mgr_init(&mgr);
    mgr_inited = 1;
    http_client_init_tls_time();

    mem = memory_create(cfg.workspace, cfg.session, cfg.max_history_messages);
    if (!mem) {
        fprintf(stderr, "iot-claw: error: cannot open session memory\n");
        goto cleanup;
    }
    sk = skills_load(cfg.workspace);
    if (!sk) {
        fprintf(stderr, "iot-claw: error: cannot load skills\n");
        goto cleanup;
    }
    tools = tools_load(&cfg);
    if (!tools) {
        fprintf(stderr, "iot-claw: error: cannot load tools\n");
        goto cleanup;
    }
    executor = tool_executor_create(&mgr, tools);
    if (!executor) {
        fprintf(stderr, "iot-claw: error: cannot create tool executor\n");
        goto cleanup;
    }
    provider = openai_create(&mgr, &cfg);
    if (!provider) {
        fprintf(stderr, "iot-claw: error: cannot create provider\n");
        goto cleanup;
    }
    ch = channel_create_tui(&mgr);
    if (!ch) {
        fprintf(stderr, "iot-claw: error: cannot create TUI channel\n");
        goto cleanup;
    }
    agent = agent_create(&mgr, ch, &cfg, mem, sk, tools, executor, provider,
                         on_request_exit, &rt);
    if (!agent) {
        fprintf(stderr, "iot-claw: error: cannot create agent\n");
        goto cleanup;
    }
    if (channel_start(ch) != 0) {
        fprintf(stderr, "iot-claw: error: cannot start TUI channel\n");
        goto cleanup;
    }

    fprintf(stderr, "iot-claw: model=%s workspace=%s session=%s skills=%zu tools=%zu\n",
            cfg.model, cfg.workspace, cfg.session, skills_count(sk), tools_count(tools));
    fflush(stderr);

    while (!s_signo && !rt.stop) {
        mg_mgr_poll(&mgr, 100);
    }
    rc = 0;

cleanup:
    if (ch) channel_stop(ch);
    if (executor) tool_executor_destroy(executor);
    if (mgr_inited) mg_mgr_free(&mgr);
    if (agent) agent_destroy(agent);
    if (tools) tools_registry_destroy(tools);
    if (provider) openai_destroy(provider);
    if (mem) memory_destroy(mem);
    if (sk) skills_destroy(sk);
    return rc;
}
