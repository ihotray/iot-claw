#include "channel/wechat.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "utils/cJSON.h"
#include "utils/http_client.h"

#define WECHAT_CHANNEL_VERSION "2.1.1"
#define WECHAT_ILINK_APP_ID "bot"
#define WECHAT_CLIENT_VERSION 131329
#define WECHAT_MAX_RESPONSE_BYTES (256 * 1024)
#define WECHAT_RETRY_DELAY_MS 2000
#define WECHAT_BACKOFF_DELAY_MS 30000
#define WECHAT_MAX_CONSECUTIVE_FAILS 3
#define WECHAT_SEND_MAX_ATTEMPTS 3
#define WECHAT_SEND_RETRY_DELAY_MS 2000
#define WECHAT_MAX_SEND_JOBS 64

#define WECHAT_MSG_TYPE_BOT 2
#define WECHAT_MSG_STATE_FINISH 2
#define WECHAT_ITEM_TYPE_TEXT 1
#define WECHAT_ITEM_TYPE_VOICE 3

struct wechat_send_job;

struct wechat_channel {
    struct channel ch;
    struct mg_mgr *mgr;
    struct wechat_config cfg;
    char sync_buf_path[640];
    char *get_updates_buf;
    char inbound_user_id[256];
    char inbound_context_token[512];
    char task_user_id[256];
    char task_context_token[512];
    struct mg_timer *poll_timer;
    struct mg_connection *poll_conn;
    struct wechat_send_job *send_jobs;
    size_t send_job_count;
    int poll_timeout_sec;
    int poll_in_flight;
    int consecutive_fails;
    unsigned long client_seq;
    int started;
    int stopped;
};

struct wechat_send_job {
    struct wechat_channel *w;
    char *body;
    int attempts;
    struct mg_connection *conn;
    struct mg_timer *retry_timer;
    struct wechat_send_job *next;
};

static int json_int_or(const cJSON *item, int fallback) {
    if (!cJSON_IsNumber(item)) return fallback;
    double v = cJSON_GetNumberValue(item);
    if (!(v >= (double)INT_MIN && v <= (double)INT_MAX)) return fallback;
    return (int)v;
}

static void start_getupdates(struct wechat_channel *w);

static void build_endpoint_url(const char *base_url, const char *endpoint, char *dst, size_t dstlen) {
    size_t blen = strlen(base_url);
    while (blen > 0 && base_url[blen - 1] == '/') blen--;
    snprintf(dst, dstlen, "%.*s/%s", (int)blen, base_url, endpoint);
}

static void build_headers(const struct wechat_channel *w, char *dst, size_t dstlen) {
    uint32_t rnd = 0;
    mg_random(&rnd, sizeof(rnd));
    char num[16];
    int nlen = snprintf(num, sizeof(num), "%u", rnd);
    char uin_b64[32];
    size_t blen = mg_base64_encode((const unsigned char *)num, (size_t)nlen, uin_b64, sizeof(uin_b64));
    if (blen < sizeof(uin_b64)) uin_b64[blen] = '\0';
    else uin_b64[sizeof(uin_b64) - 1] = '\0';

    snprintf(dst, dstlen,
             "Content-Type: application/json\r\n"
             "iLink-App-Id: %s\r\n"
             "iLink-App-ClientVersion: %d\r\n"
             "AuthorizationType: ilink_bot_token\r\n"
             "X-WECHAT-UIN: %s\r\n"
             "Authorization: Bearer %s\r\n",
             WECHAT_ILINK_APP_ID, WECHAT_CLIENT_VERSION, uin_b64, w->cfg.token);
}

static void load_sync_buf(struct wechat_channel *w) {
    if (!w->sync_buf_path[0]) return;
    FILE *f = fopen(w->sync_buf_path, "rb");
    if (!f) return;
    if (fseek(f, 0, SEEK_END) == 0) {
        long sz = ftell(f);
        if (sz > 0 && sz < 1024 * 1024) {
            rewind(f);
            char *buf = (char *)malloc((size_t)sz + 1);
            if (buf) {
                size_t n = fread(buf, 1, (size_t)sz, f);
                buf[n] = '\0';
                free(w->get_updates_buf);
                w->get_updates_buf = buf;
            }
        }
    }
    fclose(f);
}

