#include "gateway.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "provider/openai.h"
#include "extension/skills.h"
#include "secret.h"
#include "utils/cJSON.h"
#include "utils/fs_util.h"
#include "utils/http_client.h"

#define GW_MAX_BODY_BYTES (256 * 1024)
#define GW_MAX_HDR_BYTES (16 * 1024)
#define GW_MAX_RECV_BYTES (GW_MAX_BODY_BYTES + GW_MAX_HDR_BYTES)
#define GW_MAX_INFLIGHT_PINGS 8
#define GW_PING_TIMEOUT_SEC 15
#define GW_PING_MAX_RESP_BYTES (64 * 1024)
#define GW_LOG_DEFAULT_DURATION_SEC 1800
#define GW_LOG_MAX_DURATION_SEC 86400
#define GW_LOG_REASON_MAX 256
#define GW_STATE_MAX_BYTES 65536
#define GW_SKILL_MAX_BYTES (64 * 1024)
#define GW_PROMPT_MIN_BYTES 100
#define GW_PROMPT_MAX_BYTES 8192
#define GW_PEM_MAX_BYTES (64 * 1024)

struct gw_ping_req {
    struct gateway *gw;
    struct gw_ping_req *next;
    struct mg_connection *client_conn;
    struct mg_connection *http_conn;
    char *api_key;
    int close_after;
};

struct gw_mqtt_req {
    struct gateway *gw;
    struct gw_mqtt_req *next;
    struct mg_connection *client_conn;
    int close_after;
};

struct gateway {
    struct mg_mgr *mgr;
    struct gateway_hooks hooks;
    struct mg_connection *listen_conn;
    struct mg_timer *log_restore_timer;
    int orig_log_level;
    struct gw_ping_req *pings;
    size_t ping_count;
    struct gw_mqtt_req *mqtt_reqs;
    struct wechat_qr_session *wx_qr;
    struct mg_connection *wx_qr_client;
    int wx_qr_close_after;
};

static int const_time_eq(const char *a, size_t alen, const char *b, size_t blen) {
    if (alen != blen) return 0;
    unsigned char diff = 0;
    for (size_t i = 0; i < alen; i++) {
        diff |= (unsigned char)(a[i] ^ b[i]);
    }
    return diff == 0;
}

static int is_loopback_conn(const struct mg_connection *c) {
    if (!c) return 0;
    if (!c->rem.is_ip6) {
        return c->rem.addr.ip[0] == 127;
    }
    static const unsigned char v4mapped_prefix[12] = {
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff
    };
    if (memcmp(c->rem.addr.ip, v4mapped_prefix, sizeof(v4mapped_prefix)) == 0) {
        return c->rem.addr.ip[12] == 127;
    }
    for (int i = 0; i < 15; i++) {
        if (c->rem.addr.ip[i] != 0) return 0;
    }
    return c->rem.addr.ip[15] == 1;
}

static int check_bearer_auth(const struct mg_http_message *hm, const char *expected) {
    if (!hm || !expected || !expected[0]) return 0;
    struct mg_str *hdr = mg_http_get_header((struct mg_http_message *)hm, "Authorization");
    if (!hdr || hdr->len <= 7) return 0;
    if (strncasecmp(hdr->buf, "Bearer ", 7) != 0) return 0;
    const char *tok = hdr->buf + 7;
    size_t tlen = hdr->len - 7;
    while (tlen > 0 && (tok[tlen - 1] == ' ' || tok[tlen - 1] == '\t')) tlen--;
    return const_time_eq(tok, tlen, expected, strlen(expected));
}

static void reply_json(struct mg_connection *c, int code, cJSON *obj) {
    if (!c) return;
    char *body = obj ? cJSON_PrintUnformatted(obj) : NULL;
    if (!body) {
        mg_http_reply(c, 500, "Content-Type: application/json\r\n", "{\"error\":\"out of memory\"}\n");
        return;
    }
    mg_http_reply(c, code, "Content-Type: application/json\r\n", "%s\n", body);
    free(body);
}

static void reply_error(struct mg_connection *c, int code, const char *msg) {
    cJSON *obj = cJSON_CreateObject();
    if (!obj) {
        mg_http_reply(c, code, "Content-Type: application/json\r\n", "{\"error\":\"internal error\"}\n");
        return;
    }
    cJSON_AddStringToObject(obj, "error", msg ? msg : "error");
    reply_json(c, code, obj);
    cJSON_Delete(obj);
}

static void mask_api_key(const char *key, char *out, size_t outlen) {
    if (!out || outlen == 0) return;
    if (!key || !key[0]) {
        out[0] = '\0';
        return;
    }
    size_t len = strlen(key);
    if (len <= 12) {
        snprintf(out, outlen, "***");
        return;
    }
    snprintf(out, outlen, "***%s", key + len - 4);
}

static int parse_log_level(const char *s, int *out_level) {
    if (!s || !out_level) return -1;
    if (strcmp(s, "error") == 0) {
        *out_level = MG_LL_ERROR;
        return 0;
    }
    if (strcmp(s, "warn") == 0) {
        *out_level = MG_LL_WARN;
        return 0;
    }
    if (strcmp(s, "info") == 0) {
        *out_level = MG_LL_INFO;
        return 0;
    }
    if (strcmp(s, "debug") == 0) {
        *out_level = MG_LL_DEBUG;
        return 0;
    }
    if (strcmp(s, "trace") == 0) {
        *out_level = MG_LL_VERBOSE;
        return 0;
    }
    return -1;
}

static void on_log_restore_timer(void *arg) {
    struct gateway *gw = (struct gateway *)arg;
    if (!gw) return;
    gw->log_restore_timer = NULL;
    mg_log_set(gw->orig_log_level);
    MG_INFO(("gateway: log level restored to %d", gw->orig_log_level));
}

static int valid_opt_string(const cJSON *obj, const char *key, size_t max_len,
                            const char **out_str, char *err, size_t errlen);

static int has_valid_http_url(const char *url) {
    if (!url) return 0;
    const char *rest = NULL;
    if (strncmp(url, "http://", 7) == 0) rest = url + 7;
    else if (strncmp(url, "https://", 8) == 0) rest = url + 8;
    else return 0;
    if (!rest[0] || rest[0] == '/' || rest[0] == '?' || rest[0] == '#' || rest[0] == ':') {
        return 0;
    }
    for (const char *p = rest; *p && *p != '/' && *p != '?' && *p != '#'; p++) {
        if ((unsigned char)*p <= 0x20 || (unsigned char)*p == 0x7F) return 0;
    }
    return 1;
}

static void handle_log_level_switch(struct gateway *gw, struct mg_connection *c, const cJSON *payload) {
    if (!cJSON_IsObject(payload)) {
        reply_error(c, 400, "missing payload");
        return;
    }
    const cJSON *lvl_j = cJSON_GetObjectItemCaseSensitive(payload, "level");
    if (!cJSON_IsString(lvl_j) || !lvl_j->valuestring) {
        reply_error(c, 400, "payload.level must be a string");
        return;
    }
    int mg_level = 0;
    if (parse_log_level(lvl_j->valuestring, &mg_level) != 0) {
        reply_error(c, 400, "invalid log level (expected trace, debug, info, warn, error)");
        return;
    }
    int duration = GW_LOG_DEFAULT_DURATION_SEC;
    const cJSON *dur_j = cJSON_GetObjectItemCaseSensitive(payload, "duration_seconds");
    if (dur_j) {
        if (!cJSON_IsNumber(dur_j)) {
            reply_error(c, 400, "payload.duration_seconds must be a number");
            return;
        }
        double dv = cJSON_GetNumberValue(dur_j);
        if (!(dv >= 0 && dv <= GW_LOG_MAX_DURATION_SEC) || dv != (double)(int)dv) {
            reply_error(c, 400, "payload.duration_seconds must be an integer in 0..86400");
            return;
        }
        duration = (int)dv;
    }
    const char *reason = NULL;
    char err[256];
    if (valid_opt_string(payload, "reason", GW_LOG_REASON_MAX, &reason, err, sizeof(err)) != 0) {
        reply_error(c, 400, err);
        return;
    }

    struct mg_timer *new_timer = NULL;
    if (duration > 0) {
        new_timer = mg_timer_add(gw->mgr, (uint64_t)duration * 1000ULL,
                                 MG_TIMER_ONCE, on_log_restore_timer, gw);
        if (!new_timer) {
            reply_error(c, 500, "failed to schedule log restore timer");
            return;
        }
    }
    if (gw->log_restore_timer) {
        mg_timer_free(&gw->mgr->timers, gw->log_restore_timer);
        mg_free(gw->log_restore_timer);
    }
    gw->log_restore_timer = new_timer;
    mg_log_set(mg_level);
    MG_INFO(("gateway: log level switched to %s (mg=%d, duration=%ds, reason=%s)",
             lvl_j->valuestring, mg_level, duration, reason ? reason : ""));

    cJSON *res = cJSON_CreateObject();
    if (!res) {
        reply_error(c, 500, "out of memory");
        return;
    }
    cJSON_AddStringToObject(res, "status", "switched");
    cJSON_AddStringToObject(res, "to", lvl_j->valuestring);
    reply_json(c, 200, res);
    cJSON_Delete(res);
}

static struct model_config *find_model_entry(struct claw_config *cfg, const char *name) {
    if (!cfg || cfg->model_count == 0) return NULL;
    if (!name || !name[0]) {
        return &cfg->models[0];
    }
    for (size_t i = 0; i < cfg->model_count; i++) {
        if (strcmp(cfg->models[i].model_name, name) == 0 ||
            strcmp(cfg->models[i].model, name) == 0) {
            return &cfg->models[i];
        }
    }
    return NULL;
}

static int valid_opt_string(const cJSON *obj, const char *key, size_t max_len,
                            const char **out_str, char *err, size_t errlen) {
    *out_str = NULL;
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!item) return 0;
    if (!cJSON_IsString(item) || !item->valuestring) {
        snprintf(err, errlen, "payload.%s must be a string", key);
        return -1;
    }
    if (strlen(item->valuestring) >= max_len) {
        snprintf(err, errlen, "payload.%s is too long", key);
        return -1;
    }
    for (const char *p = item->valuestring; *p; p++) {
        unsigned char ch = (unsigned char)*p;
        if (ch < 0x20 || ch == 0x7F) {
            snprintf(err, errlen, "payload.%s contains invalid control characters", key);
            return -1;
        }
    }
    *out_str = item->valuestring;
    return 0;
}

