#include "claw.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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
#include "gateway.h"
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

struct claw_mqtt_candidate {
    struct claw_private *p;
    struct claw_channel_slot slot;
    mqtt_connect_cb cb;
    void *cb_ud;
    int cancelled;
    struct claw_mqtt_candidate *next_retired;
};

struct claw_private {
    int workspace_fd;
    struct claw_config cfg;
    char config_path[512];
    int config_sync_pending;
    char env_api_key[512];
    char env_gw_token[256];
    int init_log_level;
    struct mg_mgr mgr;
    struct http_dns_state dns;
    int mgr_inited;
    struct skills *skills;
    struct tool_registry *tools;
    struct cron_store *cron;
    struct mg_timer *cron_timer;
    struct tool_executor *executor;
    struct provider *provider;
    struct agent_core *agent_core;
    struct gateway *gateway;
    struct claw_channel_slot channels[CLAW_MAX_CHANNELS];
    size_t channel_count;
    struct claw_mqtt_candidate *mqtt_pending;
    struct claw_mqtt_candidate *mqtt_retired;
    int stop;
};

static void on_request_exit(void *ud) {
    struct claw_private *p = (struct claw_private *)ud;
    if (p) p->stop = 1;
}

/* Length prefixes keep arbitrary broker URLs, account IDs and topics unambiguous. */
static int channel_digest(const char *name, const struct claw_config *cfg,
                          const struct mqtt_hermit_opts *remote, char digest[65]) {
    const char *parts[7] = {0};
    if (remote) {
        parts[0] = "hermit";
        parts[1] = remote->url;
        parts[2] = remote->agent_id;
        parts[3] = remote->topic_prefix;
    } else if (strcmp(name, "mqtt") == 0) {
        parts[0] = "classic";
        parts[1] = cfg->mqtt.url;
        parts[2] = cfg->mqtt.client_id;
        parts[3] = cfg->mqtt.username;
        parts[4] = cfg->mqtt.req_topic;
        parts[5] = cfg->mqtt.resp_topic;
    } else if (strcmp(name, "wechat") == 0) {
        parts[0] = cfg->wechat.account_id[0] ? "account" : "token";
        parts[1] = cfg->wechat.account_id[0] ? cfg->wechat.account_id : cfg->wechat.token;
    } else if (strcmp(name, "wecom") == 0) {
        parts[0] = cfg->wecom.url;
        parts[1] = cfg->wecom.bot_id;
    } else return -1;

    char identity[1536];
    size_t used = 0;
    for (size_t i = 0; parts[i]; i++) {
        int n = snprintf(identity + used, sizeof(identity) - used, "%zu:%s", strlen(parts[i]), parts[i]);
        if (n < 0 || (size_t)n >= sizeof(identity) - used) return -1;
        used += (size_t)n;
    }
    return fs_sha256_hex(identity, digest, 65);
}

static int channel_identity(struct channel *ch, const struct claw_config *cfg,
                            const struct mqtt_hermit_opts *remote, const char *session,
                            char key[160]) {
    const char *name = ch->ops->name;
    if (strcmp(name, "tui") == 0) {
        strcpy(ch->scope, "tui");
        snprintf(key, 160, "%s%s", strncmp(session, "net-", 4) == 0 ? "net-tui-" : "", session);
        return 0;
    }
    char identity[1536], digest[65];
    if (channel_digest(name, cfg, remote, digest) != 0) return -1;
    int n = snprintf(ch->scope, sizeof(ch->scope), "%s:%s", name, digest);
    if (n < 0 || (size_t)n >= sizeof(ch->scope)) return -1;
    n = snprintf(identity, sizeof(identity), "%s:%s", ch->scope, session);
    if (n < 0 || (size_t)n >= sizeof(identity) ||
        fs_sha256_hex(identity, digest, sizeof(digest)) != 0) return -1;
    snprintf(key, 160, "net-%s", digest);
    return 0;
}