static void save_sync_buf(const struct wechat_channel *w) {
    if (!w->sync_buf_path[0] || !w->get_updates_buf) return;
    char tmp[656];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp", w->sync_buf_path);
    if (n < 0 || (size_t)n >= sizeof(tmp)) return;
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    size_t len = strlen(w->get_updates_buf);
    int ok = 1;
    if (len > 0 && fwrite(w->get_updates_buf, 1, len, f) != len) ok = 0;
    if (fflush(f) != 0) ok = 0;
    if (fclose(f) != 0) ok = 0;
    if (!ok || rename(tmp, w->sync_buf_path) != 0) {
        remove(tmp);
    }
}

static void poll_timer_cb(void *arg) {
    struct wechat_channel *w = (struct wechat_channel *)arg;
    if (!w) return;
    w->poll_timer = NULL;
    if (!w->stopped) start_getupdates(w);
}

static void schedule_poll(struct wechat_channel *w, uint64_t delay_ms) {
    if (w->stopped) return;
    if (w->poll_timer) {
        mg_timer_free(&w->mgr->timers, w->poll_timer);
        mg_free(w->poll_timer);
        w->poll_timer = NULL;
    }
    w->poll_timer = mg_timer_add(w->mgr, delay_ms, MG_TIMER_ONCE, poll_timer_cb, w);
}

static void schedule_poll_retry(struct wechat_channel *w) {
    w->consecutive_fails++;
    uint64_t delay = WECHAT_RETRY_DELAY_MS;
    if (w->consecutive_fails >= WECHAT_MAX_CONSECUTIVE_FAILS) {
        w->consecutive_fails = 0;
        delay = WECHAT_BACKOFF_DELAY_MS;
    }
    schedule_poll(w, delay);
}

static char *extract_message_text(const cJSON *msg) {
    const cJSON *items = cJSON_GetObjectItemCaseSensitive(msg, "item_list");
    if (!cJSON_IsArray(items)) return NULL;

    size_t cap = 256;
    size_t len = 0;
    char *out = (char *)malloc(cap);
    if (!out) return NULL;
    out[0] = '\0';

    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, items) {
        if (!cJSON_IsObject(item)) continue;
        const cJSON *type_j = cJSON_GetObjectItemCaseSensitive(item, "type");
        int type = json_int_or(type_j, -1);
        if (type < 0) continue;
        const char *piece = NULL;
        if (type == WECHAT_ITEM_TYPE_TEXT) {
            const cJSON *ti = cJSON_GetObjectItemCaseSensitive(item, "text_item");
            const cJSON *t = ti ? cJSON_GetObjectItemCaseSensitive(ti, "text") : NULL;
            if (cJSON_IsString(t) && t->valuestring && t->valuestring[0]) piece = t->valuestring;
        } else if (type == WECHAT_ITEM_TYPE_VOICE) {
            const cJSON *vi = cJSON_GetObjectItemCaseSensitive(item, "voice_item");
            const cJSON *t = vi ? cJSON_GetObjectItemCaseSensitive(vi, "text") : NULL;
            if (cJSON_IsString(t) && t->valuestring && t->valuestring[0]) piece = t->valuestring;
        }
        if (!piece) continue;

        size_t plen = strlen(piece);
        size_t need = len + (len > 0 ? 1 : 0) + plen + 1;
        if (need > cap) {
            size_t new_cap = cap * 2;
            while (new_cap < need) new_cap *= 2;
            char *grown = (char *)realloc(out, new_cap);
            if (!grown) {
                free(out);
                return NULL;
            }
            out = grown;
            cap = new_cap;
        }
        if (len > 0) out[len++] = '\n';
        memcpy(out + len, piece, plen);
        len += plen;
        out[len] = '\0';
    }

    if (len == 0) {
        free(out);
        return NULL;
    }
    return out;
}