static void handle_model_config(struct gateway *gw, struct mg_connection *c, const cJSON *payload) {
    struct claw_config *cfg = gw->hooks.cfg;
    if (!cfg || !cJSON_IsObject(payload)) {
        reply_error(c, 400, "missing payload");
        return;
    }

    const char *model_name = NULL;
    const char *api_key = NULL;
    const char *api_base = NULL;
    const char *model = NULL;
    const char *provider = NULL;
    char err[256];
    if (valid_opt_string(payload, "model_name", sizeof(cfg->models[0].model_name), &model_name, err, sizeof(err)) != 0 ||
        valid_opt_string(payload, "api_key", sizeof(cfg->models[0].api_key), &api_key, err, sizeof(err)) != 0 ||
        valid_opt_string(payload, "api_base", sizeof(cfg->models[0].api_base), &api_base, err, sizeof(err)) != 0 ||
        valid_opt_string(payload, "model", sizeof(cfg->models[0].model), &model, err, sizeof(err)) != 0 ||
        valid_opt_string(payload, "provider", sizeof(cfg->models[0].provider), &provider, err, sizeof(err)) != 0) {
        reply_error(c, 400, err);
        return;
    }
    if (api_base && api_base[0] && !has_valid_http_url(api_base)) {
        reply_error(c, 400, "payload.api_base must be a valid http:// or https:// URL");
        return;
    }
    if (provider && provider[0] && strcmp(provider, "openai") != 0) {
        reply_error(c, 400, "unsupported payload.provider (expected openai)");
        return;
    }
    const cJSON *enabled_j = cJSON_GetObjectItemCaseSensitive(payload, "enabled");
    if (enabled_j && !cJSON_IsBool(enabled_j)) {
        reply_error(c, 400, "payload.enabled must be a boolean");
        return;
    }

    struct claw_config *backup = (struct claw_config *)malloc(sizeof(*backup));
    if (!backup) {
        reply_error(c, 500, "out of memory");
        return;
    }
    *backup = *cfg;
    if (cfg->model_count == 0) config_sync_active_model(cfg);

    struct model_config *target = NULL;
    if (!model_name || !model_name[0]) {
        /* Unnamed writes target slot zero, not the current failover model. */
        target = &cfg->models[0];
    } else {
        target = find_model_entry(cfg, model_name);
        if (!target) {
            if (cfg->model_count >= CLAW_MAX_MODELS) {
                *cfg = *backup;
                free(backup);
                reply_error(c, 400, "model_list is full");
                return;
            }
            target = &cfg->models[cfg->model_count++];
            memset(target, 0, sizeof(*target));
            snprintf(target->model_name, sizeof(target->model_name), "%s", model_name);
            snprintf(target->model, sizeof(target->model), "%s", model_name);
            snprintf(target->provider, sizeof(target->provider), "%s", "openai");
            snprintf(target->api_base, sizeof(target->api_base), "%s", cfg->api_base);
            target->enabled = 1;
        }
    }

    if (api_base && api_base[0] && api_key == NULL &&
        strcmp(target->api_base, api_base) != 0) {
        *cfg = *backup;
        free(backup);
        reply_error(c, 400, "changing api_base requires explicit payload.api_key");
        return;
    }
    if (model && model[0]) snprintf(target->model, sizeof(target->model), "%s", model);
    if (provider && provider[0]) snprintf(target->provider, sizeof(target->provider), "%s", provider);
    if (api_base && api_base[0]) snprintf(target->api_base, sizeof(target->api_base), "%s", api_base);
    if (api_key) snprintf(target->api_key, sizeof(target->api_key), "%s", api_key);
    if (enabled_j) target->enabled = cJSON_IsTrue(enabled_j) ? 1 : 0;

    config_sync_active_model(cfg);

    if (gw->hooks.on_model_updated &&
        gw->hooks.on_model_updated(gw->hooks.ud, err, sizeof(err)) != 0) {
        *cfg = *backup;
        free(backup);
        reply_error(c, 500, err[0] ? err : "failed to apply model config");
        return;
    }
    if (gw->hooks.config_path && gw->hooks.config_path[0]) {
        int rc = config_save_models(gw->hooks.config_path, cfg, gw->hooks.env_api_key,
                                    err, sizeof(err));
        if (!config_save_committed(rc, gw->hooks.config_sync_pending)) {
            char ignore_err[64];
            *cfg = *backup;
            free(backup);
            if (gw->hooks.on_model_updated) {
                (void)gw->hooks.on_model_updated(gw->hooks.ud, ignore_err, sizeof(ignore_err));
            }
            reply_error(c, 500, err);
            return;
        }
    }
    free(backup);

    cJSON *res = cJSON_CreateObject();
    if (!res) {
        reply_error(c, 500, "out of memory");
        return;
    }
    cJSON_AddStringToObject(res, "status", "updated");
    reply_json(c, 200, res);
    cJSON_Delete(res);
}

static void handle_model_list(struct gateway *gw, struct mg_connection *c, const cJSON *payload) {
    struct claw_config *cfg = gw ? gw->hooks.cfg : NULL;
    if (!cfg) {
        reply_error(c, 500, "missing config");
        return;
    }
    if (payload && !cJSON_IsNull(payload) && !cJSON_IsObject(payload)) {
        reply_error(c, 400, "payload must be an object");
        return;
    }
    if (cfg->model_count == 0) config_sync_active_model(cfg);
    size_t active = config_active_model_index(cfg);

    cJSON *res = cJSON_CreateObject();
    cJSON *arr = res ? cJSON_AddArrayToObject(res, "models") : NULL;
    if (!res || !arr) {
        cJSON_Delete(res);
        reply_error(c, 500, "out of memory");
        return;
    }
    for (size_t i = 0; i < cfg->model_count; i++) {
        const struct model_config *m = &cfg->models[i];
        cJSON *obj = cJSON_CreateObject();
        if (!obj) {
            cJSON_Delete(res);
            reply_error(c, 500, "out of memory");
            return;
        }
        char masked[64];
        mask_api_key(m->api_key, masked, sizeof(masked));
        cJSON_AddStringToObject(obj, "model_name", m->model_name);
        cJSON_AddStringToObject(obj, "model", m->model);
        cJSON_AddStringToObject(obj, "provider", m->provider[0] ? m->provider : "openai");
        cJSON_AddStringToObject(obj, "api_base", m->api_base);
        cJSON_AddStringToObject(obj, "api_key", masked);
        cJSON_AddBoolToObject(obj, "has_api_key", m->api_key[0] != '\0' ? 1 : 0);
        cJSON_AddBoolToObject(obj, "enabled", m->enabled ? 1 : 0);
        cJSON_AddBoolToObject(obj, "active", i == active ? 1 : 0);
        cJSON_AddItemToArray(arr, obj);
    }
    cJSON_AddNumberToObject(res, "count", (double)cfg->model_count);
    cJSON_AddStringToObject(res, "active_model",
                            active < cfg->model_count ? cfg->models[active].model_name : "");
    reply_json(c, 200, res);
    cJSON_Delete(res);
}

static void handle_model_status(struct gateway *gw, struct mg_connection *c, const cJSON *payload) {
    struct claw_config *cfg = gw->hooks.cfg;
    if (!cfg) {
        reply_error(c, 500, "missing config");
        return;
    }
    if (cfg->model_count == 0) config_sync_active_model(cfg);

    const char *req_name = NULL;
    if (payload && !cJSON_IsNull(payload)) {
        if (!cJSON_IsObject(payload)) {
            reply_error(c, 400, "payload must be an object");
            return;
        }
        const cJSON *mn = cJSON_GetObjectItemCaseSensitive(payload, "model_name");
        if (mn) {
            if (!cJSON_IsString(mn) || !mn->valuestring) {
                reply_error(c, 400, "payload.model_name must be a string");
                return;
            }
            req_name = mn->valuestring;
        }
    }

    struct model_config *m = find_model_entry(cfg, req_name);
    if (!m) {
        reply_error(c, 404, "model not found");
        return;
    }

    char masked[64];
    mask_api_key(m->api_key, masked, sizeof(masked));

    cJSON *res = cJSON_CreateObject();
    if (!res) {
        reply_error(c, 500, "out of memory");
        return;
    }
    cJSON_AddStringToObject(res, "model_name", m->model_name);
    cJSON_AddStringToObject(res, "model", m->model);
    cJSON_AddStringToObject(res, "provider", m->provider[0] ? m->provider : "openai");
    cJSON_AddStringToObject(res, "api_base", m->api_base);
    cJSON_AddBoolToObject(res, "enabled", m->enabled ? 1 : 0);
    cJSON_AddStringToObject(res, "api_key", masked);
    cJSON_AddBoolToObject(res, "has_api_key", m->api_key[0] != '\0' ? 1 : 0);
    reply_json(c, 200, res);
    cJSON_Delete(res);
}

static void unlink_ping(struct gateway *gw, struct gw_ping_req *ping) {
    if (!gw || !ping) return;
    struct gw_ping_req **pp = &gw->pings;
    while (*pp) {
        if (*pp == ping) {
            *pp = ping->next;
            if (gw->ping_count > 0) gw->ping_count--;
            return;
        }
        pp = &(*pp)->next;
    }
}

static void on_ping_done(void *userdata, const struct http_response *resp) {
    struct gw_ping_req *ping = (struct gw_ping_req *)userdata;
    if (!ping) return;
    ping->http_conn = NULL;
    unlink_ping(ping->gw, ping);

    if (ping->client_conn && !ping->client_conn->is_closing && !ping->client_conn->is_draining) {
        cJSON *res = cJSON_CreateObject();
        if (!res) {
            reply_error(ping->client_conn, 500, "out of memory");
        } else if (resp && !resp->error && resp->status >= 200 && resp->status < 300) {
            cJSON_AddStringToObject(res, "status", "ok");
            reply_json(ping->client_conn, 200, res);
        } else {
            char raw_err[256];
            if (!resp) {
                snprintf(raw_err, sizeof(raw_err), "http request failed");
            } else if (resp->error) {
                snprintf(raw_err, sizeof(raw_err), "%s", resp->error);
            } else {
                snprintf(raw_err, sizeof(raw_err), "HTTP %d", resp->status);
            }
            char *safe = secret_redact_dup(ping->api_key, resp && resp->error ? resp->error : raw_err);
            cJSON_AddStringToObject(res, "status", "failed");
            cJSON_AddStringToObject(res, "error", safe ? safe : "request failed");
            free(safe);
            reply_json(ping->client_conn, 200, res);
        }
        cJSON_Delete(res);
        if (ping->close_after) {
            ping->client_conn->is_draining = 1;
        }
    }

    free(ping->api_key);
    free(ping);
}