static int claw_attach_channel(struct claw_private *p, struct channel *ch, const char *base,
                               const struct mqtt_hermit_opts *remote) {
    char session_key[160];
    if (!p || !ch || !base || p->channel_count >= CLAW_MAX_CHANNELS ||
        channel_identity(ch, &p->cfg, remote, base, session_key) != 0) return -1;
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

static void claw_detach_channel(struct claw_private *p, const char *name) {
    if (!p || !name) return;
    for (size_t i = 0; i < p->channel_count; i++) {
        struct channel *ch = p->channels[i].channel;
        if (!ch || !ch->ops || !ch->ops->name || strcmp(ch->ops->name, name) != 0) continue;
        if (p->channels[i].session) agent_session_cancel(p->channels[i].session);
        channel_stop(ch);
        channel_destroy(ch);
        if (p->channels[i].session) agent_session_destroy(p->channels[i].session);
        if (p->channels[i].memory) memory_destroy(p->channels[i].memory);
        for (size_t j = i + 1; j < p->channel_count; j++) {
            p->channels[j - 1] = p->channels[j];
        }
        p->channel_count--;
        memset(&p->channels[p->channel_count], 0, sizeof(p->channels[0]));
        return;
    }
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
                                        ? p->channels[i].channel->scope
                                        : NULL;
                if (cname && strcmp(cname, job.channel) == 0) {
                    target = &p->channels[i];
                    break;
                }
            }
            /* Never dispatch or consume another account's job, including legacy
             * network records whose original owner cannot be established. */
            if (!target && (strcmp(job.channel, "tui") == 0 || strchr(job.channel, ':') || strcmp(job.channel, "mqtt") == 0 ||
                            strcmp(job.channel, "wechat") == 0 || strcmp(job.channel, "wecom") == 0))
                continue;
            if (!target) {
                MG_INFO(("cron: skipping %s: target channel %s not active", job.id, job.channel));
                if (cron_store_mark_dispatched(p->cron, job.id, now) != 0) {
                    MG_ERROR(("cron: failed to persist skipped job %s", job.id));
                }
                break;
            }
        } else {
            continue;
        }
        if (!target || !target->session || !channel_is_running(target->channel) ||
            channel_mqtt_is_idle_hermit(target->channel)) continue;

        int trc = agent_session_trigger_cron(target->session, &job);
        if (trc == AGENT_TRIGGER_OK) {
            MG_INFO(("cron: started %s (%s)", job.id, job.name));
            break;
        }
        if (trc == AGENT_TRIGGER_BLOCKED) {
            MG_INFO(("cron: dropping blocked job %s (%s)", job.id, job.name));
            if (cron_store_mark_dispatched(p->cron, job.id, now) != 0) {
                MG_ERROR(("cron: failed to persist blocked job %s", job.id));
            }
            break;
        }
        /* Busy/idle failure: try the next due job this tick. */
    }
}

static size_t gw_list_channels(void *ud, struct gateway_channel_status *out, size_t max_out) {
    struct claw_private *p = (struct claw_private *)ud;
    if (!p || !out) return 0;
    size_t n = 0;
    for (size_t i = 0; i < p->channel_count && n < max_out; i++) {
        struct channel *ch = p->channels[i].channel;
        if (!ch || !ch->ops || !ch->ops->name) continue;
        if (channel_mqtt_is_idle_hermit(ch)) continue;
        out[n].name = ch->ops->name;
        out[n].running = channel_is_running(ch);
        n++;
    }
    return n;
}

static int gw_on_model_updated(void *ud, char *err, size_t errlen) {
    struct claw_private *p = (struct claw_private *)ud;
    if (!p || !p->provider) {
        if (err && errlen > 0) snprintf(err, errlen, "provider not initialized");
        return -1;
    }
    if (provider_openai_update(p->provider, &p->cfg) != 0) {
        if (err && errlen > 0) snprintf(err, errlen, "failed to update provider");
        return -1;
    }
    return 0;
}