static int valid_wechat_field(const char *s, size_t max_buf) {
    if (!s || !s[0]) return 0;
    size_t len = strlen(s);
    if (len >= max_buf) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7F) return 0;
    }
    return 1;
}

static void handle_inbound_msg(struct wechat_channel *w, const cJSON *msg) {
    if (!cJSON_IsObject(msg) || w->stopped) return;
    const cJSON *from = cJSON_GetObjectItemCaseSensitive(msg, "from_user_id");
    if (!cJSON_IsString(from) || !from->valuestring || !from->valuestring[0]) return;
    if (!valid_wechat_field(from->valuestring, sizeof(w->inbound_user_id))) {
        MG_ERROR(("wechat: invalid or overly long from_user_id; rejected"));
        return;
    }

    char *text = extract_message_text(msg);
    if (!text) return;

    const cJSON *ct = cJSON_GetObjectItemCaseSensitive(msg, "context_token");
    w->inbound_context_token[0] = '\0';
    if (!cJSON_IsString(ct) || !valid_wechat_field(ct->valuestring, sizeof(w->inbound_context_token))) {
        MG_ERROR(("wechat: message from %s has missing/invalid context_token; rejected", from->valuestring));
        free(text);
        return;
    }
    snprintf(w->inbound_user_id, sizeof(w->inbound_user_id), "%s", from->valuestring);
    snprintf(w->inbound_context_token, sizeof(w->inbound_context_token), "%s", ct->valuestring);

    channel_set_inbound(&w->ch, w->inbound_user_id);
    if (w->ch.cb.on_message) {
        w->ch.cb.on_message(&w->ch, text, w->ch.cb.ud);
    }
    channel_clear_inbound(&w->ch);
    free(text);
}

static void wechat_bind_turn(struct channel *ch) {
    struct wechat_channel *w = (struct wechat_channel *)ch->ctx;
    if (!w) return;
    if (w->inbound_user_id[0] && w->inbound_context_token[0]) {
        snprintf(w->task_user_id, sizeof(w->task_user_id), "%s", w->inbound_user_id);
        snprintf(w->task_context_token, sizeof(w->task_context_token), "%s", w->inbound_context_token);
    }
}

static void on_getupdates_done(void *userdata, const struct http_response *resp) {
    struct wechat_channel *w = (struct wechat_channel *)userdata;
    if (!w) return;
    w->poll_in_flight = 0;
    w->poll_conn = NULL;
    if (w->stopped) return;

    if (!resp || resp->error || resp->status < 200 || resp->status >= 300 || !resp->body ||
        resp->truncated) {
        MG_ERROR(("wechat: getupdates failed: %s (status=%d%s)",
                  resp && resp->error ? resp->error : "http error",
                  resp ? resp->status : 0,
                  resp && resp->truncated ? ", truncated" : ""));
        schedule_poll_retry(w);
        return;
    }

    cJSON *root = cJSON_ParseWithLength(resp->body, resp->body_len);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        MG_ERROR(("wechat: invalid getupdates JSON"));
        schedule_poll_retry(w);
        return;
    }

    cJSON *ret_j = cJSON_GetObjectItemCaseSensitive(root, "ret");
    cJSON *err_j = cJSON_GetObjectItemCaseSensitive(root, "errcode");
    int ret = json_int_or(ret_j, 0);
    int errcode = json_int_or(err_j, 0);
    if (ret != 0 || errcode != 0) {
        cJSON *errmsg = cJSON_GetObjectItemCaseSensitive(root, "errmsg");
        MG_ERROR(("wechat: getupdates API error ret=%d errcode=%d errmsg=%s",
                  ret, errcode,
                  cJSON_IsString(errmsg) && errmsg->valuestring ? errmsg->valuestring : ""));
        cJSON_Delete(root);
        schedule_poll_retry(w);
        return;
    }

    w->consecutive_fails = 0;

    cJSON *timeout_j = cJSON_GetObjectItemCaseSensitive(root, "longpolling_timeout_ms");
    if (cJSON_IsNumber(timeout_j)) {
        double ms = cJSON_GetNumberValue(timeout_j);
        if (ms >= 1000.0 && ms <= 300000.0) w->poll_timeout_sec = (int)(ms / 1000.0);
    }

    cJSON *buf_j = cJSON_GetObjectItemCaseSensitive(root, "get_updates_buf");
    char *new_cursor = NULL;
    if (cJSON_IsString(buf_j) && buf_j->valuestring && buf_j->valuestring[0]) {
        new_cursor = strdup(buf_j->valuestring);
    }

    int msg_count = 0;
    cJSON *msgs = cJSON_GetObjectItemCaseSensitive(root, "msgs");
    if (cJSON_IsArray(msgs)) {
        const cJSON *msg = NULL;
        cJSON_ArrayForEach(msg, msgs) {
            msg_count++;
            handle_inbound_msg(w, msg);
            if (w->stopped) break;
        }
    }

    if (!w->stopped && new_cursor) {
        free(w->get_updates_buf);
        w->get_updates_buf = new_cursor;
        new_cursor = NULL;
        save_sync_buf(w);
    }
    free(new_cursor);
    cJSON_Delete(root);
    if (!w->stopped) schedule_poll(w, msg_count > 0 ? 10 : 100);
}