static void handle_model_ping(struct gateway *gw, struct mg_connection *c,
                              const struct mg_http_message *hm, const cJSON *payload) {
    struct claw_config *cfg = gw->hooks.cfg;
    if (!cfg) {
        reply_error(c, 500, "missing config");
        return;
    }
    if (cfg->model_count && !cfg->models[config_model_target_index(cfg)].enabled) {
        reply_error(c, 503, "no enabled model");
        return;
    }
    if (gw->ping_count >= GW_MAX_INFLIGHT_PINGS) {
        reply_error(c, 429, "too many concurrent model_ping requests");
        return;
    }
    const char *api_key = cfg->api_key;
    const char *api_base = cfg->api_base;
    const char *model = cfg->model;
    char err[256];

    if (payload && !cJSON_IsNull(payload)) {
        if (!cJSON_IsObject(payload)) {
            reply_error(c, 400, "payload must be an object");
            return;
        }
        const char *p_key = NULL;
        const char *p_base = NULL;
        const char *p_model = NULL;
        const char *p_prov = NULL;
        if (valid_opt_string(payload, "api_key", sizeof(cfg->api_key), &p_key, err, sizeof(err)) != 0 ||
            valid_opt_string(payload, "api_base", sizeof(cfg->api_base), &p_base, err, sizeof(err)) != 0 ||
            valid_opt_string(payload, "model", sizeof(cfg->model), &p_model, err, sizeof(err)) != 0 ||
            valid_opt_string(payload, "provider", sizeof(cfg->models[0].provider), &p_prov, err, sizeof(err)) != 0) {
            reply_error(c, 400, err);
            return;
        }
        if (p_prov && p_prov[0] && strcmp(p_prov, "openai") != 0) {
            reply_error(c, 400, "unsupported payload.provider (expected openai)");
            return;
        }
        if (p_key) api_key = p_key;
        if (p_base && p_base[0]) {
            if (!p_key && strcmp(p_base, cfg->api_base) != 0) {
                reply_error(c, 400, "api_base override requires explicit payload.api_key");
                return;
            }
            api_base = p_base;
        }
        if (p_model && p_model[0]) model = p_model;
    }

    /* Overrides can select a configured model other than the active one. */
    int disabled = 0;
    for (size_t i = 0; i < cfg->model_count; i++) {
        const struct model_config *m = &cfg->models[i];
        if (strcmp(m->model, model) || strcmp(m->api_base, api_base)) continue;
        disabled = !m->enabled;
        if (!disabled) break;
    }
    if (disabled) {
        reply_error(c, 503, "model disabled");
        return;
    }
    if (!has_valid_http_url(api_base)) {
        reply_error(c, 400, "api_base must be a valid http:// or https:// URL");
        return;
    }
    if (!model || !model[0]) {
        reply_error(c, 400, "model must not be empty");
        return;
    }

    char *url = openai_chat_url(api_base);
    if (!url) {
        reply_error(c, 500, "out of memory");
        return;
    }

    cJSON *req = cJSON_CreateObject();
    cJSON *msgs = req ? cJSON_AddArrayToObject(req, "messages") : NULL;
    cJSON *m0 = msgs ? cJSON_CreateObject() : NULL;
    if (!req || !msgs || !m0) {
        cJSON_Delete(req);
        free(url);
        reply_error(c, 500, "out of memory");
        return;
    }
    cJSON_AddStringToObject(req, "model", model);
    cJSON_AddStringToObject(m0, "role", "user");
    cJSON_AddStringToObject(m0, "content", "ping");
    cJSON_AddItemToArray(msgs, m0);
    cJSON_AddNumberToObject(req, "max_tokens", 1);
    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (!body) {
        free(url);
        reply_error(c, 500, "out of memory");
        return;
    }

    size_t hlen = 160 + strlen(api_key ? api_key : "");
    char *headers = (char *)malloc(hlen);
    struct gw_ping_req *ping = (struct gw_ping_req *)calloc(1, sizeof(*ping));
    if (!headers || !ping) {
        free(headers);
        free(ping);
        free(body);
        free(url);
        reply_error(c, 500, "out of memory");
        return;
    }
    if (api_key && api_key[0]) {
        snprintf(headers, hlen,
                 "Content-Type: application/json\r\n"
                 "Authorization: Bearer %s\r\n",
                 api_key);
    } else {
        snprintf(headers, hlen, "Content-Type: application/json\r\n");
    }

    ping->gw = gw;
    ping->client_conn = c;
    struct mg_str *cc = mg_http_get_header((struct mg_http_message *)hm, "Connection");
    ping->close_after = (cc != NULL && mg_strcasecmp(*cc, mg_str("close")) == 0);
    ping->api_key = strdup(api_key ? api_key : "");
    if (!ping->api_key) {
        free(headers);
        free(ping);
        free(body);
        free(url);
        reply_error(c, 500, "out of memory");
        return;
    }

    struct http_request hreq;
    memset(&hreq, 0, sizeof(hreq));
    hreq.method = "POST";
    hreq.url = url;
    hreq.headers = headers;
    hreq.body = body;
    hreq.body_len = strlen(body);
    hreq.timeout_sec = GW_PING_TIMEOUT_SEC;
    hreq.max_response_bytes = GW_PING_MAX_RESP_BYTES;

    ping->next = gw->pings;
    gw->pings = ping;
    gw->ping_count++;
    int rc = http_request_async_conn(gw->mgr, &hreq, on_ping_done, ping, &ping->http_conn);
    free(headers);
    free(body);
    free(url);
    if (rc != 0) {
        unlink_ping(gw, ping);
        free(ping->api_key);
        free(ping);
        cJSON *res = cJSON_CreateObject();
        if (res) {
            cJSON_AddStringToObject(res, "status", "failed");
            cJSON_AddStringToObject(res, "error", "failed to start HTTP request");
            reply_json(c, 200, res);
            cJSON_Delete(res);
        } else {
            reply_error(c, 500, "out of memory");
        }
    }
}

static void on_wx_qr_ready(void *ud, int ok, const char *qrcode,
                           const char *qrcode_url, const char *err) {
    struct gateway *gw = (struct gateway *)ud;
    if (!gw) return;
    struct mg_connection *c = gw->wx_qr_client;
    int close_after = gw->wx_qr_close_after;
    gw->wx_qr_client = NULL;
    gw->wx_qr_close_after = 0;

    if (!ok) {
        if (gw->wx_qr) {
            wechat_qr_async_cancel(gw->wx_qr);
            gw->wx_qr = NULL;
        }
        if (c && !c->is_closing && !c->is_draining) {
            reply_error(c, 502, err ? err : "failed to fetch WeChat QR code");
            if (close_after) c->is_draining = 1;
        }
        return;
    }

    if (c && !c->is_closing && !c->is_draining) {
        cJSON *res = cJSON_CreateObject();
        if (!res) {
            reply_error(c, 500, "out of memory");
        } else {
            cJSON_AddStringToObject(res, "qrcode", qrcode ? qrcode : "");
            cJSON_AddStringToObject(res, "qrcode_url", qrcode_url ? qrcode_url : "");
            reply_json(c, 200, res);
            cJSON_Delete(res);
        }
        if (close_after) c->is_draining = 1;
    }
}

static void on_wx_qr_confirmed(void *ud, const struct wechat_login_result *res) {
    struct gateway *gw = (struct gateway *)ud;
    if (!gw) return;
    if (gw->wx_qr) {
        wechat_qr_async_cancel(gw->wx_qr);
        gw->wx_qr = NULL;
    }
    if (res && gw->hooks.on_wechat_confirmed) {
        (void)gw->hooks.on_wechat_confirmed(gw->hooks.ud, res);
    }
}

static void handle_weixin_qrcode(struct gateway *gw, struct mg_connection *c,
                                 const struct mg_http_message *hm) {
    struct claw_config *cfg = gw->hooks.cfg;
    if (!cfg) {
        reply_error(c, 500, "missing config");
        return;
    }
    if (cfg->wechat.pending_cleanup[0]) {
        reply_error(c, 409, "wechat unbind cleanup pending");
        return;
    }
    if (gw->wx_qr_client && !gw->wx_qr_client->is_closing && !gw->wx_qr_client->is_draining) {
        reply_error(gw->wx_qr_client, 409, "superseded by new weixin_qrcode request");
        if (gw->wx_qr_close_after) gw->wx_qr_client->is_draining = 1;
    }
    gw->wx_qr_client = NULL;
    gw->wx_qr_close_after = 0;
    if (gw->wx_qr) {
        wechat_qr_async_cancel(gw->wx_qr);
        gw->wx_qr = NULL;
    }

    struct mg_str *cc = mg_http_get_header((struct mg_http_message *)hm, "Connection");
    gw->wx_qr_client = c;
    gw->wx_qr_close_after = (cc != NULL && mg_strcasecmp(*cc, mg_str("close")) == 0);
    gw->wx_qr = wechat_qr_async_start(gw->mgr, cfg->wechat.base_url,
                                      on_wx_qr_ready, on_wx_qr_confirmed, gw);
    if (!gw->wx_qr) {
        gw->wx_qr_client = NULL;
        gw->wx_qr_close_after = 0;
        reply_error(c, 500, "failed to start WeChat QR login");
    }
}

static void handle_weixin_status(struct gateway *gw, struct mg_connection *c) {
    struct claw_config *cfg = gw->hooks.cfg;
    if (!cfg) {
        reply_error(c, 500, "missing config");
        return;
    }
    /* Older login clients saved the token without an account ID. */
    int bound = cfg->wechat.enabled && !cfg->wechat.token_overridden &&
                config_valid_wechat_token(cfg->wechat.token);
    cJSON *res = cJSON_CreateObject();
    if (!res) {
        reply_error(c, 500, "out of memory");
        return;
    }
    cJSON_AddBoolToObject(res, "bound", bound);
    cJSON_AddStringToObject(res, "account_id", bound ? cfg->wechat.account_id : "");
    reply_json(c, 200, res);
    cJSON_Delete(res);
}

static void handle_weixin_unbind(struct gateway *gw, struct mg_connection *c) {
    char err[256];
    err[0] = '\0';
    if (gw->hooks.on_wechat_unbind &&
        gw->hooks.on_wechat_unbind(gw->hooks.ud, err, sizeof(err)) != 0) {
        reply_error(c, 500, err[0] ? err : "failed to unbind wechat");
        return;
    }
    if (gw->wx_qr_client && !gw->wx_qr_client->is_closing && !gw->wx_qr_client->is_draining) {
        reply_error(gw->wx_qr_client, 409, "wechat unbound");
        if (gw->wx_qr_close_after) gw->wx_qr_client->is_draining = 1;
    }
    gw->wx_qr_client = NULL;
    gw->wx_qr_close_after = 0;
    if (gw->wx_qr) {
        wechat_qr_async_cancel(gw->wx_qr);
        gw->wx_qr = NULL;
    }

    cJSON *res = cJSON_CreateObject();
    if (!res) {
        reply_error(c, 500, "out of memory");
        return;
    }
    cJSON_AddStringToObject(res, "status", "unbound");
    reply_json(c, 200, res);
    cJSON_Delete(res);
}

static void hmac_sha256(const unsigned char *key, size_t key_len,
                        const unsigned char *data, size_t data_len,
                        unsigned char out[32]) {
    unsigned char k_pad[64];
    unsigned char tk[32];
    if (key_len > 64) {
        mg_sha256_ctx ctx;
        mg_sha256_init(&ctx);
        mg_sha256_update(&ctx, key, key_len);
        mg_sha256_final(tk, &ctx);
        key = tk;
        key_len = 32;
    }
    memset(k_pad, 0, sizeof(k_pad));
    memcpy(k_pad, key, key_len);

    unsigned char ipad[64];
    unsigned char opad[64];
    for (int i = 0; i < 64; i++) {
        ipad[i] = k_pad[i] ^ 0x36;
        opad[i] = k_pad[i] ^ 0x5c;
    }
    unsigned char inner[32];
    mg_sha256_ctx ictx;
    mg_sha256_init(&ictx);
    mg_sha256_update(&ictx, ipad, 64);
    if (data_len > 0) mg_sha256_update(&ictx, data, data_len);
    mg_sha256_final(inner, &ictx);

    mg_sha256_ctx octx;
    mg_sha256_init(&octx);
    mg_sha256_update(&octx, opad, 64);
    mg_sha256_update(&octx, inner, 32);
    mg_sha256_final(out, &octx);
}

static void update_mac_hex(const char *key, const char *data, size_t data_len, char expected[65]) {
    unsigned char mac[32];
    hmac_sha256((const unsigned char *)key, strlen(key),
                (const unsigned char *)(data ? data : ""), data_len, mac);
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        expected[i * 2] = hex[(mac[i] >> 4) & 0x0f];
        expected[i * 2 + 1] = hex[mac[i] & 0x0f];
    }
    expected[64] = '\0';
}

static int verify_hmac_hex(const char *key, const char *data, size_t data_len, const char *sig_hex) {
    if (!key || !key[0] || !sig_hex || strlen(sig_hex) != 64) return 0;
    char expected[65], norm[65];
    update_mac_hex(key, data, data_len, expected);
    for (int i = 0; i < 64; i++) {
        norm[i] = (char)tolower((unsigned char)sig_hex[i]);
    }
    norm[64] = '\0';
    return const_time_eq(expected, 64, norm, 64);
}