static int gw_on_reload(void *ud, char *err, size_t errlen) {
    struct claw_private *p = (struct claw_private *)ud;
    if (!p) return -1;
    struct claw_config *next_cfg = (struct claw_config *)calloc(1, sizeof(*next_cfg));
    if (!next_cfg) {
        if (err && errlen > 0) snprintf(err, errlen, "out of memory");
        return -1;
    }
    config_defaults(next_cfg);
    if (config_load_file(next_cfg, p->config_path, err, errlen) != 0) {
        free(next_cfg);
        return -1;
    }
    /* Keep runtime-immutable fields in sync with live listener, channels, and tool contexts. */
    next_cfg->tui = p->cfg.tui;
    next_cfg->mqtt = p->cfg.mqtt;
    next_cfg->wechat = p->cfg.wechat;
    next_cfg->wecom = p->cfg.wecom;
    next_cfg->gateway.enabled = p->cfg.gateway.enabled;
    snprintf(next_cfg->gateway.listen, sizeof(next_cfg->gateway.listen), "%s", p->cfg.gateway.listen);
    snprintf(next_cfg->workspace, sizeof(next_cfg->workspace), "%s", p->cfg.workspace);
    snprintf(next_cfg->sessions_dir, sizeof(next_cfg->sessions_dir), "%s", p->cfg.sessions_dir);
    /* Shell execution parameters and enabled state can be refreshed in place; registration stays fixed. */
    if (next_cfg->shell.cwd[0] == '\0') {
        snprintf(next_cfg->shell.cwd, sizeof(next_cfg->shell.cwd), "%s", next_cfg->workspace);
    }
    if (p->env_api_key[0] != '\0') {
        if (next_cfg->model_count > 0) {
            size_t active = config_model_target_index(next_cfg);
            snprintf(next_cfg->models[active].api_key, sizeof(next_cfg->models[active].api_key),
                     "%s", p->env_api_key);
        }
        snprintf(next_cfg->api_key, sizeof(next_cfg->api_key), "%s", p->env_api_key);
    }
    if (p->env_gw_token[0] != '\0') {
        snprintf(next_cfg->gateway.auth_token, sizeof(next_cfg->gateway.auth_token), "%s",
                 p->env_gw_token);
    }
    config_sync_active_model(next_cfg);
    if (config_roles_enabled(&p->cfg.security) &&
        (!config_roles_enabled(&next_cfg->security) ||
         (p->cfg.security.user_tools_configured && !next_cfg->security.user_tools_configured) ||
         (p->cfg.security.channels_role_count && !next_cfg->security.channels_role_count))) {
        snprintf(err, errlen, "reload would remove channel role policy");
        free(next_cfg);
        return -1;
    }
    if (config_validate(next_cfg, err, errlen) != 0) {
        free(next_cfg);
        return -1;
    }
    struct skills *new_skills = skills_load(p->cfg.workspace);
    if (!new_skills) {
        free(next_cfg);
        if (err && errlen > 0) snprintf(err, errlen, "failed to reload skills");
        return -1;
    }
    struct agent_core *prompt = agent_prepare_prompt(next_cfg, new_skills);
    struct tool_paths *paths = prompt ? tools_prepare_paths(p->tools, next_cfg, p->config_path) : NULL;
    /* Provider allocates all new fields before changing any live field.
     * Everything after it succeeds is a no-fail swap on the event loop. */
    if (!paths || provider_openai_update(p->provider, next_cfg) != 0) {
        if (err && errlen) snprintf(err, errlen, "%s", !prompt ? "failed to rebuild system prompt" :
                                    !paths ? "failed to update protected paths" : "failed to update provider");
        tools_finish_paths(paths, 0);
        agent_core_destroy(prompt);
        skills_destroy(new_skills);
        free(next_cfg);
        return -1;
    }
    tools_finish_paths(paths, 1);
    p->cfg = *next_cfg;
    free(next_cfg);
    http_client_set_ca_file(p->cfg.tls_ca_file);
    tools_update_security(p->tools, &p->cfg.shell, &p->cfg.security);
    agent_commit_prompt(p->agent_core, prompt);
    skills_destroy(p->skills);
    p->skills = new_skills;
    MG_INFO(("gateway: reloaded config and skills (model=%s skills=%zu)",
             p->cfg.model, skills_count(p->skills)));
    return 0;
}

static int gw_skill_loaded(void *ud, const char *id) {
    struct claw_private *p = ud;
    return strcmp(skills_body_status(p->skills, id), "not_loaded") != 0;
}

static int gw_on_skills_changed(void *ud, const char *id, const char **body_status,
                                char *err, size_t errlen) {
    struct claw_private *p = (struct claw_private *)ud;
    if (!p) return -1;
    struct skills *new_skills = skills_load(p->cfg.workspace);
    if (!new_skills) {
        if (err && errlen > 0) snprintf(err, errlen, "failed to reload skills");
        return -1;
    }
    struct agent_core *prompt = agent_prepare_prompt(&p->cfg, new_skills);
    if (!prompt || (body_status && !strcmp(skills_body_status(new_skills, id), "not_loaded"))) {
        agent_core_destroy(prompt);
        skills_destroy(new_skills);
        if (err && errlen) snprintf(err, errlen, "failed to load skill into system prompt");
        return -1;
    }
    agent_commit_prompt(p->agent_core, prompt);
    skills_destroy(p->skills);
    p->skills = new_skills;
    if (body_status) *body_status = skills_body_status(new_skills, id);
    MG_INFO(("gateway: skills reloaded (count=%zu)", skills_count(p->skills)));
    return 0;
}

static int gw_on_prompt_changed(void *ud) {
    struct claw_private *p = (struct claw_private *)ud;
    if (!p || agent_core_invalidate_prompt(p->agent_core) != 0) return -1;
    MG_INFO(("gateway: system prompt reloaded"));
    return 0;
}

static void gw_on_security_changed(void *ud) {
    struct claw_private *p = (struct claw_private *)ud;
    if (!p || !p->tools) return;
    tools_update_security(p->tools, NULL, &p->cfg.security);
    MG_INFO(("gateway: security policy updated"));
}

static int claw_has_channel(const struct claw_private *p, const char *name) {
    if (!p || !name) return 0;
    for (size_t i = 0; i < p->channel_count; i++) {
        struct channel *ch = p->channels[i].channel;
        if (ch && ch->ops && ch->ops->name && strcmp(ch->ops->name, name) == 0) return 1;
    }
    return 0;
}