static void start_getupdates(struct wechat_channel *w) {
    if (!w || w->stopped || w->poll_in_flight) return;

    cJSON *root = cJSON_CreateObject();
    if (!root) return;
    if (w->get_updates_buf && w->get_updates_buf[0]) {
        cJSON_AddStringToObject(root, "get_updates_buf", w->get_updates_buf);
    }
    cJSON *bi = cJSON_AddObjectToObject(root, "base_info");
    cJSON_AddStringToObject(bi, "channel_version", WECHAT_CHANNEL_VERSION);
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) return;

    char url[512];
    char headers[1024];
    build_endpoint_url(w->cfg.base_url, "ilink/bot/getupdates", url, sizeof(url));
    build_headers(w, headers, sizeof(headers));

    struct http_request req;
    memset(&req, 0, sizeof(req));
    req.method = "POST";
    req.url = url;
    req.headers = headers;
    req.body = body;
    req.body_len = strlen(body);
    req.timeout_sec = w->poll_timeout_sec + 5;
    req.max_response_bytes = WECHAT_MAX_RESPONSE_BYTES;

    w->poll_in_flight = 1;
    int rc = http_request_async_conn(w->mgr, &req, on_getupdates_done, w, &w->poll_conn);
    free(body);
    if (rc != 0) {
        w->poll_in_flight = 0;
        w->poll_conn = NULL;
        schedule_poll_retry(w);
    }
}

static void start_send_job(struct wechat_send_job *job);
static void on_send_done(void *userdata, const struct http_response *resp);

static void remove_send_job(struct wechat_channel *w, struct wechat_send_job *job) {
    if (!w || !job) return;
    struct wechat_send_job **pp = &w->send_jobs;
    while (*pp && *pp != job) pp = &(*pp)->next;
    if (*pp) {
        *pp = job->next;
        if (w->send_job_count > 0) w->send_job_count--;
    }
    if (job->retry_timer) {
        mg_timer_free(&w->mgr->timers, job->retry_timer);
        mg_free(job->retry_timer);
        job->retry_timer = NULL;
    }
    free(job->body);
    free(job);
}

static void send_retry_timer_cb(void *arg) {
    struct wechat_send_job *job = (struct wechat_send_job *)arg;
    if (!job || !job->w) return;
    job->retry_timer = NULL;
    if (job->w->stopped) return;
    start_send_job(job);
}

static void schedule_send_retry(struct wechat_channel *w, struct wechat_send_job *job) {
    job->attempts++;
    if (job->attempts >= WECHAT_SEND_MAX_ATTEMPTS) {
        MG_ERROR(("wechat: sendmessage failed after %d attempts", job->attempts));
        remove_send_job(w, job);
        return;
    }
    job->retry_timer = mg_timer_add(w->mgr, WECHAT_SEND_RETRY_DELAY_MS, MG_TIMER_ONCE,
                                    send_retry_timer_cb, job);
    if (!job->retry_timer) {
        MG_ERROR(("wechat: failed to schedule sendmessage retry"));
        remove_send_job(w, job);
    }
}

