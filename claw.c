#include "claw.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agent.h"
#include "channel/channel.h"
#include "channel/mqtt.h"
#include "channel/tui.h"
#include "channel/wechat.h"
#include "channel/wecom.h"
#include "config.h"
#include "extension/cron.h"
#include "extension/memory.h"
#include "extension/skills.h"
#include "extension/tool_worker.h"
#include "extension/tools.h"
#include "provider/openai.h"
#include "provider/provider.h"
#include "secret.h"
#include "utils/fs_util.h"
#include "utils/http_client.h"
#include "utils/mongoose.h"

#define CLAW_MAX_CHANNELS 8

static volatile sig_atomic_t s_signo;

static void signal_handler(int signo) {
    s_signo = signo;
}

struct claw_channel_slot {
    struct channel *channel;
    struct memory *memory;
    struct agent_session *session;
};

struct claw_private {
    struct claw_config cfg;
    struct mg_mgr mgr;
    char dns4_url[64];
    int mgr_inited;
    struct skills *skills;
    struct tool_registry *tools;
    struct cron_store *cron;
    struct mg_timer *cron_timer;
    struct tool_executor *executor;
    struct provider *provider;
    struct agent_core *agent_core;
    struct claw_channel_slot channels[CLAW_MAX_CHANNELS];
    size_t channel_count;
    int stop;
};

static void on_request_exit(void *ud) {
    struct claw_private *p = (struct claw_private *)ud;
    if (p) p->stop = 1;
}

static int claw_attach_channel(struct claw_private *p, struct channel *ch, const char *session_key) {
    if (!p || !ch || !session_key || p->channel_count >= CLAW_MAX_CHANNELS) return -1;
    struct memory *mem = memory_create(p->cfg.sessions_dir, session_key, p->cfg.max_history_messages);
    if (!mem) {
        fprintf(stderr, "iot-claw: error: cannot open session memory (%s)\n", session_key);
        return -1;
    }
    struct agent_session *session = agent_session_create(p->agent_core, ch, mem, session_key);
    if (!session) {
        memory_destroy(mem);
        fprintf(stderr, "iot-claw: error: cannot create agent session (%s)\n", session_key);
        return -1;
    }
    if (channel_start(ch) != 0) {
        agent_session_destroy(session);
        memory_destroy(mem);
        fprintf(stderr, "iot-claw: error: cannot start channel (%s)\n",
                ch->ops && ch->ops->name ? ch->ops->name : "unknown");
        return -1;
    }
    struct claw_channel_slot *slot = &p->channels[p->channel_count++];
    slot->channel = ch;
    slot->memory = mem;
    slot->session = session;
    return 0;
}

static void on_cron_tick(void *arg) {
    struct claw_private *p = (struct claw_private *)arg;
    if (!p || !p->cron || p->stop || p->channel_count == 0) return;

    struct cron_due_job job;
    time_t now = time(NULL);
    size_t cursor = 0;
    while (cron_store_peek_due(p->cron, now, &cursor, &job)) {
        struct claw_channel_slot *target = NULL;
        if (job.channel[0]) {
            for (size_t i = 0; i < p->channel_count; i++) {
                const char *cname = (p->channels[i].channel && p->channels[i].channel->ops)
                                        ? p->channels[i].channel->ops->name
                                        : NULL;
                if (cname && strcmp(cname, job.channel) == 0) {
                    target = &p->channels[i];
                    break;
                }
            }
        }
        if (!target) target = &p->channels[0];
        if (!target || !target->session) continue;

        const char *peer = job.peer[0] ? job.peer : NULL;
        if (agent_session_trigger_prompt(target->session, peer, job.prompt) == 0) {
            MG_INFO(("cron: triggered %s (%s)", job.id, job.name));
            (void)cron_store_mark_dispatched(p->cron, job.id, now);
            break;
        }
    }
}

static void claw_cleanup(struct claw_private *p) {
    if (!p) return;
    if (p->cron_timer && p->mgr_inited) {
        mg_timer_free(&p->mgr.timers, p->cron_timer);
        mg_free(p->cron_timer);
        p->cron_timer = NULL;
    }
    for (size_t i = 0; i < p->channel_count; i++) {
        if (p->channels[i].session) agent_session_cancel(p->channels[i].session);
    }
    for (size_t i = 0; i < p->channel_count; i++) {
        if (p->channels[i].channel) channel_stop(p->channels[i].channel);
    }
    if (p->executor) tool_executor_destroy(p->executor);
    if (p->mgr_inited) mg_mgr_free(&p->mgr);
    for (size_t i = 0; i < p->channel_count; i++) {
        if (p->channels[i].channel) channel_destroy(p->channels[i].channel);
        if (p->channels[i].session) agent_session_destroy(p->channels[i].session);
        if (p->channels[i].memory) memory_destroy(p->channels[i].memory);
    }
    p->channel_count = 0;
    if (p->agent_core) agent_core_destroy(p->agent_core);
    if (p->tools) tools_destroy(p->tools);
    if (p->cron) cron_store_destroy(p->cron);
    if (p->provider) provider_destroy(p->provider);
    if (p->skills) skills_destroy(p->skills);
}