static void claw_reap_retired(struct claw_private *p) {
    if (!p) return;
    while (p->mqtt_retired) {
        struct claw_mqtt_candidate *cand = p->mqtt_retired;
        p->mqtt_retired = cand->next_retired;
        cand->next_retired = NULL;
        if (cand->slot.session) agent_session_cancel(cand->slot.session);
        if (cand->slot.channel) {
            channel_stop(cand->slot.channel);
            channel_destroy(cand->slot.channel);
        }
        if (cand->slot.session) agent_session_destroy(cand->slot.session);
        if (cand->slot.memory) memory_destroy(cand->slot.memory);
        free(cand);
    }
}

static int gw_on_wechat_confirmed(void *ud, const struct wechat_login_result *res) {
    struct claw_private *p = (struct claw_private *)ud;
    if (!p || !res || !res->token[0] || !res->account_id[0]) return -1;

    if (p->cfg.wechat.pending_cleanup[0]) return -1;
    if (!claw_has_channel(p, "wechat") && p->channel_count >= CLAW_MAX_CHANNELS) return -1;

    struct claw_config *next_cfg = (struct claw_config *)calloc(1, sizeof(*next_cfg));
    if (!next_cfg) return -1;
    *next_cfg = p->cfg;
    next_cfg->wechat.enabled = 1;
    next_cfg->wechat.token_overridden = 0;
    snprintf(next_cfg->wechat.token, sizeof(next_cfg->wechat.token), "%s", res->token);
    if (res->base_url[0]) {
        snprintf(next_cfg->wechat.base_url, sizeof(next_cfg->wechat.base_url), "%s", res->base_url);
    }
    snprintf(next_cfg->wechat.account_id, sizeof(next_cfg->wechat.account_id), "%s", res->account_id);
    if (next_cfg->wechat.session[0] == '\0') {
        snprintf(next_cfg->wechat.session, sizeof(next_cfg->wechat.session), "%s", "wechat");
    }

    char session_key[160];
    struct channel *ch = channel_create_wechat(&p->mgr, next_cfg);
    if (!ch || channel_identity(ch, next_cfg, NULL, next_cfg->wechat.session, session_key) != 0) {
        if (ch) channel_destroy(ch);
        free(next_cfg);
        MG_ERROR(("gateway: failed to create wechat channel after QR login"));
        return -1;
    }
    struct memory *mem = memory_create(p->cfg.sessions_dir, session_key, p->cfg.max_history_messages);
    struct agent_session *session = mem ? agent_session_create(p->agent_core, ch, mem, session_key) : NULL;
    if (!mem || !session) {
        if (session) agent_session_destroy(session);
        if (mem) memory_destroy(mem);
        channel_destroy(ch);
        free(next_cfg);
        MG_ERROR(("gateway: failed to prepare wechat session after QR login"));
        return -1;
    }

    char err[256];
    if (p->config_path[0] &&
        !config_save_committed(config_save_wechat_binding(
            p->config_path, 1, next_cfg->wechat.token, next_cfg->wechat.base_url,
            next_cfg->wechat.account_id, NULL, err, sizeof(err)), &p->config_sync_pending)) {
        MG_ERROR(("gateway: failed to save wechat binding: %s", err));
        agent_session_destroy(session);
        memory_destroy(mem);
        channel_destroy(ch);
        free(next_cfg);
        return -1;
    }

    if (channel_start(ch) != 0) {
        MG_ERROR(("gateway: failed to start wechat channel after QR login"));
        agent_session_destroy(session);
        memory_destroy(mem);
        channel_destroy(ch);
        free(next_cfg);
        return -1;
    }

    claw_detach_channel(p, "wechat");
    p->cfg.wechat = next_cfg->wechat;
    free(next_cfg);
    struct claw_channel_slot *slot = &p->channels[p->channel_count++];
    slot->channel = ch;
    slot->memory = mem;
    slot->session = session;

    MG_INFO(("gateway: wechat bound and started (account_id=%s)", p->cfg.wechat.account_id));
    return 0;
}