static int decode_base64_alloc(const char *b64, size_t max_decoded, char **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0;
    if (!b64 || !b64[0]) return -1;
    size_t slen = strlen(b64);
    if (slen % 4 != 0) return -1;
    /* Reject '=' padding anywhere except the last 1 or 2 characters. */
    for (size_t i = 0; i < slen; i++) {
        if (b64[i] == '=') {
            if (i < slen - 2) return -1;
            if (i == slen - 2 && b64[slen - 1] != '=') return -1;
        }
    }
    size_t cap = (slen / 4) * 3 + 1;
    if (cap > max_decoded + 4) return -1;
    char *buf = (char *)malloc(cap);
    if (!buf) return -1;
    size_t dlen = mg_base64_decode(b64, slen, buf, cap);
    if (dlen == 0 || dlen > max_decoded || memchr(buf, '\0', dlen) != NULL) {
        free(buf);
        return -1;
    }
    buf[dlen] = '\0';
    *out_buf = buf;
    *out_len = dlen;
    return 0;
}

static int write_file_atomic(const char *path, const char *data, size_t len) {
    struct stat st;
    if (lstat(path, &st) == 0 && (S_ISLNK(st.st_mode) || S_ISDIR(st.st_mode))) return -1;
    char tmp[768];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp.XXXXXX", path);
    if (n < 0 || (size_t)n >= sizeof(tmp)) return -1;
    int fd = mkstemp(tmp);
    if (fd < 0) return -1;
    size_t off = 0;
    int err = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            err = 1;
            break;
        }
        off += (size_t)w;
    }
    if (!err && (fchmod(fd, 0644) != 0 || fsync(fd) != 0)) err = 1;
    if (close(fd) != 0) err = 1;
    if (err || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return fs_sync_parent(path) == 0 ? 0 : -2; /* -2 means rename already happened. */
}

static int path_within_root_gw(const char *root, const char *cand) {
    size_t rlen = strlen(root);
    if (strncmp(cand, root, rlen) != 0) return 0;
    return cand[rlen] == '\0' || cand[rlen] == '/';
}

static void sha256_hex(const unsigned char *data, size_t len, char out[65]) {
    unsigned char digest[32];
    mg_sha256_ctx ctx;
    mg_sha256_init(&ctx);
    if (len > 0 && data) mg_sha256_update(&ctx, data, len);
    mg_sha256_final(digest, &ctx);
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[i * 2] = hex[(digest[i] >> 4) & 0x0f];
        out[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    out[64] = '\0';
}

static int build_update_signature_payload(char *out, size_t out_cap, const char *kind,
                                          const char *operation, const char *target,
                                          const char *version, const unsigned char *content,
                                          size_t content_len) {
    char digest[65];
    sha256_hex(content, content_len, digest);
    int n = snprintf(out, out_cap, "%s\n%s\n%s\n%s\n%s\n", kind, operation,
                     target ? target : "", version, digest);
    return (n < 0 || (size_t)n >= out_cap) ? -1 : 0;
}

static int version_cmp(const char *a, const char *b) {
    while (*a || *b) {
        if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
            while (*a == '0') a++;
            while (*b == '0') b++;
            const char *sa = a;
            const char *sb = b;
            while (isdigit((unsigned char)*a)) a++;
            while (isdigit((unsigned char)*b)) b++;
            size_t la = (size_t)(a - sa);
            size_t lb = (size_t)(b - sb);
            if (la != lb) return la < lb ? -1 : 1;
            int c = memcmp(sa, sb, la);
            if (c != 0) return c < 0 ? -1 : 1;
        } else {
            unsigned char ca = (unsigned char)*a;
            unsigned char cb = (unsigned char)*b;
            if (ca != cb) return ca < cb ? -1 : 1;
            if (ca == 0) break;
            a++;
            b++;
        }
    }
    return 0;
}

static int gateway_versions_path(const struct gateway *gw, char *out, size_t out_cap) {
    if (!gw || !gw->hooks.cfg || !gw->hooks.cfg->workspace[0]) return -1;
    int n = snprintf(out, out_cap, "%s/.gateway_versions.json", gw->hooks.cfg->workspace);
    return (n < 0 || (size_t)n >= out_cap) ? -1 : 0;
}

static cJSON *load_version_state(const struct gateway *gw, char *err, size_t errlen) {
    char path[704];
    if (gateway_versions_path(gw, path, sizeof(path)) != 0) {
        snprintf(err, errlen, "gateway version state path too long");
        return NULL;
    }
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT) return cJSON_CreateObject();
        snprintf(err, errlen, "failed to open gateway version state");
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > GW_STATE_MAX_BYTES) {
        close(fd);
        snprintf(err, errlen, "invalid gateway version state file");
        return NULL;
    }
    size_t sz = (size_t)st.st_size;
    char *buf = (char *)malloc(sz + 1);
    if (!buf) {
        close(fd);
        snprintf(err, errlen, "out of memory");
        return NULL;
    }
    size_t off = 0;
    while (off < sz) {
        ssize_t n = read(fd, buf + off, sz - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        off += (size_t)n;
    }
    close(fd);
    if (off != sz || memchr(buf, 0, sz)) {
        free(buf);
        snprintf(err, errlen, "invalid gateway version state file");
        return NULL;
    }
    buf[sz] = '\0';
    cJSON *root = cJSON_ParseWithLengthOpts(buf, sz + 1, NULL, 1);
    free(buf);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        snprintf(err, errlen, "corrupt gateway version state");
        return NULL;
    }
    return root;
}

static int save_version_state(const struct gateway *gw, const cJSON *state, char *err, size_t errlen) {
    char path[704];
    if (gateway_versions_path(gw, path, sizeof(path)) != 0) {
        snprintf(err, errlen, "gateway version state path too long");
        return -1;
    }
    char *json = cJSON_PrintUnformatted(state);
    if (!json) {
        snprintf(err, errlen, "out of memory");
        return -1;
    }
    size_t len = strlen(json);
    int rc = len > GW_STATE_MAX_BYTES ? -1 : write_file_atomic(path, json, len);
    cJSON_free(json);
    if (rc != 0) {
        snprintf(err, errlen, "failed to persist gateway version state");
        return -1;
    }
    return 0;
}

/* The durable pending entry is a version floor. After a crash only the same
 * authenticated request can finish that version. Never store a usable signature. */
static int apply_update(struct gateway *gw, struct mg_connection *c, const char *path,
                        const char *skill_id, const char *version, const char *signature,
                        const char *content, size_t len, const char **body_status) {
    cJSON *state = NULL, *previous = NULL, *map = NULL;
    const char *key = skill_id ? skill_id : "prompt";
    char err[256] = "failed to prepare gateway version state";
    int status = 500, ok = 0;
    if (signature) {
        state = load_version_state(gw, err, sizeof(err));
        if (!state) goto done;
        previous = cJSON_Duplicate(state, 1);
        if (!previous) goto done;
        map = state;
        if (skill_id) {
            map = cJSON_GetObjectItemCaseSensitive(state, "skills");
            if (!map) map = cJSON_AddObjectToObject(state, "skills");
            if (!cJSON_IsObject(map)) goto done;
        }
        /* Canonicalize verified hex so mixed-case requests can recover too. */
        char fingerprint[65], legacy[65];
        unsigned char normalized[64];
        if (strlen(signature) != sizeof(normalized)) goto done;
        for (size_t i = 0; i < sizeof(normalized); i++)
            normalized[i] = (unsigned char)tolower((unsigned char)signature[i]);
        sha256_hex(normalized, sizeof(normalized), fingerprint);
        sha256_hex((const unsigned char *)signature, sizeof(normalized), legacy);
        const cJSON *cur = cJSON_GetObjectItemCaseSensitive(map, key);
        if (cur) {
            const cJSON *last = cJSON_IsObject(cur) ? cJSON_GetObjectItemCaseSensitive(cur, "version") : cur;
            const cJSON *pending = cJSON_GetObjectItemCaseSensitive(cur, "pending");
            if (!cJSON_IsString(last) || (cJSON_IsObject(cur) && !cJSON_IsString(pending))) goto done;
            int cmp = version_cmp(version, last->valuestring);
            if (cmp < 0 || (cmp == 0 && (!cJSON_IsString(pending) ||
                                         (strcmp(pending->valuestring, fingerprint) != 0 &&
                                          strcmp(pending->valuestring, legacy) != 0)))) {
                status = 409;
                snprintf(err, sizeof(err), "version must be greater than previously applied version");
                goto done;
            }
            cJSON_DeleteItemFromObjectCaseSensitive(map, key);
        }
        cJSON *intent = cJSON_AddObjectToObject(map, key);
        if (!intent || !cJSON_AddStringToObject(intent, "version", version) ||
            !cJSON_AddStringToObject(intent, "pending", fingerprint) ||
            save_version_state(gw, state, err, sizeof(err)) != 0) goto done;
    }
    int rc = 0;
    if (path && content) rc = write_file_atomic(path, content, len);
    else if (path) {
        if (unlink(path) == 0) rc = fs_sync_parent(path) == 0 ? 0 : -2;
        else if (errno != ENOENT) rc = -1;
    }
    if (rc != 0) {
        snprintf(err, sizeof(err), "failed to %s %s", content ? "write" : "delete",
                 skill_id ? "skill file" : "custom system prompt");
        /* Keep the intent on uncertain durability. The new file may already be visible. */
        if (previous && rc == -1) (void)save_version_state(gw, previous, err, sizeof(err));
        goto done;
    }
    /* Keep the signed intent retryable until the live agent accepts the update. */
    if (skill_id) {
        if (gw->hooks.on_skills_changed &&
            gw->hooks.on_skills_changed(gw->hooks.ud, skill_id, body_status, err, sizeof(err)) != 0)
            goto done;
    } else if (gw->hooks.on_prompt_changed && gw->hooks.on_prompt_changed(gw->hooks.ud) != 0) {
        snprintf(err, sizeof(err), "failed to rebuild system prompt");
        goto done;
    }
    if (state) {
        cJSON_DeleteItemFromObjectCaseSensitive(map, key);
        if (!cJSON_AddStringToObject(map, key, version) ||
            save_version_state(gw, state, err, sizeof(err)) != 0) goto done;
    }
    ok = 1;
done:
    cJSON_Delete(previous);
    cJSON_Delete(state);
    if (!ok) reply_error(c, status, err);
    return ok;
}

static int check_update_signature(const char *key, const char *kind, const char *operation,
                                  const char *target, const char *version,
                                  const unsigned char *content, size_t content_len,
                                  const char *signature) {
    char payload[512];
    if (build_update_signature_payload(payload, sizeof(payload), kind, operation, target,
                                       version ? version : "", content, content_len) != 0) {
        return 0;
    }
    return verify_hmac_hex(key, payload, strlen(payload), signature);
}

/* Returns 0 for existing safe path, 0 with *exists=0 for missing non-write target, -1 unsafe/error. */
static int valid_skill_id(const char *id);