static int claw_init(struct claw_private **priv, const struct claw_option *opts) {
    if (!priv) return -1;
    *priv = NULL;

    struct claw_option defaults;
    memset(&defaults, 0, sizeof(defaults));
    defaults.config_path = "./config.json";
    defaults.debug_level = MG_LL_ERROR;
    const struct claw_option *o = opts ? opts : &defaults;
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
        if (strlen(o->workspace) >= sizeof(p->cfg.workspace)) {
            fprintf(stderr, "iot-claw: error: workspace path is too long\n");
            goto fail;
        }
        snprintf(p->cfg.workspace, sizeof(p->cfg.workspace), "%s", o->workspace);
    }
    if (o->tui_mode) {
        p->cfg.tui.enabled = 1;
        p->cfg.mqtt.enabled = 0;
        p->cfg.wechat.enabled = 0;
        p->cfg.wecom.enabled = 0;
    } else {
        p->cfg.tui.enabled = 0;
    }
    if (p->cfg.sessions_dir[0] == '\0') {
        int n = snprintf(p->cfg.sessions_dir, sizeof(p->cfg.sessions_dir), "%s/sessions",
                         p->cfg.workspace);
        if (n < 0 || (size_t)n >= sizeof(p->cfg.sessions_dir)) {
            fprintf(stderr, "iot-claw: error: sessions_dir path is too long\n");
            goto fail;
        }
    }
    if (p->cfg.workspace[0] == '\0' ||
        strchr(p->cfg.workspace, '\r') || strchr(p->cfg.workspace, '\n')) {
        fprintf(stderr, "iot-claw: error: config 'workspace' is empty or contains invalid characters\n");
        goto fail;
    }
    int shell_cwd_auto = (p->cfg.shell.cwd[0] == '\0');
    if (config_validate(&p->cfg, err, sizeof(err)) != 0) {
        fprintf(stderr, "iot-claw: error: %s\n", err);
        goto fail;
    }
    if (fs_mkdir_p(p->cfg.workspace) != 0) {
        fprintf(stderr, "iot-claw: error: cannot create workspace %s\n", p->cfg.workspace);
        goto fail;
    }
    if (shell_cwd_auto) {
        snprintf(p->cfg.shell.cwd, sizeof(p->cfg.shell.cwd), "%s", p->cfg.workspace);
    }
    if (secret_resolve_all(&p->cfg, err, sizeof(err)) != 0) {
        fprintf(stderr, "iot-claw: error: %s\n", err);
        goto fail;
    }
    secret_scrub_env(&p->cfg);
    if (p->cfg.shell.enabled) {
        fprintf(stderr, "iot-claw: warning: shell tool enabled; model can execute commands "
                        "with user filesystem access\n");
    }

    mg_mgr_init(&p->mgr);
    p->mgr_inited = 1;
    http_client_init_dns(&p->mgr, p->dns4_url, sizeof(p->dns4_url));
#if MG_TLS == MG_TLS_BUILTIN
    http_client_init_tls_time();