static int canonical_path_for_id(const char *path, char out[PATH_MAX]) {
    if (!path || !path[0]) return -1;
    if (realpath(path, out) != NULL) return 0;
    if (errno != ENOENT) return -1;

    char work[PATH_MAX];
    int n = snprintf(work, sizeof(work), "%s", path);
    if (n < 0 || (size_t)n >= sizeof(work)) return -1;
    size_t len = (size_t)n;
    while (len > 1 && work[len - 1] == '/') work[--len] = '\0';

    char suffix[PATH_MAX];
    suffix[0] = '\0';
    for (;;) {
        char *slash = strrchr(work, '/');
        const char *comp = slash ? slash + 1 : work;
        if (!comp[0] || strcmp(comp, ".") == 0 || strcmp(comp, "..") == 0) return -1;
        char next_suffix[PATH_MAX];
        int sn = suffix[0]
                     ? snprintf(next_suffix, sizeof(next_suffix), "%s/%s", comp, suffix)
                     : snprintf(next_suffix, sizeof(next_suffix), "%s", comp);
        if (sn < 0 || (size_t)sn >= sizeof(next_suffix)) return -1;
        memcpy(suffix, next_suffix, (size_t)sn + 1);

        const char *parent = NULL;
        if (!slash) {
            parent = ".";
        } else if (slash == work) {
            work[1] = '\0';
            parent = work;
        } else {
            *slash = '\0';
            while (slash > work + 1 && *(slash - 1) == '/') *--slash = '\0';
            parent = work;
        }

        char base[PATH_MAX];
        if (realpath(parent, base) != NULL) {
            int on = strcmp(base, "/") == 0
                         ? snprintf(out, PATH_MAX, "/%s", suffix)
                         : snprintf(out, PATH_MAX, "%s/%s", base, suffix);
            return (on < 0 || on >= PATH_MAX) ? -1 : 0;
        }
        if (errno != ENOENT || !slash || strcmp(parent, "/") == 0) return -1;
    }
}

static void sha256_update_field(mg_sha256_ctx *ctx, const char *s) {
    char lenbuf[32];
    size_t len = strlen(s);
    int n = snprintf(lenbuf, sizeof(lenbuf), "%zu:", len);
    if (n > 0) mg_sha256_update(ctx, (const unsigned char *)lenbuf, (size_t)n);
    if (len > 0) mg_sha256_update(ctx, (const unsigned char *)s, len);
}