static int prepare_skill_paths(const struct claw_config *cfg, const char *skill_id, int for_write,
                               char *dir_out, size_t dir_cap, char *file_out, size_t file_cap,
                               int *exists) {
    if (exists) *exists = 0;
    if (!cfg || !skill_id || !valid_skill_id(skill_id)) return -1;
    char ws_real[PATH_MAX];
    if (!realpath(cfg->workspace, ws_real)) return -1;
    char skills_path[PATH_MAX];
    int n = snprintf(skills_path, sizeof(skills_path), "%s/skills", ws_real);
    if (n < 0 || (size_t)n >= sizeof(skills_path)) return -1;
    struct stat st;
    if (lstat(skills_path, &st) == 0) {
        if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return -1;
    } else if (errno == ENOENT) {
        if (!for_write) return 0;
        if (mkdir(skills_path, 0755) != 0 || fs_sync_parent(skills_path) != 0) return -1;
    } else {
        return -1;
    }
    char skills_real[PATH_MAX];
    if (!realpath(skills_path, skills_real) || !path_within_root_gw(ws_real, skills_real)) return -1;

    char dir_path[PATH_MAX];
    n = snprintf(dir_path, sizeof(dir_path), "%s/%s", skills_real, skill_id);
    if (n < 0 || (size_t)n >= sizeof(dir_path)) return -1;
    if (lstat(dir_path, &st) == 0) {
        if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return -1;
    } else if (errno == ENOENT) {
        if (!for_write) return 0;
        if (mkdir(dir_path, 0755) != 0 || fs_sync_parent(dir_path) != 0) return -1;
    } else {
        return -1;
    }
    char dir_real[PATH_MAX];
    if (!realpath(dir_path, dir_real) || !path_within_root_gw(ws_real, dir_real)) return -1;

    char file_path[PATH_MAX];
    n = snprintf(file_path, sizeof(file_path), "%s/SKILL.md", dir_real);
    if (n < 0 || (size_t)n >= sizeof(file_path)) return -1;
    if (lstat(file_path, &st) == 0 && (S_ISLNK(st.st_mode) || S_ISDIR(st.st_mode))) return -1;
    if (strlen(dir_real) >= dir_cap || strlen(file_path) >= file_cap) return -1;
    snprintf(dir_out, dir_cap, "%s", dir_real);
    snprintf(file_out, file_cap, "%s", file_path);
    if (exists) *exists = 1;
    return 0;
}

static int prepare_prompt_path(const char *path, int for_write) {
    if (!path || !path[0]) return -1;
    struct stat st;
    if (lstat(path, &st) == 0 && (S_ISLNK(st.st_mode) || S_ISDIR(st.st_mode))) return -1;
    if (!for_write) return 0;
    char parent[640];
    const char *slash = strrchr(path, '/');
    if (slash && slash != path) {
        size_t plen = (size_t)(slash - path);
        if (plen >= sizeof(parent)) return -1;
        memcpy(parent, path, plen);
        parent[plen] = '\0';
        if (fs_mkdir_p(parent) != 0) return -1;
    }
    return 0;
}

static int valid_skill_id(const char *id) {
    if (!id || !id[0] || strlen(id) > 64) return 0;
    for (const unsigned char *p = (const unsigned char *)id; *p; p++) {
        if (!(isalnum(*p) || *p == '_' || *p == '-')) return 0;
    }
    return 1;
}

static int prompt_file_path(const struct claw_config *cfg, char *path, size_t cap) {
    int n = cfg->system_prompt_path[0]
                ? snprintf(path, cap, "%s", cfg->system_prompt_path)
                : snprintf(path, cap, "%s/system_prompt.txt", cfg->workspace);
    return n < 0 || (size_t)n >= cap ? -1 : 0;
}

/* A pending entry stores only a fingerprint. Recreate the authenticated request
 * from the bounded local file, never replay a write or guess at missing data. */
static int matches_pending(const char *key, const char *id, const char *op,
                           const char *version, const unsigned char *data, size_t len,
                           const char *fingerprint) {
    char payload[512], mac[65], digest[65];
    if (build_update_signature_payload(payload, sizeof(payload), id ? "skill" : "prompt",
                                       op, id ? id : "", version, data, len) != 0) return 0;
    update_mac_hex(key, payload, strlen(payload), mac);
    sha256_hex((unsigned char *)mac, 64, digest);
    if (const_time_eq(digest, 64, fingerprint, 64)) return 1;
    /* Older senders also used uppercase hexadecimal. */
    for (size_t i = 0; i < 64; i++) mac[i] = (char)toupper((unsigned char)mac[i]);
    sha256_hex((unsigned char *)mac, 64, digest);
    return const_time_eq(digest, 64, fingerprint, 64);
}

static int recover_entry(struct gateway *gw, cJSON *map, cJSON *item, const char *id) {
    const struct claw_config *cfg = gw->hooks.cfg;
    const cJSON *version = cJSON_GetObjectItemCaseSensitive(item, "version");
    const cJSON *pending = cJSON_GetObjectItemCaseSensitive(item, "pending");
    if (!cJSON_IsString(version) || !cJSON_IsString(pending) ||
        strlen(pending->valuestring) != 64 || (id && !valid_skill_id(id))) return 0;
    const char *key = !id && cfg->gateway.prompt_signing_key[0]
                          ? cfg->gateway.prompt_signing_key : cfg->gateway.skill_signing_key;
    if (!key[0]) return 0;
    char path[PATH_MAX], dir[PATH_MAX];
    int exists = 1;
    if (id) {
        if (prepare_skill_paths(cfg, id, 0, dir, sizeof(dir), path, sizeof(path), &exists)) return 0;
    } else if (prompt_file_path(cfg, path, sizeof(path)) || prepare_prompt_path(path, 0)) return 0;

    int fd = exists ? open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC) : -1;
    int match = 0;
    if (fd < 0) {
        if (exists && errno != ENOENT) return 0;
        match = matches_pending(key, id, "delete", version->valuestring, NULL, 0, pending->valuestring);
    } else {
        struct stat st;
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
            st.st_size <= (id ? GW_SKILL_MAX_BYTES : GW_PROMPT_MAX_BYTES)) {
            size_t len = (size_t)st.st_size, off = 0;
            unsigned char *buf = malloc(len);
            while (buf && off < len) {
                ssize_t n = read(fd, buf + off, len - off);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
                off += (size_t)n;
            }
            if (off == len) {
                match = matches_pending(key, id, "update", version->valuestring, buf, len, pending->valuestring) ||
                        (id && matches_pending(key, id, "add", version->valuestring, buf, len, pending->valuestring));
            }
            free(buf);
        }
        close(fd);
    }
    if (!match || (exists && fs_sync_parent(path) != 0)) return 0;
    /* Agent startup precedes recovery. Capacity limits can exclude a disk skill. */
    if (id && gw->hooks.skill_loaded && gw->hooks.skill_loaded(gw->hooks.ud, id) != (fd >= 0))
        return 0;
    cJSON *confirmed = cJSON_CreateString(version->valuestring);
    if (!confirmed || !cJSON_ReplaceItemInObjectCaseSensitive(map, id ? id : "prompt", confirmed)) {
        cJSON_Delete(confirmed);
        return 0;
    }
    return 1;
}

static void recover_updates(struct gateway *gw) {
    char err[256];
    cJSON *state = load_version_state(gw, err, sizeof(err));
    if (!state) {
        MG_ERROR(("gateway: %s", err));
        return;
    }
    int changed = 0;
    cJSON *prompt = cJSON_GetObjectItemCaseSensitive(state, "prompt");
    if (cJSON_IsObject(prompt)) changed = recover_entry(gw, state, prompt, NULL);
    cJSON *skills = cJSON_GetObjectItemCaseSensitive(state, "skills");
    for (cJSON *it = cJSON_IsObject(skills) ? skills->child : NULL, *next; it; it = next) {
        next = it->next;
        if (cJSON_IsObject(it)) changed |= recover_entry(gw, skills, it, it->string);
    }
    if (changed && save_version_state(gw, state, err, sizeof(err)) != 0)
        MG_ERROR(("gateway: cannot confirm pending updates: %s", err));
    cJSON_Delete(state);
}

static void handle_update_status(struct gateway *gw, struct mg_connection *c, const cJSON *payload) {
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(payload, "skill_id");
    if ((payload && !cJSON_IsObject(payload)) || (id && (!cJSON_IsString(id) || !valid_skill_id(id->valuestring)))) {
        reply_error(c, 400, "invalid status payload");
        return;
    }
    char err[256];
    cJSON *state = load_version_state(gw, err, sizeof(err));
    if (!state) { reply_error(c, 500, err); return; }
    const cJSON *map = id ? cJSON_GetObjectItemCaseSensitive(state, "skills") : state;
    const cJSON *entry = cJSON_GetObjectItemCaseSensitive(map, id ? id->valuestring : "prompt");
    const cJSON *version = cJSON_IsObject(entry) ? cJSON_GetObjectItemCaseSensitive(entry, "version") : entry;
    cJSON *res = cJSON_CreateObject();
    if ((map && !cJSON_IsObject(map)) || (entry && !cJSON_IsString(version)) ||
        (cJSON_IsObject(entry) && !cJSON_IsString(cJSON_GetObjectItemCaseSensitive(entry, "pending")))) {
        reply_error(c, 500, "invalid version state");
    } else if (!res || !cJSON_AddStringToObject(res, "status", !entry ? "unknown" :
                   cJSON_IsObject(entry) ? "pending" : "confirmed") ||
               !cJSON_AddStringToObject(res, "version", version ? version->valuestring : "")) {
        reply_error(c, 500, "out of memory");
    } else reply_json(c, 200, res);
    cJSON_Delete(res);
    cJSON_Delete(state);
}

static void handle_skill_update(struct gateway *gw, struct mg_connection *c, const cJSON *payload) {
    struct claw_config *cfg = gw->hooks.cfg;
    if (!cfg || !cJSON_IsObject(payload)) {
        reply_error(c, 400, "missing payload");
        return;
    }
    const char *skill_id = NULL;
    const char *version = NULL;
    const char *operation = NULL;
    const char *signature = NULL;
    char err[256];
    if (valid_opt_string(payload, "skill_id", 65, &skill_id, err, sizeof(err)) != 0 ||
        valid_opt_string(payload, "version", 64, &version, err, sizeof(err)) != 0 ||
        valid_opt_string(payload, "operation", 32, &operation, err, sizeof(err)) != 0 ||
        valid_opt_string(payload, "signature", 128, &signature, err, sizeof(err)) != 0) {
        reply_error(c, 400, err);
        return;
    }
    if (!valid_skill_id(skill_id)) {
        reply_error(c, 400, "invalid payload.skill_id (expected [A-Za-z0-9_-]{1,64})");
        return;
    }
    if (!operation) operation = "update";
    int is_delete = (strcmp(operation, "delete") == 0);
    int is_add = (strcmp(operation, "add") == 0);
    int is_update = (strcmp(operation, "update") == 0);
    if (!is_delete && !is_add && !is_update) {
        reply_error(c, 400, "invalid payload.operation (expected add, update, delete)");
        return;
    }
    const char *sign_key = cfg->gateway.skill_signing_key;
    int signing = sign_key[0] != '\0';
    if (signing && (!version || !version[0])) {
        reply_error(c, 400, "payload.version is required when signing is enabled");
        return;
    }

    const char *body_status = "not_loaded";
    char dir_path[PATH_MAX];
    char file_path[PATH_MAX];
    char *decoded = NULL;
    size_t decoded_len = 0;
    if (is_delete) {
        if (signing &&
            !check_update_signature(sign_key, "skill", operation, skill_id, version, NULL, 0,
                                    signature)) {
            reply_error(c, 401, "invalid signature");
            return;
        }
        int exists = 0;
        if (prepare_skill_paths(cfg, skill_id, 0, dir_path, sizeof(dir_path), file_path,
                                sizeof(file_path), &exists) != 0) {
            reply_error(c, 400, "unsafe or invalid skill path");
            return;
        }
        if (!apply_update(gw, c, exists ? file_path : NULL, skill_id, version,
                          signing ? signature : NULL, NULL, 0, NULL)) return;
        if (exists) (void)rmdir(dir_path);
    } else {
        const cJSON *content_j = cJSON_GetObjectItemCaseSensitive(payload, "content");
        if (!cJSON_IsString(content_j) || !content_j->valuestring) {
            reply_error(c, 400, "payload.content must be a base64 string");
            return;
        }
        if (decode_base64_alloc(content_j->valuestring, GW_SKILL_MAX_BYTES, &decoded, &decoded_len) != 0) {
            reply_error(c, 400, "invalid or oversized base64 payload.content");
            return;
        }
        if (signing &&
            !check_update_signature(sign_key, "skill", operation, skill_id, version,
                                    (const unsigned char *)decoded, decoded_len, signature)) {
            free(decoded);
            reply_error(c, 401, "invalid signature");
            return;
        }
        int exists = 0;
        if (prepare_skill_paths(cfg, skill_id, 1, dir_path, sizeof(dir_path), file_path,
                                sizeof(file_path), &exists) != 0) {
            free(decoded);
            reply_error(c, 400, "unsafe or invalid skill path");
            return;
        }
        if (strlen(decoded) != decoded_len || !skills_can_update(cfg->workspace, skill_id, decoded)) {
            free(decoded);
            reply_error(c, 422, "invalid skill or skill capacity exceeded");
            return;
        }
        int applied = apply_update(gw, c, file_path, skill_id, version,
                                   signing ? signature : NULL, decoded, decoded_len, &body_status);
        free(decoded);
        if (!applied) return;
    }

    cJSON *res = cJSON_CreateObject();
    if (!res) {
        reply_error(c, 500, "out of memory");
        return;
    }
    cJSON_AddStringToObject(res, "status", is_delete ? "deleted" : (is_add ? "added" : "updated"));
    cJSON_AddStringToObject(res, "skill_id", skill_id);
    if (!is_delete) cJSON_AddStringToObject(res, "prompt_body", body_status);
    cJSON_AddStringToObject(res, "version", version ? version : "");
    reply_json(c, 200, res);
    cJSON_Delete(res);
}