static void start_send_job(struct wechat_send_job *job) {
    struct wechat_channel *w = job ? job->w : NULL;
    if (!w || w->stopped) return;

    char url[512];
    char headers[1024];
    build_endpoint_url(w->cfg.base_url, "ilink/bot/sendmessage", url, sizeof(url));
    build_headers(w, headers, sizeof(headers));

    struct http_request req;
    memset(&req, 0, sizeof(req));
    req.method = "POST";
    req.url = url;
    req.headers = headers;
    req.body = job->body;
    req.body_len = strlen(job->body);
    req.timeout_sec = 30;
    req.max_response_bytes = WECHAT_MAX_RESPONSE_BYTES;

    int rc = http_request_async_conn(w->mgr, &req, on_send_done, job, &job->conn);
    if (rc != 0) {
        job->conn = NULL;
        MG_ERROR(("wechat: failed to start sendmessage request"));
        schedule_send_retry(w, job);
    }
}

static void on_send_done(void *userdata, const struct http_response *resp) {
    struct wechat_send_job *job = (struct wechat_send_job *)userdata;
    if (!job) return;
    job->conn = NULL;
    struct wechat_channel *w = job->w;
    if (!w || w->stopped) return;

    int ok = 1;
    if (!resp || resp->error || resp->status < 200 || resp->status >= 300) {
        MG_ERROR(("wechat: sendmessage failed: %s (status=%d)",
                  resp && resp->error ? resp->error : "http error",
                  resp ? resp->status : 0));
        ok = 0;
    } else if (resp->truncated) {
        MG_ERROR(("wechat: sendmessage response truncated"));
        ok = 0;
    } else if (resp->body && resp->body_len > 0) {
        cJSON *root = cJSON_ParseWithLength(resp->body, resp->body_len);
        if (!cJSON_IsObject(root)) {
            MG_ERROR(("wechat: invalid sendmessage response JSON"));
            ok = 0;
        } else {
            cJSON *ret_j = cJSON_GetObjectItemCaseSensitive(root, "ret");
            cJSON *err_j = cJSON_GetObjectItemCaseSensitive(root, "errcode");
            int ret = json_int_or(ret_j, 0);
            int errcode = json_int_or(err_j, 0);
            if (ret != 0 || errcode != 0) {
                MG_ERROR(("wechat: sendmessage API error ret=%d errcode=%d", ret, errcode));
                ok = 0;
            }
        }
        cJSON_Delete(root);
    }
    if (ok) {
        remove_send_job(w, job);
    } else {
        schedule_send_retry(w, job);
    }
}

static int wechat_start(struct channel *ch) {
    struct wechat_channel *w = (struct wechat_channel *)ch->ctx;
    if (!w || w->started) return 0;
    w->stopped = 0;
    w->started = 1;
    load_sync_buf(w);
    start_getupdates(w);
    return 0;
}

static void wechat_stop(struct channel *ch) {
    struct wechat_channel *w = (struct wechat_channel *)ch->ctx;
    if (!w) return;
    w->stopped = 1;
    if (w->poll_timer) {
        mg_timer_free(&w->mgr->timers, w->poll_timer);
        mg_free(w->poll_timer);
        w->poll_timer = NULL;
    }
    if (w->poll_conn) {
        w->poll_conn->is_closing = 1;
        w->poll_conn = NULL;
    }
    for (struct wechat_send_job *job = w->send_jobs; job; job = job->next) {
        if (job->conn) {
            job->conn->is_closing = 1;
            job->conn = NULL;
        }
        if (job->retry_timer) {
            mg_timer_free(&w->mgr->timers, job->retry_timer);
            mg_free(job->retry_timer);
            job->retry_timer = NULL;
        }
    }
    w->started = 0;
}