static int cleanup_workspace_id(const struct claw_private *p, char out[65]) {
    if (!p || p->workspace_fd < 0) return -1;
    char ws_real[PATH_MAX], sess_real[PATH_MAX];
    struct stat ws_st;
    if (realpath(p->cfg.workspace, ws_real) == NULL ||
        fstat(p->workspace_fd, &ws_st) != 0 ||
        canonical_path_for_id(p->cfg.sessions_dir, sess_real) != 0) {
        return -1;
    }
    char dev_ino[96];
    int n = snprintf(dev_ino, sizeof(dev_ino), "v2:%ju:%ju",
                     (uintmax_t)ws_st.st_dev, (uintmax_t)ws_st.st_ino);
    if (n < 0 || (size_t)n >= sizeof(dev_ino)) return -1;

    unsigned char digest[32];
    mg_sha256_ctx ctx;
    mg_sha256_init(&ctx);
    sha256_update_field(&ctx, dev_ino);
    sha256_update_field(&ctx, ws_real);
    sha256_update_field(&ctx, sess_real);
    mg_sha256_final(digest, &ctx);
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[i * 2] = hex[(digest[i] >> 4) & 0x0f];
        out[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    out[64] = '\0';
    return 0;
}

/* The disabled binding and cleanup intent share a single atomic config write.
 * Resume only in the originating workspace. Never persist the old token. */
static int finish_wechat_cleanup(struct claw_private *p, char *err, size_t errlen) {
    char *pending = p->cfg.wechat.pending_cleanup;
    if (!pending[0]) return 0;
    char workspace[65], scope[80], cursor[640];
    if (cleanup_workspace_id(p, workspace) || strncmp(workspace, pending, 64) != 0 ||
        fs_sync_parent(p->config_path) != 0) {
        snprintf(err, errlen, "WeChat cleanup pending, check workspace and config directory");
        return -1;
    }
    p->config_sync_pending = 0;
    snprintf(scope, sizeof(scope), "wechat:%.64s", pending + 64);
    int n = snprintf(cursor, sizeof(cursor), "%s/wechat_sync_buf_%.64s.txt",
                     p->cfg.sessions_dir, pending + 128);
    if (n < 0 || (size_t)n >= sizeof(cursor) || !p->cron ||
        cron_store_clear_channel(p->cron, scope) != 0 ||
        (unlink(cursor) != 0 && errno != ENOENT) ||
        (fs_sync_parent(cursor) != 0 && errno != ENOENT)) {
        snprintf(err, errlen, "WeChat disabled, retry unbind to finish cleanup");
        return -1;
    }
    int rc = config_finish_wechat_cleanup(p->config_path, pending, err, errlen);
    if (!config_save_committed(rc, &p->config_sync_pending)) return -1;
    pending[0] = '\0';
    return 0;
}

static int gw_on_wechat_unbind(void *ud, char *err, size_t errlen) {
    struct claw_private *p = (struct claw_private *)ud;
    if (!p) return -1;
    struct wechat_config *wx = &p->cfg.wechat;
    if (wx->pending_cleanup[0]) return finish_wechat_cleanup(p, err, errlen);

    char pending[193] = {0};
    /* Disabled accounts still own jobs and cursors without a live channel. */
    const char *identity = wx->account_id[0] ? wx->account_id : wx->token;
    if (identity[0] &&
        (cleanup_workspace_id(p, pending) ||
         channel_digest("wechat", &p->cfg, NULL, pending + 64) != 0 ||
         fs_sha256_hex(identity, pending + 128, 65) != 0)) {
        snprintf(err, errlen, "failed to identify WeChat cleanup scope");
        return -1;
    }
    int rc = config_save_wechat_binding(p->config_path, 0, "", NULL, "", pending, err, errlen);
    if (!config_save_committed(rc, &p->config_sync_pending)) return -1;
    claw_detach_channel(p, "wechat");
    wx->enabled = 0;
    wx->token_overridden = 0;
    wx->token[0] = '\0';
    wx->account_id[0] = '\0';
    memcpy(wx->pending_cleanup, pending, sizeof(pending));
    return finish_wechat_cleanup(p, err, errlen);
}

static void on_mqtt_candidate_done(void *ud, int ok, const char *err) {
    struct claw_mqtt_candidate *cand = (struct claw_mqtt_candidate *)ud;
    if (!cand || !cand->p) return;
    struct claw_private *p = cand->p;
    mqtt_connect_cb cb = cand->cb;
    void *cb_ud = cand->cb_ud;
    cand->cb = NULL;
    cand->cb_ud = NULL;
    if (p->mqtt_pending == cand) p->mqtt_pending = NULL;

    if (!ok || cand->cancelled) {
        if (!cand->cancelled) {
            cand->next_retired = p->mqtt_retired;
            p->mqtt_retired = cand;
        }
        if (cb) cb(cb_ud, 0, err);
        return;
    }

    claw_detach_channel(p, "mqtt");
    if (p->channel_count >= CLAW_MAX_CHANNELS) {
        cand->next_retired = p->mqtt_retired;
        p->mqtt_retired = cand;
        if (cb) cb(cb_ud, 0, "too many active channels");
        return;
    }
    p->channels[p->channel_count++] = cand->slot;
    memset(&cand->slot, 0, sizeof(cand->slot));
    p->cfg.mqtt.enabled = 1;
    free(cand);
    if (cb) cb(cb_ud, 1, NULL);
}

static int gw_on_mqtt_connect(void *ud, const struct mqtt_hermit_opts *opts,
                              mqtt_connect_cb cb, void *cb_ud, char *err, size_t errlen) {
    struct claw_private *p = (struct claw_private *)ud;
    if (!p || !opts) {
        if (err && errlen > 0) snprintf(err, errlen, "invalid mqtt_connect state");
        return -1;
    }
    if (!claw_has_channel(p, "mqtt") && p->channel_count >= CLAW_MAX_CHANNELS) {
        if (err && errlen > 0) snprintf(err, errlen, "too many active channels");
        return -1;
    }

    if (p->mqtt_pending) {
        struct claw_mqtt_candidate *old = p->mqtt_pending;
        p->mqtt_pending = NULL;
        old->cancelled = 1;
        mqtt_connect_cb old_cb = old->cb;
        void *old_cb_ud = old->cb_ud;
        old->cb = NULL;
        old->cb_ud = NULL;
        if (old->slot.channel) channel_stop(old->slot.channel);
        old->next_retired = p->mqtt_retired;
        p->mqtt_retired = old;
        if (old_cb) old_cb(old_cb_ud, 0, "superseded by new mqtt_connect");
    }

    struct claw_mqtt_candidate *cand = (struct claw_mqtt_candidate *)calloc(1, sizeof(*cand));
    if (!cand) {
        if (err && errlen > 0) snprintf(err, errlen, "out of memory");
        return -1;
    }
    cand->p = p;
    cand->cb = cb;
    cand->cb_ud = cb_ud;

    struct channel *ch = channel_create_mqtt_hermit(&p->mgr, opts, on_mqtt_candidate_done, cand);
    if (!ch) {
        free(cand);
        if (err && errlen > 0) snprintf(err, errlen, "failed to create hermit mqtt channel");
        return -1;
    }
    const char *session_name = p->cfg.mqtt.session[0] ? p->cfg.mqtt.session : "mqtt";
    char session_key[160];
    if (channel_identity(ch, &p->cfg, opts, session_name, session_key) != 0) {
        cand->cancelled = 1;
        cand->cb = NULL;
        channel_destroy(ch);
        free(cand);
        if (err && errlen > 0) snprintf(err, errlen, "failed to build mqtt channel identity");
        return -1;
    }
    struct memory *mem = memory_create(p->cfg.sessions_dir, session_key, p->cfg.max_history_messages);
    struct agent_session *session = mem ? agent_session_create(p->agent_core, ch, mem, session_key) : NULL;
    if (!mem || !session) {
        cand->cancelled = 1;
        cand->cb = NULL;
        if (session) agent_session_destroy(session);
        if (mem) memory_destroy(mem);
        channel_destroy(ch);
        free(cand);
        if (err && errlen > 0) snprintf(err, errlen, "failed to create mqtt session");
        return -1;
    }
    cand->slot.channel = ch;
    cand->slot.memory = mem;
    cand->slot.session = session;
    p->mqtt_pending = cand;
    if (channel_start(ch) != 0) {
        if (p->mqtt_pending == cand) p->mqtt_pending = NULL;
        cand->cancelled = 1;
        cand->cb = NULL;
        agent_session_destroy(session);
        memory_destroy(mem);
        channel_destroy(ch);
        free(cand);
        if (err && errlen > 0) snprintf(err, errlen, "failed to start hermit mqtt channel");
        return -1;
    }
    MG_INFO(("gateway: mqtt_connect started broker=%s agent_id=%s", opts->broker, opts->agent_id));
    return 0;
}

static void claw_cleanup(struct claw_private *p) {
    if (!p) return;
    if (p->config_sync_pending && fs_sync_parent(p->config_path) != 0)
        MG_ERROR(("config directory sync still pending at shutdown"));
    if (p->gateway) {
        gateway_destroy(p->gateway);
        p->gateway = NULL;
    }
    if (p->cron_timer && p->mgr_inited) {
        mg_timer_free(&p->mgr.timers, p->cron_timer);
        mg_free(p->cron_timer);
        p->cron_timer = NULL;
    }
    struct claw_mqtt_candidate *pending = p->mqtt_pending;
    p->mqtt_pending = NULL;
    if (pending) {
        pending->cancelled = 1;
        if (pending->slot.session) agent_session_cancel(pending->slot.session);
        if (pending->slot.channel) channel_stop(pending->slot.channel);
    }
    claw_reap_retired(p);
    for (size_t i = 0; i < p->channel_count; i++) {
        if (p->channels[i].session) agent_session_cancel(p->channels[i].session);
    }
    for (size_t i = 0; i < p->channel_count; i++) {
        if (p->channels[i].channel) channel_stop(p->channels[i].channel);
    }
    if (p->executor) tool_executor_destroy(p->executor);
    if (p->mgr_inited) mg_mgr_free(&p->mgr);
    if (pending) {
        if (pending->slot.channel) channel_destroy(pending->slot.channel);
        if (pending->slot.session) agent_session_destroy(pending->slot.session);
        if (pending->slot.memory) memory_destroy(pending->slot.memory);
        free(pending);
    }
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
    if (p->workspace_fd >= 0) close(p->workspace_fd);
}

static int claw_init(struct claw_private **priv, const struct claw_option *opts) {
    if (!priv) return -1;
    *priv = NULL;

    struct claw_option defaults;
    memset(&defaults, 0, sizeof(defaults));
    defaults.config_path = "./config.json";
    const struct claw_option *o = opts ? opts : &defaults;
    const char *config_path = o->config_path ? o->config_path : "./config.json";

    s_signo = 0;
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    struct claw_private *p = (struct claw_private *)calloc(1, sizeof(*p));
    if (!p) return -1;
    p->workspace_fd = -1;
    config_defaults(&p->cfg);
    if (strlen(config_path) >= sizeof(p->config_path)) {
        fprintf(stderr, "iot-claw: error: config path is too long\n");
        free(p);
        return -1;
    }
    snprintf(p->config_path, sizeof(p->config_path), "%s", config_path);
    p->init_log_level = o->debug_level;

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
        p->cfg.gateway.enabled = 0;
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
    /* Lock the directory inode, so aliases share a lock and no lock file can
     * be replaced. Hold it until every writer (including workers) has stopped. */
    p->workspace_fd = open(p->cfg.workspace, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (p->workspace_fd < 0 || flock(p->workspace_fd, LOCK_EX | LOCK_NB) != 0) {
        fprintf(stderr, "iot-claw: error: cannot lock workspace %s: %s\n",
                p->cfg.workspace, errno == EWOULDBLOCK ? "already in use" : strerror(errno));
        goto fail;
    }
    if (shell_cwd_auto) {
        snprintf(p->cfg.shell.cwd, sizeof(p->cfg.shell.cwd), "%s", p->cfg.workspace);
    }
    const char *env_key = getenv("IOT_CLAW_API_KEY");
    const char *env_gw = getenv("IOT_CLAW_GATEWAY_TOKEN");
    int has_env_key = (env_key && env_key[0] != '\0');
    int has_env_gw = (env_gw && env_gw[0] != '\0');
    if (secret_resolve_all(&p->cfg, err, sizeof(err)) != 0) {
        fprintf(stderr, "iot-claw: error: %s\n", err);
        goto fail;
    }
    if (has_env_key) {
        snprintf(p->env_api_key, sizeof(p->env_api_key), "%s", p->cfg.api_key);
    }
    if (has_env_gw && p->cfg.gateway.enabled) {
        snprintf(p->env_gw_token, sizeof(p->env_gw_token), "%s", p->cfg.gateway.auth_token);
    }
    config_sync_active_model(&p->cfg);
    secret_scrub_env(&p->cfg);
    if (p->cfg.shell.enabled) {
        fprintf(stderr, "iot-claw: warning: shell tool enabled; model can execute commands "
                        "with user filesystem access\n");
    }

    mg_mgr_init(&p->mgr);
    p->mgr_inited = 1;
    http_client_set_ca_file(p->cfg.tls_ca_file);
    http_client_init_dns(&p->mgr, &p->dns);
#if MG_TLS == MG_TLS_BUILTIN
    http_client_init_tls_time();
#endif

    p->skills = skills_load(p->cfg.workspace);
    if (!p->skills) {
        fprintf(stderr, "iot-claw: error: cannot load skills\n");
        goto fail;
    }
    p->tools = tools_load_ex(&p->cfg, p->config_path);
    if (!p->tools) {
        fprintf(stderr, "iot-claw: error: cannot load tools\n");
        goto fail;
    }
    p->cron = cron_store_create(p->cfg.workspace);
    if (p->cron) {
        (void)cron_register_tool(p->tools, p->cron);
    }
    if (!o->tui_mode && p->cfg.wechat.pending_cleanup[0]) {
        if (p->cfg.wechat.enabled) {
            fprintf(stderr, "iot-claw: cannot enable WeChat with unfinished cleanup\n");
            goto fail;
        }
        if (finish_wechat_cleanup(p, err, sizeof(err)) != 0)
            MG_ERROR(("wechat: %s", err));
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
        if (claw_attach_channel(p, ch, channel_specs[i].session, NULL) != 0) {
            channel_destroy(ch);
            goto fail;
        }
    }
    if (p->cron) {
        p->cron_timer = mg_timer_add(&p->mgr, 1000, MG_TIMER_REPEAT, on_cron_tick, p);
    }
    if (p->cfg.gateway.enabled) {
        struct gateway_hooks gw_hooks;
        memset(&gw_hooks, 0, sizeof(gw_hooks));
        gw_hooks.ud = p;
        gw_hooks.cfg = &p->cfg;
        gw_hooks.config_path = p->config_path;
        gw_hooks.config_sync_pending = &p->config_sync_pending;
        gw_hooks.env_api_key = p->env_api_key;
        gw_hooks.orig_log_level = p->init_log_level;
        gw_hooks.list_channels = gw_list_channels;
        gw_hooks.on_model_updated = gw_on_model_updated;
        gw_hooks.on_reload = gw_on_reload;
        gw_hooks.on_wechat_confirmed = gw_on_wechat_confirmed;
        gw_hooks.on_wechat_unbind = gw_on_wechat_unbind;
        gw_hooks.skill_loaded = gw_skill_loaded;
        gw_hooks.on_skills_changed = gw_on_skills_changed;
        gw_hooks.on_prompt_changed = gw_on_prompt_changed;
        gw_hooks.on_security_changed = gw_on_security_changed;
        gw_hooks.on_mqtt_connect = gw_on_mqtt_connect;
        p->gateway = gateway_create(&p->mgr, &gw_hooks);
        if (!p->gateway) {
            fprintf(stderr, "iot-claw: error: cannot start gateway on %s\n", p->cfg.gateway.listen);
            goto fail;
        }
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
    uint64_t sync_timer = 0;
    while (s_signo == 0 && !p->stop) {
        mg_mgr_poll(&p->mgr, 100);
        if (p->config_sync_pending && mg_timer_expired(&sync_timer, 1000, mg_millis()) &&
            fs_sync_parent(p->config_path) == 0)
            p->config_sync_pending = 0;
        claw_reap_retired(p);
        http_client_poll_dns(&p->mgr, &p->dns);
    }
}

static void claw_exit(struct claw_private *p) {
    if (!p) return;
    claw_cleanup(p);
    free(p);
}

int claw_main(const struct claw_option *opts) {
    struct claw_private *handle = NULL;
    int ret = claw_init(&handle, opts);
    if (ret) exit(EXIT_FAILURE);
    claw_run(handle);
    claw_exit(handle);
    return 0;
}