static void handle_prompt_update(struct gateway *gw, struct mg_connection *c, const cJSON *payload) {
    struct claw_config *cfg = gw->hooks.cfg;
    if (!cfg || !cJSON_IsObject(payload)) {
        reply_error(c, 400, "missing payload");
        return;
    }
    const char *version = NULL;
    const char *operation = NULL;
    const char *signature = NULL;
    char err[256];
    if (valid_opt_string(payload, "version", 64, &version, err, sizeof(err)) != 0 ||
        valid_opt_string(payload, "operation", 32, &operation, err, sizeof(err)) != 0 ||
        valid_opt_string(payload, "signature", 128, &signature, err, sizeof(err)) != 0) {
        reply_error(c, 400, err);
        return;
    }
    if (!operation) operation = "update";
    int is_delete = (strcmp(operation, "delete") == 0);
    int is_update = (strcmp(operation, "update") == 0);
    if (!is_delete && !is_update) {
        reply_error(c, 400, "invalid payload.operation (expected update or delete)");
        return;
    }

    char prompt_path[640];
    if (prompt_file_path(cfg, prompt_path, sizeof(prompt_path)) != 0) {
        reply_error(c, 500, "system prompt path too long");
        return;
    }

    const char *sign_key = cfg->gateway.prompt_signing_key[0]
                               ? cfg->gateway.prompt_signing_key
                               : cfg->gateway.skill_signing_key;
    int signing = sign_key[0] != '\0';
    if (signing && (!version || !version[0])) {
        reply_error(c, 400, "payload.version is required when signing is enabled");
        return;
    }
    char *decoded = NULL;
    size_t decoded_len = 0;
    if (is_delete) {
        if (signing &&
            !check_update_signature(sign_key, "prompt", operation, "", version, NULL, 0,
                                    signature)) {
            reply_error(c, 401, "invalid signature");
            return;
        }
        if (prepare_prompt_path(prompt_path, 0) != 0) {
            reply_error(c, 400, "unsafe or invalid system prompt path");
            return;
        }
        if (!apply_update(gw, c, prompt_path, NULL, version,
                          signing ? signature : NULL, NULL, 0, NULL)) return;
    } else {
        const cJSON *content_j = cJSON_GetObjectItemCaseSensitive(payload, "content");
        if (!cJSON_IsString(content_j) || !content_j->valuestring) {
            reply_error(c, 400, "payload.content must be a base64 string");
            return;
        }
        if (decode_base64_alloc(content_j->valuestring, GW_PROMPT_MAX_BYTES, &decoded, &decoded_len) != 0) {
            reply_error(c, 400, "invalid or oversized base64 payload.content");
            return;
        }
        if (decoded_len < GW_PROMPT_MIN_BYTES || decoded_len > GW_PROMPT_MAX_BYTES) {
            free(decoded);
            reply_error(c, 400, "prompt content length must be between 100 and 8192 bytes");
            return;
        }
        int has_non_ws = 0;
        for (size_t i = 0; i < decoded_len; i++) {
            if (!isspace((unsigned char)decoded[i])) {
                has_non_ws = 1;
                break;
            }
        }
        if (!has_non_ws) {
            free(decoded);
            reply_error(c, 400, "prompt content must not be whitespace-only");
            return;
        }
        if (signing &&
            !check_update_signature(sign_key, "prompt", operation, "", version,
                                    (const unsigned char *)decoded, decoded_len, signature)) {
            free(decoded);
            reply_error(c, 401, "invalid signature");
            return;
        }
        if (prepare_prompt_path(prompt_path, 1) != 0) {
            free(decoded);
            reply_error(c, 400, "unsafe or invalid system prompt path");
            return;
        }
        int applied = apply_update(gw, c, prompt_path, NULL, version,
                                   signing ? signature : NULL, decoded, decoded_len, NULL);
        free(decoded);
        if (!applied) return;
    }

    cJSON *res = cJSON_CreateObject();
    if (!res) {
        reply_error(c, 500, "out of memory");
        return;
    }
    cJSON_AddStringToObject(res, "status", is_delete ? "reset" : "updated");
    cJSON_AddStringToObject(res, "version", version ? version : "");
    if (!is_delete) {
        cJSON_AddNumberToObject(res, "size", (double)decoded_len);
    }
    reply_json(c, 200, res);
    cJSON_Delete(res);
}

static int parse_policy_lines(const char *content, char *dst, size_t stride,
                              size_t max_items, size_t *out_count) {
    *out_count = 0;
    if (!content) return 0;
    const char *p = content;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        while (len > 0 && isspace((unsigned char)*p)) {
            p++;
            len--;
        }
        while (len > 0 && isspace((unsigned char)p[len - 1])) {
            len--;
        }
        if (len > 0 && p[0] != '#') {
            if (*out_count >= max_items || len >= stride) return -1;
            for (size_t i = 0; i < len; i++) {
                unsigned char ch = (unsigned char)p[i];
                if (ch < 0x20 || ch == 0x7F) return -1;
            }
            char *slot = dst + (*out_count) * stride;
            memcpy(slot, p, len);
            slot[len] = '\0';
            (*out_count)++;
        }
        if (!eol) break;
        p = eol + 1;
    }
    return 0;
}

static void handle_security_policy_update(struct gateway *gw, struct mg_connection *c,
                                          const cJSON *payload) {
    struct claw_config *cfg = gw->hooks.cfg;
    if (!cfg || !cJSON_IsObject(payload)) {
        reply_error(c, 400, "missing payload");
        return;
    }
    const char *file = NULL;
    char err[256];
    if (valid_opt_string(payload, "file", 64, &file, err, sizeof(err)) != 0 || !file || !file[0]) {
        reply_error(c, 400, "payload.file must be a valid policy filename");
        return;
    }
    const cJSON *content_j = cJSON_GetObjectItemCaseSensitive(payload, "content");
    if (!cJSON_IsString(content_j) || !content_j->valuestring) {
        reply_error(c, 400, "payload.content must be a string");
        return;
    }

    struct security_config *next = (struct security_config *)malloc(sizeof(*next));
    if (!next) {
        reply_error(c, 500, "out of memory");
        return;
    }
    *next = cfg->security;
    int prc = 0;
    if (strcmp(file, "commands.allow") == 0) {
        prc = parse_policy_lines(content_j->valuestring, &next->commands_allow[0][0],
                                 SHELL_DENY_PATTERN_MAX, SECURITY_MAX_RULES,
                                 &next->commands_allow_count);
    } else if (strcmp(file, "commands.user.allow") == 0) {
        prc = parse_policy_lines(content_j->valuestring, &next->commands_user_allow[0][0],
                                 SHELL_DENY_PATTERN_MAX, SECURITY_MAX_RULES,
                                 &next->commands_user_allow_count);
        if (!next->commands_user_allow_count && !next->channels_role_count) prc = -1;
    } else if (strcmp(file, "channels.role") == 0) {
        prc = parse_policy_lines(content_j->valuestring, &next->channels_role[0][0],
                                 SHELL_DENY_PATTERN_MAX, SECURITY_MAX_ROLES,
                                 &next->channels_role_count);
        /* Clearing all mappings could silently restore legacy shell permissions. */
        if (!next->channels_role_count) prc = -1;
    } else if (strcmp(file, "commands.deny") == 0) {
        prc = parse_policy_lines(content_j->valuestring, &next->commands_deny[0][0],
                                 SHELL_DENY_PATTERN_MAX, SECURITY_MAX_RULES,
                                 &next->commands_deny_count);
    } else if (strcmp(file, "prompt_guard.txt") == 0) {
        prc = parse_policy_lines(content_j->valuestring, &next->prompt_guard[0][0],
                                 SECURITY_RULE_MAX, SECURITY_MAX_RULES,
                                 &next->prompt_guard_count);
    } else {
        free(next);
        reply_error(c, 400, "unsupported security policy file");
        return;
    }
    next->roles_enabled = config_roles_enabled(next);
    if (prc != 0 || config_validate_roles(next, err, sizeof(err)) != 0) {
        free(next);
        reply_error(c, 400, "invalid security policy content or channel mapping");
        return;
    }

    if (gw->hooks.config_path && gw->hooks.config_path[0]) {
        int rc = config_save_security(gw->hooks.config_path, next, err, sizeof(err));
        if (!config_save_committed(rc, gw->hooks.config_sync_pending)) {
            free(next);
            reply_error(c, 500, err);
            return;
        }
    }
    cfg->security = *next;
    free(next);
    if (gw->hooks.on_security_changed) {
        gw->hooks.on_security_changed(gw->hooks.ud);
    }

    cJSON *res = cJSON_CreateObject();
    if (!res) {
        reply_error(c, 500, "out of memory");
        return;
    }
    cJSON_AddStringToObject(res, "status", "updated");
    cJSON_AddStringToObject(res, "file", file);
    reply_json(c, 200, res);
    cJSON_Delete(res);
}

static int valid_agent_id(const char *id) {
    if (!id || !id[0] || strlen(id) > 120) return 0;
    for (const unsigned char *p = (const unsigned char *)id; *p; p++) {
        if (!(isalnum(*p) || *p == '_' || *p == '-' || *p == '.')) return 0;
    }
    return 1;
}

static int valid_topic_prefix(const char *pfx) {
    if (!pfx || !pfx[0] || strlen(pfx) >= 128) return 0;
    for (const unsigned char *p = (const unsigned char *)pfx; *p; p++) {
        if (*p < 0x20 || *p == 0x7F || *p == '+' || *p == '#') return 0;
    }
    return 1;
}