static void wechat_destroy(struct channel *ch) {
    struct wechat_channel *w = (struct wechat_channel *)ch->ctx;
    if (!w) return;
    wechat_stop(ch);
    struct wechat_send_job *job = w->send_jobs;
    while (job) {
        struct wechat_send_job *next = job->next;
        if (job->retry_timer) {
            mg_timer_free(&w->mgr->timers, job->retry_timer);
            mg_free(job->retry_timer);
        }
        free(job->body);
        free(job);
        job = next;
    }
    w->send_jobs = NULL;
    w->send_job_count = 0;
    free(w->get_updates_buf);
    free(w);
}

static int wechat_send(struct channel *ch, const char *text, int is_error) {
    (void)is_error;
    struct wechat_channel *w = (struct wechat_channel *)ch->ctx;
    if (!w || w->stopped || !text || !text[0]) return -1;
    const char *user_id = (w->ch.in_inbound && w->inbound_user_id[0])
                              ? w->inbound_user_id
                              : w->task_user_id;
    const char *context_token = (w->ch.in_inbound && w->inbound_context_token[0])
                                    ? w->inbound_context_token
                                    : w->task_context_token;
    if (!user_id[0] || !context_token[0]) {
        MG_ERROR(("wechat: missing reply user_id or context_token"));
        return -1;
    }

    char client_id[64];
    snprintf(client_id, sizeof(client_id), "iot-claw-%lu-%llu",
             ++w->client_seq, (unsigned long long)mg_millis());

    cJSON *root = cJSON_CreateObject();
    if (!root) return -1;
    cJSON *msg = cJSON_AddObjectToObject(root, "msg");
    cJSON_AddStringToObject(msg, "to_user_id", user_id);
    cJSON_AddStringToObject(msg, "client_id", client_id);
    cJSON_AddNumberToObject(msg, "message_type", WECHAT_MSG_TYPE_BOT);
    cJSON_AddNumberToObject(msg, "message_state", WECHAT_MSG_STATE_FINISH);
    cJSON_AddStringToObject(msg, "context_token", context_token);
    cJSON *items = cJSON_AddArrayToObject(msg, "item_list");
    cJSON *item = cJSON_CreateObject();
    cJSON_AddNumberToObject(item, "type", WECHAT_ITEM_TYPE_TEXT);
    cJSON *ti = cJSON_AddObjectToObject(item, "text_item");
    cJSON_AddStringToObject(ti, "text", text);
    cJSON_AddItemToArray(items, item);
    cJSON *bi = cJSON_AddObjectToObject(root, "base_info");
    cJSON_AddStringToObject(bi, "channel_version", WECHAT_CHANNEL_VERSION);

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) return -1;

    if (w->send_job_count >= WECHAT_MAX_SEND_JOBS) {
        MG_ERROR(("wechat: send queue full (%zu pending); dropping reply", w->send_job_count));
        free(body);
        return -1;
    }
    struct wechat_send_job *job = (struct wechat_send_job *)calloc(1, sizeof(*job));
    if (!job) {
        free(body);
        return -1;
    }
    job->w = w;
    job->body = body;
    job->next = w->send_jobs;
    w->send_jobs = job;
    w->send_job_count++;
    start_send_job(job);
    return 0;
}

static const struct channel_ops s_wechat_ops = {
    .name = "wechat",
    .start = wechat_start,
    .stop = wechat_stop,
    .destroy = wechat_destroy,
    .send = wechat_send,
    .prompt = NULL,
    .bind_turn = wechat_bind_turn,
};

struct channel *channel_create_wechat(struct mg_mgr *mgr, const struct claw_config *cfg) {
    if (!mgr || !cfg || !cfg->wechat.base_url[0] || !cfg->wechat.token[0]) return NULL;
    struct wechat_channel *w = (struct wechat_channel *)calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->mgr = mgr;
    w->cfg = cfg->wechat;
    w->poll_timeout_sec = cfg->wechat.poll_timeout_sec > 0 ? cfg->wechat.poll_timeout_sec : 35;
    if (cfg->workspace[0]) {
        snprintf(w->sync_buf_path, sizeof(w->sync_buf_path), "%s/wechat_sync_buf.txt", cfg->workspace);
    }
    w->ch.ops = &s_wechat_ops;
    w->ch.ctx = w;
    return &w->ch;
}