#endif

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
    p->cron = cron_store_create(p->cfg.workspace);
    if (p->cron) {
        (void)cron_register_tool(p->tools, p->cron);
    }
    size_t worker_threads = (size_t)(p->cfg.tui.enabled ? 1 : 0) +
                            (size_t)(p->cfg.mqtt.enabled ? 1 : 0) +
                            (size_t)(p->cfg.wechat.enabled ? 1 : 0) +
                            (size_t)(p->cfg.wecom.enabled ? 1 : 0);
    if (worker_threads == 0) worker_threads = 1;
    if (worker_threads > CLAW_MAX_CHANNELS) worker_threads = CLAW_MAX_CHANNELS;
    p->executor = tool_executor_create_with_threads(&p->mgr, p->tools, worker_threads);
    if (!p->executor) {
        fprintf(stderr, "iot-claw: error: cannot create tool executor\n");
        goto fail;
    }
    p->provider = provider_create_openai(&p->mgr, &p->cfg);
    if (!p->provider) {
        fprintf(stderr, "iot-claw: error: cannot create provider\n");
        goto fail;
    }

    struct agent_deps deps;
    memset(&deps, 0, sizeof(deps));
    deps.cfg = &p->cfg;
    deps.skills = p->skills;
    deps.tools = p->tools;
    deps.cron = p->cron;
    deps.executor = p->executor;
    deps.provider = p->provider;
    deps.request_exit = on_request_exit;
    deps.exit_ud = p;
    p->agent_core = agent_core_create(&deps);
    if (!p->agent_core) {
        fprintf(stderr, "iot-claw: error: cannot create agent core\n");
        goto fail;
    }

    const struct {
        const char *name;
        int enabled;
        const char *session;
        channel_create_fn create;
    } channel_specs[] = {
        {"tui",    p->cfg.tui.enabled,    p->cfg.tui.session,    channel_create_tui},
        {"mqtt",   p->cfg.mqtt.enabled,   p->cfg.mqtt.session,   channel_create_mqtt},
        {"wechat", p->cfg.wechat.enabled, p->cfg.wechat.session, channel_create_wechat},
        {"wecom",  p->cfg.wecom.enabled,  p->cfg.wecom.session,  channel_create_wecom},
    };
    for (size_t i = 0; i < sizeof(channel_specs) / sizeof(channel_specs[0]); i++) {
        if (!channel_specs[i].enabled) continue;
        struct channel *ch = channel_specs[i].create(&p->mgr, &p->cfg);
        if (!ch) {
            fprintf(stderr, "iot-claw: error: cannot create %s channel\n", channel_specs[i].name);
            goto fail;
        }
        if (claw_attach_channel(p, ch, channel_specs[i].session) != 0) {
            channel_destroy(ch);
            goto fail;
        }
    }
    if (p->cron) {
        p->cron_timer = mg_timer_add(&p->mgr, 1000, MG_TIMER_REPEAT, on_cron_tick, p);
    }

    fprintf(stderr, "iot-claw: model=%s workspace=%s channels=%zu skills=%zu tools=%zu\n",
            p->cfg.model, p->cfg.workspace, p->channel_count,
            skills_count(p->skills), tools_count(p->tools));
    fflush(stderr);

    *priv = p;
    return 0;

fail:
    claw_cleanup(p);
    free(p);
    return -1;
}

static void claw_run(struct claw_private *p) {
    if (!p) return;
    while (s_signo == 0 && !p->stop) {
        mg_mgr_poll(&p->mgr, 100);
    }
}

static void claw_exit(struct claw_private *p) {
    if (!p) return;
    claw_cleanup(p);
    free(p);
}

static int claw_wechat_login(const struct claw_option *opts) {
    struct claw_option defaults;
    memset(&defaults, 0, sizeof(defaults));
    defaults.config_path = "./config.json";
    defaults.debug_level = MG_LL_ERROR;
    const struct claw_option *o = opts ? opts : &defaults;
    const char *config_path = o->config_path ? o->config_path : "./config.json";

    s_signo = 0;
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    mg_log_set(o->debug_level);

    struct claw_config cfg;
    config_defaults(&cfg);
    char err[512];
    if (config_load_file(&cfg, config_path, err, sizeof(err)) != 0) {
        fprintf(stderr, "iot-claw: error: %s\n", err);
        return -1;
    }
    if (strncmp(cfg.wechat.base_url, "http://", 7) != 0 &&
        strncmp(cfg.wechat.base_url, "https://", 8) != 0) {
        fprintf(stderr, "iot-claw: error: config 'wechat.base_url' must start with http:// or https://\n");
        return -1;
    }
    struct wechat_login_result res;
    if (wechat_qr_login(cfg.wechat.base_url, &s_signo, &res) != 0) {
        return -1;
    }
    if (config_save_wechat_credentials(config_path, res.token, res.base_url,
                                       err, sizeof(err)) != 0) {
        fprintf(stderr, "iot-claw: warning: failed to save WeChat token to %s: %s\n",
                config_path, err);
        return -1;
    }
    printf("Saved wechat.token and wechat.base_url to %s (set wechat.enabled=true to enable)\n",
           config_path);
    fflush(stdout);
    return 0;
}

int claw_main(const struct claw_option *opts) {
    if (opts && opts->wechat_login) {
        if (claw_wechat_login(opts) != 0) exit(EXIT_FAILURE);
        return 0;
    }
    struct claw_private *handle = NULL;
    int ret = claw_init(&handle, opts);
    if (ret) exit(EXIT_FAILURE);
    claw_run(handle);
    claw_exit(handle);
    return 0;
}