static int normalize_mqtt_broker(const char *broker, char *out_url, size_t out_len) {
    if (!broker || !broker[0] || !out_url || out_len == 0) return -1;
    const char *scheme = NULL;
    const char *rest = NULL;
    if (strncmp(broker, "tls://", 6) == 0) {
        scheme = "mqtts://";
        rest = broker + 6;
    } else if (strncmp(broker, "tcp://", 6) == 0) {
        scheme = "mqtt://";
        rest = broker + 6;
    } else if (strncmp(broker, "mqtts://", 8) == 0) {
        scheme = "mqtts://";
        rest = broker + 8;
    } else if (strncmp(broker, "mqtt://", 7) == 0) {
        scheme = "mqtt://";
        rest = broker + 7;
    } else {
        return -1;
    }
    if (!rest[0]) return -1;
    for (const unsigned char *p = (const unsigned char *)rest; *p; p++) {
        if (*p <= 0x20 || *p == 0x7F) return -1;
    }
    int n = snprintf(out_url, out_len, "%s%s", scheme, rest);
    if (n < 0 || (size_t)n >= out_len) return -1;
    return 0;
}

static int load_pem_or_file(const char *val, char **out_buf, size_t *out_len,
                            char *err, size_t errlen) {
    *out_buf = NULL;
    *out_len = 0;
    if (!val || !val[0]) return 0;
    if (strstr(val, "-----BEGIN ") != NULL) {
        size_t len = strlen(val);
        if (len > GW_PEM_MAX_BYTES) {
            snprintf(err, errlen, "inline PEM exceeds %d bytes", GW_PEM_MAX_BYTES);
            return -1;
        }
        char *buf = (char *)malloc(len + 1);
        if (!buf) {
            snprintf(err, errlen, "out of memory");
            return -1;
        }
        memcpy(buf, val, len + 1);
        *out_buf = buf;
        *out_len = len;
        return 0;
    }
    int fd = open(val, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        snprintf(err, errlen, "cannot open TLS PEM file: %s", val);
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        snprintf(err, errlen, "TLS PEM path is not a regular file");
        return -1;
    }
    if (st.st_size <= 0 || st.st_size > GW_PEM_MAX_BYTES) {
        close(fd);
        snprintf(err, errlen, "TLS PEM file empty or exceeds %d bytes", GW_PEM_MAX_BYTES);
        return -1;
    }
    char *buf = (char *)malloc((size_t)st.st_size + 1);
    if (!buf) {
        close(fd);
        snprintf(err, errlen, "out of memory");
        return -1;
    }
    size_t want = (size_t)st.st_size;
    size_t off = 0;
    while (off < want) {
        ssize_t r = read(fd, buf + off, want - off);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r == 0) break;
        off += (size_t)r;
    }
    close(fd);
    if (off != want || memchr(buf, '\0', off) != NULL) {
        free(buf);
        snprintf(err, errlen, "invalid TLS PEM file content");
        return -1;
    }
    buf[off] = '\0';
    if (strstr(buf, "-----BEGIN ") == NULL) {
        free(buf);
        snprintf(err, errlen, "TLS PEM file missing PEM header");
        return -1;
    }
    *out_buf = buf;
    *out_len = off;
    return 0;
}

static void on_mqtt_connect_done(void *ud, int ok, const char *err) {
    struct gw_mqtt_req *req = (struct gw_mqtt_req *)ud;
    if (!req) return;
    struct gateway *gw = req->gw;
    if (gw) {
        struct gw_mqtt_req **pp = &gw->mqtt_reqs;
        while (*pp) {
            if (*pp == req) {
                *pp = req->next;
                break;
            }
            pp = &(*pp)->next;
        }
        req->gw = NULL;
    }
    struct mg_connection *c = req->client_conn;
    int close_after = req->close_after;
    req->client_conn = NULL;
    free(req);

    if (!c || c->is_closing || c->is_draining) return;
    if (ok) {
        cJSON *res = cJSON_CreateObject();
        if (!res) {
            reply_error(c, 500, "out of memory");
        } else {
            cJSON_AddStringToObject(res, "status", "connected");
            reply_json(c, 200, res);
            cJSON_Delete(res);
        }
    } else {
        reply_error(c, 502, (err && err[0]) ? err : "mqtt connect failed");
    }
    if (close_after) c->is_draining = 1;
}

static void handle_mqtt_connect(struct gateway *gw, struct mg_connection *c,
                                const struct mg_http_message *hm, const cJSON *payload) {
    if (!gw->hooks.on_mqtt_connect) {
        reply_error(c, 501, "mqtt_connect not supported");
        return;
    }
    if (!cJSON_IsObject(payload)) {
        reply_error(c, 400, "missing payload");
        return;
    }
    const char *broker = NULL;
    const char *agent_id = NULL;
    const char *username = NULL;
    const char *password = NULL;
    const char *token = NULL;
    const char *topic_prefix = NULL;
    char err[256];
    if (valid_opt_string(payload, "broker", 256, &broker, err, sizeof(err)) != 0 ||
        valid_opt_string(payload, "agent_id", 128, &agent_id, err, sizeof(err)) != 0 ||
        valid_opt_string(payload, "username", 128, &username, err, sizeof(err)) != 0 ||
        valid_opt_string(payload, "password", 256, &password, err, sizeof(err)) != 0 ||
        valid_opt_string(payload, "token", 256, &token, err, sizeof(err)) != 0 ||
        valid_opt_string(payload, "topic_prefix", 128, &topic_prefix, err, sizeof(err)) != 0) {
        reply_error(c, 400, err);
        return;
    }
    if (!broker || !broker[0]) {
        reply_error(c, 400, "missing payload.broker");
        return;
    }
    if (!valid_agent_id(agent_id)) {
        reply_error(c, 400, "invalid payload.agent_id");
        return;
    }

    struct mqtt_hermit_opts opts;
    memset(&opts, 0, sizeof(opts));
    snprintf(opts.broker, sizeof(opts.broker), "%s", broker);
    if (normalize_mqtt_broker(broker, opts.url, sizeof(opts.url)) != 0) {
        reply_error(c, 400, "payload.broker must start with tls://, tcp://, mqtts://, or mqtt://");
        return;
    }
    snprintf(opts.agent_id, sizeof(opts.agent_id), "%s", agent_id);

    if (password && password[0]) {
        snprintf(opts.password, sizeof(opts.password), "%s", password);
        if (username && username[0]) {
            snprintf(opts.username, sizeof(opts.username), "%s", username);
        }
    } else if (token && token[0]) {
        snprintf(opts.password, sizeof(opts.password), "%s", token);
        snprintf(opts.username, sizeof(opts.username), "%s",
                 (username && username[0]) ? username : agent_id);
    } else if (username && username[0]) {
        snprintf(opts.username, sizeof(opts.username), "%s", username);
    }

    const char *pfx = (topic_prefix && topic_prefix[0]) ? topic_prefix : "/hermit/diag";
    if (!valid_topic_prefix(pfx)) {
        reply_error(c, 400, "invalid payload.topic_prefix");
        return;
    }
    size_t plen = strlen(pfx);
    while (plen > 0 && pfx[plen - 1] == '/') plen--;
    if (plen == 0) {
        reply_error(c, 400, "invalid payload.topic_prefix");
        return;
    }
    memcpy(opts.topic_prefix, pfx, plen);
    opts.topic_prefix[plen] = '\0';

    opts.qos = 1;
    const cJSON *qos_j = cJSON_GetObjectItemCaseSensitive(payload, "qos");
    if (qos_j) {
        if (!cJSON_IsNumber(qos_j) ||
            (qos_j->valuedouble != 0.0 && qos_j->valuedouble != 1.0)) {
            reply_error(c, 400, "payload.qos must be 0 or 1");
            return;
        }
        opts.qos = (int)qos_j->valuedouble;
    }

    opts.timeout_seconds = 0;
    const cJSON *to_j = cJSON_GetObjectItemCaseSensitive(payload, "timeout_seconds");
    if (to_j) {
        if (!cJSON_IsNumber(to_j) || to_j->valuedouble < 0.0 || to_j->valuedouble > 86400.0 ||
            (double)(int)to_j->valuedouble != to_j->valuedouble) {
            reply_error(c, 400, "payload.timeout_seconds must be an integer between 0 and 86400");
            return;
        }
        opts.timeout_seconds = (int)to_j->valuedouble;
    }

    const cJSON *ca_j = cJSON_GetObjectItemCaseSensitive(payload, "tls_ca");
    const cJSON *cert_j = cJSON_GetObjectItemCaseSensitive(payload, "tls_cert");
    const cJSON *key_j = cJSON_GetObjectItemCaseSensitive(payload, "tls_key");
    if ((ca_j && !cJSON_IsString(ca_j)) ||
        (cert_j && !cJSON_IsString(cert_j)) ||
        (key_j && !cJSON_IsString(key_j))) {
        reply_error(c, 400, "tls_ca, tls_cert, and tls_key must be strings");
        return;
    }
    const char *ca_str = (ca_j && ca_j->valuestring) ? ca_j->valuestring : NULL;
    const char *cert_str = (cert_j && cert_j->valuestring) ? cert_j->valuestring : NULL;
    const char *key_str = (key_j && key_j->valuestring) ? key_j->valuestring : NULL;
    if ((cert_str && cert_str[0]) != (key_str && key_str[0])) {
        reply_error(c, 400, "tls_cert and tls_key must both be provided for mTLS");
        return;
    }

    char *ca_buf = NULL, *cert_buf = NULL, *key_buf = NULL;
    size_t ca_len = 0, cert_len = 0, key_len = 0;
    if (load_pem_or_file(ca_str, &ca_buf, &ca_len, err, sizeof(err)) != 0 ||
        load_pem_or_file(cert_str, &cert_buf, &cert_len, err, sizeof(err)) != 0 ||
        load_pem_or_file(key_str, &key_buf, &key_len, err, sizeof(err)) != 0) {
        free(ca_buf);
        free(cert_buf);
        free(key_buf);
        reply_error(c, 400, err);
        return;
    }
    opts.tls_ca = ca_buf;
    opts.tls_ca_len = ca_len;
    opts.tls_cert = cert_buf;
    opts.tls_cert_len = cert_len;
    opts.tls_key = key_buf;
    opts.tls_key_len = key_len;

    struct gw_mqtt_req *req = (struct gw_mqtt_req *)calloc(1, sizeof(*req));
    if (!req) {
        free(ca_buf);
        free(cert_buf);
        free(key_buf);
        reply_error(c, 500, "out of memory");
        return;
    }
    struct mg_str *cc = mg_http_get_header((struct mg_http_message *)hm, "Connection");
    req->gw = gw;
    req->client_conn = c;
    req->close_after = (cc != NULL && mg_strcasecmp(*cc, mg_str("close")) == 0);
    req->next = gw->mqtt_reqs;
    gw->mqtt_reqs = req;

    err[0] = '\0';
    int rc = gw->hooks.on_mqtt_connect(gw->hooks.ud, &opts, on_mqtt_connect_done, req,
                                       err, sizeof(err));
    free(ca_buf);
    free(cert_buf);
    free(key_buf);
    if (rc != 0) {
        struct gw_mqtt_req **pp = &gw->mqtt_reqs;
        while (*pp) {
            if (*pp == req) {
                *pp = req->next;
                break;
            }
            pp = &(*pp)->next;
        }
        free(req);
        reply_error(c, 500, err[0] ? err : "failed to start mqtt channel");
    }
}

static void handle_health(struct mg_connection *c) {
    cJSON *res = cJSON_CreateObject();
    if (!res) {
        reply_error(c, 500, "out of memory");
        return;
    }
    cJSON_AddStringToObject(res, "status", "ok");
    reply_json(c, 200, res);
    cJSON_Delete(res);
}

static void handle_ready(struct gateway *gw, struct mg_connection *c) {
    struct gateway_channel_status statuses[16];
    size_t n = 0;
    if (gw->hooks.list_channels) {
        n = gw->hooks.list_channels(gw->hooks.ud, statuses, 16);
    }
    int channels_ok = (n > 0);
    for (size_t i = 0; i < n; i++) {
        if (!statuses[i].running) channels_ok = 0;
    }
    int model_ok = config_has_enabled_model(gw->hooks.cfg);
    int ready = (channels_ok && model_ok);

    cJSON *res = cJSON_CreateObject();
    cJSON *checks = res ? cJSON_AddObjectToObject(res, "checks") : NULL;
    cJSON *chs = checks ? cJSON_AddObjectToObject(checks, "channels") : NULL;
    if (!res || !checks || !chs) {
        cJSON_Delete(res);
        reply_error(c, 500, "out of memory");
        return;
    }
    cJSON_AddStringToObject(res, "status", ready ? "ready" : "not ready");
    for (size_t i = 0; i < n; i++) {
        if (statuses[i].name) {
            cJSON_AddBoolToObject(chs, statuses[i].name, statuses[i].running ? 1 : 0);
        }
    }
    cJSON_AddBoolToObject(checks, "model", model_ok ? 1 : 0);
    reply_json(c, ready ? 200 : 503, res);
    cJSON_Delete(res);
}

static void handle_reload(struct gateway *gw, struct mg_connection *c, const struct mg_http_message *hm) {
    const char *tok = gw->hooks.cfg ? gw->hooks.cfg->gateway.auth_token : "";
    if (tok[0] == '\0' || !check_bearer_auth(hm, tok)) {
        reply_error(c, 401, "unauthorized");
        return;
    }

    char err[256];
    err[0] = '\0';
    if (gw->hooks.on_reload && gw->hooks.on_reload(gw->hooks.ud, err, sizeof(err)) != 0) {
        reply_error(c, 500, err[0] ? err : "reload failed");
        return;
    }
    cJSON *res = cJSON_CreateObject();
    if (!res) {
        reply_error(c, 500, "out of memory");
        return;
    }
    cJSON_AddStringToObject(res, "status", "reloaded");
    reply_json(c, 200, res);
    cJSON_Delete(res);
}

static void handle_command(struct gateway *gw, struct mg_connection *c, const struct mg_http_message *hm) {
    if (!is_loopback_conn(c)) {
        const char *tok = gw->hooks.cfg ? gw->hooks.cfg->gateway.auth_token : "";
        if (!check_bearer_auth(hm, tok)) {
            reply_error(c, 401, "unauthorized");
            return;
        }
    }
    if (hm->body.len == 0 || hm->body.len > GW_MAX_BODY_BYTES) {
        reply_error(c, 400, "invalid request body size");
        return;
    }

    cJSON *root = cJSON_ParseWithLength(hm->body.buf, hm->body.len);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        reply_error(c, 400, "invalid JSON body");
        return;
    }
    const cJSON *act_j = cJSON_GetObjectItemCaseSensitive(root, "action");
    if (!cJSON_IsString(act_j) || !act_j->valuestring) {
        cJSON_Delete(root);
        reply_error(c, 400, "missing string 'action'");
        return;
    }
    const char *action = act_j->valuestring;
    const cJSON *payload = cJSON_GetObjectItemCaseSensitive(root, "payload");

    if (strcmp(action, "log_level_switch") == 0) {
        handle_log_level_switch(gw, c, payload);
    } else if (strcmp(action, "model_config") == 0) {
        handle_model_config(gw, c, payload);
    } else if (strcmp(action, "model_status") == 0) {
        handle_model_status(gw, c, payload);
    } else if (strcmp(action, "model_list") == 0) {
        handle_model_list(gw, c, payload);
    } else if (strcmp(action, "model_ping") == 0) {
        handle_model_ping(gw, c, hm, payload);
    } else if (strcmp(action, "weixin_qrcode") == 0) {
        handle_weixin_qrcode(gw, c, hm);
    } else if (strcmp(action, "weixin_status") == 0) {
        handle_weixin_status(gw, c);
    } else if (strcmp(action, "weixin_unbind") == 0) {
        handle_weixin_unbind(gw, c);
    } else if (strcmp(action, "update_status") == 0) {
        handle_update_status(gw, c, payload);
    } else if (strcmp(action, "skill_update") == 0) {
        handle_skill_update(gw, c, payload);
    } else if (strcmp(action, "prompt_update") == 0) {
        handle_prompt_update(gw, c, payload);
    } else if (strcmp(action, "security_policy_update") == 0) {
        handle_security_policy_update(gw, c, payload);
    } else if (strcmp(action, "mqtt_connect") == 0) {
        handle_mqtt_connect(gw, c, hm, payload);
    } else {
        reply_error(c, 400, "unknown action");
    }

    cJSON_Delete(root);
}

static int str_eq(struct mg_str s, const char *lit) {
    size_t n = strlen(lit);
    return s.len == n && memcmp(s.buf, lit, n) == 0;
}

static int parse_content_length_strict(const struct mg_str *s, size_t *out) {
    if (!s || s->len == 0) return -1;
    size_t val = 0;
    for (size_t i = 0; i < s->len; i++) {
        unsigned char ch = (unsigned char)s->buf[i];
        if (ch < '0' || ch > '9') return -1;
        size_t digit = (size_t)(ch - '0');
        if (val > (SIZE_MAX - digit) / 10) return -2;
        val = val * 10 + digit;
    }
    *out = val;
    return 0;
}

static void abort_pings_for_conn(struct gateway *gw, struct mg_connection *c) {
    if (!gw || !c) return;
    struct gw_ping_req **pp = &gw->pings;
    while (*pp) {
        struct gw_ping_req *p = *pp;
        if (p->client_conn == c) {
            *pp = p->next;
            if (gw->ping_count > 0) gw->ping_count--;
            p->client_conn = NULL;
            if (p->http_conn) {
                http_client_abort(p->http_conn);
                p->http_conn = NULL;
            }
            free(p->api_key);
            free(p);
        } else {
            pp = &p->next;
        }
    }
}

static void detach_mqtt_reqs_for_conn(struct gateway *gw, struct mg_connection *c) {
    if (!gw || !c) return;
    for (struct gw_mqtt_req *r = gw->mqtt_reqs; r; r = r->next) {
        if (r->client_conn == c) {
            r->client_conn = NULL;
        }
    }
}

static void gw_ev_cb(struct mg_connection *c, int ev, void *ev_data) {
    struct gateway *gw = (struct gateway *)c->fn_data;
    if (!gw) return;

    if (ev == MG_EV_CLOSE) {
        if (c == gw->listen_conn) {
            gw->listen_conn = NULL;
            return;
        }
        if (gw->wx_qr_client == c) {
            gw->wx_qr_client = NULL;
            gw->wx_qr_close_after = 0;
            if (gw->wx_qr) {
                wechat_qr_async_cancel(gw->wx_qr);
                gw->wx_qr = NULL;
            }
        }
        abort_pings_for_conn(gw, c);
        detach_mqtt_reqs_for_conn(gw, c);
        return;
    }

    if (ev == MG_EV_READ) {
        if (c != gw->listen_conn && !c->is_draining && c->recv.len > GW_MAX_RECV_BYTES) {
            if (gw->wx_qr_client == c) {
                gw->wx_qr_client = NULL;
                gw->wx_qr_close_after = 0;
                if (gw->wx_qr) {
                    wechat_qr_async_cancel(gw->wx_qr);
                    gw->wx_qr = NULL;
                }
            }
            abort_pings_for_conn(gw, c);
            detach_mqtt_reqs_for_conn(gw, c);
            reply_error(c, 413, "request body too large");
            c->pfn = NULL;
            c->is_draining = 1;
            c->recv.len = 0;
        }
        return;
    }

    if (ev == MG_EV_HTTP_HDRS) {
        struct mg_http_message *hm = (struct mg_http_message *)ev_data;
        struct mg_str *hcl = mg_http_get_header(hm, "Content-Length");
        if (hcl) {
            size_t cl = 0;
            int rc = parse_content_length_strict(hcl, &cl);
            if (rc == -1) {
                reply_error(c, 400, "invalid Content-Length");
                c->is_draining = 1;
                c->recv.len = 0;
                return;
            }
            if (rc == -2 || cl > GW_MAX_BODY_BYTES) {
                reply_error(c, 413, "request body too large");
                c->is_draining = 1;
                c->recv.len = 0;
                return;
            }
        }
        return;
    }

    if (ev != MG_EV_HTTP_MSG) return;
    struct mg_http_message *hm = (struct mg_http_message *)ev_data;

    if (str_eq(hm->uri, "/health")) {
        if (!str_eq(hm->method, "GET")) {
            reply_error(c, 405, "method not allowed");
            return;
        }
        handle_health(c);
    } else if (str_eq(hm->uri, "/ready")) {
        if (!str_eq(hm->method, "GET")) {
            reply_error(c, 405, "method not allowed");
            return;
        }
        handle_ready(gw, c);
    } else if (str_eq(hm->uri, "/reload")) {
        if (!str_eq(hm->method, "POST")) {
            reply_error(c, 405, "method not allowed");
            return;
        }
        handle_reload(gw, c, hm);
    } else if (str_eq(hm->uri, "/api/hermit/command")) {
        if (!str_eq(hm->method, "POST")) {
            reply_error(c, 405, "method not allowed");
            return;
        }
        handle_command(gw, c, hm);
    } else {
        reply_error(c, 404, "not found");
    }
}

struct gateway *gateway_create(struct mg_mgr *mgr, const struct gateway_hooks *hooks) {
    if (!mgr || !hooks || !hooks->cfg) return NULL;
    struct gateway *gw = (struct gateway *)calloc(1, sizeof(*gw));
    if (!gw) return NULL;
    gw->mgr = mgr;
    gw->hooks = *hooks;
    gw->orig_log_level = hooks->orig_log_level;

    char url[160];
    const char *listen = hooks->cfg->gateway.listen[0] ? hooks->cfg->gateway.listen : "127.0.0.1:19980";
    if (strncmp(listen, "http://", 7) == 0) {
        snprintf(url, sizeof(url), "%s", listen);
    } else {
        snprintf(url, sizeof(url), "http://%s", listen);
    }
    gw->listen_conn = mg_http_listen(mgr, url, gw_ev_cb, gw);
    if (!gw->listen_conn) {
        MG_ERROR(("gateway: failed to listen on %s", url));
        free(gw);
        return NULL;
    }
    recover_updates(gw);
    MG_INFO(("gateway: listening on %s", url));
    return gw;
}

void gateway_destroy(struct gateway *gw) {
    if (!gw) return;
    if (gw->wx_qr) {
        wechat_qr_async_cancel(gw->wx_qr);
        gw->wx_qr = NULL;
    }
    gw->wx_qr_client = NULL;
    gw->wx_qr_close_after = 0;
    if (gw->log_restore_timer && gw->mgr) {
        mg_timer_free(&gw->mgr->timers, gw->log_restore_timer);
        mg_free(gw->log_restore_timer);
        gw->log_restore_timer = NULL;
    }
    while (gw->pings) {
        struct gw_ping_req *p = gw->pings;
        gw->pings = p->next;
        if (p->http_conn) {
            http_client_abort(p->http_conn);
            p->http_conn = NULL;
        }
        free(p->api_key);
        free(p);
    }
    gw->ping_count = 0;
    while (gw->mqtt_reqs) {
        struct gw_mqtt_req *r = gw->mqtt_reqs;
        gw->mqtt_reqs = r->next;
        r->gw = NULL;
        r->client_conn = NULL;
    }
    if (gw->mgr) {
        for (struct mg_connection *c = gw->mgr->conns; c; c = c->next) {
            if (c->fn_data == gw) {
                c->fn_data = NULL;
                c->is_closing = 1;
            }
        }
    }
    gw->listen_conn = NULL;
    free(gw);
}
