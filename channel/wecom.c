#include "channel/wecom.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "utils/cJSON.h"
#include "utils/http_client.h"

#define WECOM_CONNECT_TIMEOUT_MS 15000ULL
#define WECOM_SUBSCRIBE_TIMEOUT_MS 10000ULL
#define WECOM_HEARTBEAT_INTERVAL_MS 30000ULL
#define WECOM_HEARTBEAT_TIMEOUT_MS 15000ULL
#define WECOM_STREAM_MAX_DURATION_MS (5ULL * 60ULL * 1000ULL + 30ULL * 1000ULL)
#define WECOM_STREAM_GRACEFUL_CLOSE_MS (5ULL * 60ULL * 1000ULL)
#define WECOM_STREAM_KEEPALIVE_MS 20000ULL
#define WECOM_STREAM_MIN_INTERVAL_MS 500ULL
#define WECOM_BACKOFF_INITIAL_MS 1000ULL
#define WECOM_BACKOFF_MAX_MS 60000ULL
#define WECOM_MAX_PAYLOAD_BYTES (256 * 1024)
#define WECOM_MAX_STREAM_BYTES (64 * 1024)
#define WECOM_RECENT_MSG_MAX 64

struct wecom_channel {
    struct channel ch;
    struct mg_mgr *mgr;
    struct wecom_config cfg;
    struct mg_connection *conn;
    struct mg_timer *timer;

    int connected;
    int subscribed;
    int started;
    int stopped;

    uint64_t connect_started;
    uint64_t subscribe_sent_at;
    uint64_t last_ping_at;
    uint64_t ping_sent_at;
    uint64_t next_connect_at;
    uint64_t backoff_ms;

    char subscribe_req_id[32];
    char ping_req_id[32];
    unsigned long req_seq;

    char recent_msgids[WECOM_RECENT_MSG_MAX][128];
    size_t recent_idx;

    /* Current inbound message context (valid during on_message) */
    char inbound_req_id[128];
    char inbound_chat_id[256];
    unsigned int inbound_chat_type;
    char last_chat_id[256];
    unsigned int last_chat_type;

    /* Bound active turn context */
    char task_req_id[128];
    char task_chat_id[256];
    unsigned int task_chat_type;
    char task_stream_id[32];
    uint64_t task_started_at;
    uint64_t task_last_stream_at;
    int task_stream_opened;
    int task_stream_finished;
    int task_mid_stream;
    int task_need_sep;

    char *stream_buf;
    size_t stream_len;
    size_t stream_cap;
};

static int valid_wecom_field(const char *s, size_t max_buf) {
    if (!s || !s[0]) return 0;
    size_t len = strlen(s);
    if (len >= max_buf) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7F) return 0;
    }
    return 1;
}

static void generate_id(struct wecom_channel *w, const char *prefix, char *dst, size_t dstlen) {
    uint32_t rnd = 0;
    mg_random(&rnd, sizeof(rnd));
    snprintf(dst, dstlen, "%s_%lx_%08x", prefix, ++w->req_seq, (unsigned)rnd);
}

static int recent_msgid_mark(struct wecom_channel *w, const char *msgid) {
    if (!msgid || !msgid[0]) return 1;
    for (size_t i = 0; i < WECOM_RECENT_MSG_MAX; i++) {
        if (w->recent_msgids[i][0] && strcmp(w->recent_msgids[i], msgid) == 0) {
            return 0;
        }
    }
    snprintf(w->recent_msgids[w->recent_idx], sizeof(w->recent_msgids[0]), "%s", msgid);
    w->recent_idx = (w->recent_idx + 1) % WECOM_RECENT_MSG_MAX;
    return 1;
}

static int send_ws_json(struct wecom_channel *w, cJSON *root) {
    if (!w || !w->conn || !w->connected || !root) return -1;
    char *json = cJSON_PrintUnformatted(root);
    if (!json) return -1;
    size_t len = strlen(json);
    size_t sent = mg_ws_send(w->conn, json, len, WEBSOCKET_OP_TEXT);
    free(json);
    return sent >= len ? 0 : -1;
}

static int send_subscribe(struct wecom_channel *w) {
    generate_id(w, "sub", w->subscribe_req_id, sizeof(w->subscribe_req_id));
    cJSON *root = cJSON_CreateObject();
    cJSON *hdrs = root ? cJSON_AddObjectToObject(root, "headers") : NULL;
    cJSON *body = root ? cJSON_AddObjectToObject(root, "body") : NULL;
    if (!root || !hdrs || !body) {
        cJSON_Delete(root);
        return -1;
    }
    cJSON_AddStringToObject(root, "cmd", "aibot_subscribe");
    cJSON_AddStringToObject(hdrs, "req_id", w->subscribe_req_id);
    cJSON_AddStringToObject(body, "bot_id", w->cfg.bot_id);
    cJSON_AddStringToObject(body, "secret", w->cfg.secret);

    int rc = send_ws_json(w, root);
    cJSON_Delete(root);
    if (rc == 0) {
        w->subscribe_sent_at = mg_millis();
    }
    return rc;
}

static int send_ping(struct wecom_channel *w) {
    generate_id(w, "ping", w->ping_req_id, sizeof(w->ping_req_id));
    cJSON *root = cJSON_CreateObject();
    cJSON *hdrs = root ? cJSON_AddObjectToObject(root, "headers") : NULL;
    if (!root || !hdrs) {
        cJSON_Delete(root);
        return -1;
    }
    cJSON_AddStringToObject(root, "cmd", "ping");
    cJSON_AddStringToObject(hdrs, "req_id", w->ping_req_id);

    int rc = send_ws_json(w, root);
    cJSON_Delete(root);
    if (rc == 0) {
        uint64_t now = mg_millis();
        w->ping_sent_at = now;
        w->last_ping_at = now;
    }
    return rc;
}

static int send_stream_frame(struct wecom_channel *w, const char *req_id, const char *stream_id,
                             int finish, const char *content) {
    if (!w || !w->connected || !w->subscribed || !req_id || !req_id[0] || !stream_id || !stream_id[0]) {
        return -1;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON *hdrs = root ? cJSON_AddObjectToObject(root, "headers") : NULL;
    cJSON *body = root ? cJSON_AddObjectToObject(root, "body") : NULL;
    cJSON *stream = body ? cJSON_AddObjectToObject(body, "stream") : NULL;
    if (!root || !hdrs || !body || !stream) {
        cJSON_Delete(root);
        return -1;
    }
    cJSON_AddStringToObject(root, "cmd", "aibot_respond_msg");
    cJSON_AddStringToObject(hdrs, "req_id", req_id);
    cJSON_AddStringToObject(body, "msgtype", "stream");
    cJSON_AddStringToObject(stream, "id", stream_id);
    cJSON_AddBoolToObject(stream, "finish", finish ? 1 : 0);
    if (content && content[0]) {
        cJSON_AddStringToObject(stream, "content", content);
    }

    int rc = send_ws_json(w, root);
    cJSON_Delete(root);
    MG_DEBUG(("wecom: stream req_id=%s sid=%s finish=%d len=%zu rc=%d",
              req_id, stream_id, finish ? 1 : 0, content ? strlen(content) : 0, rc));
    return rc;
}

static int send_active_push(struct wecom_channel *w, const char *chat_id, unsigned int chat_type,
                            const char *content) {
    if (!w || !w->connected || !w->subscribed || !chat_id || !chat_id[0] || !content || !content[0]) {
        return -1;
    }
    char req_id[32];
    generate_id(w, "push", req_id, sizeof(req_id));

    cJSON *root = cJSON_CreateObject();
    cJSON *hdrs = root ? cJSON_AddObjectToObject(root, "headers") : NULL;
    cJSON *body = root ? cJSON_AddObjectToObject(root, "body") : NULL;
    cJSON *md = body ? cJSON_AddObjectToObject(body, "markdown") : NULL;
    if (!root || !hdrs || !body || !md) {
        cJSON_Delete(root);
        return -1;
    }
    cJSON_AddStringToObject(root, "cmd", "aibot_send_msg");
    cJSON_AddStringToObject(hdrs, "req_id", req_id);
    cJSON_AddStringToObject(body, "chatid", chat_id);
    if (chat_type > 0) cJSON_AddNumberToObject(body, "chat_type", (double)chat_type);
    cJSON_AddStringToObject(body, "msgtype", "markdown");
    cJSON_AddStringToObject(md, "content", content);

    int rc = send_ws_json(w, root);
    cJSON_Delete(root);
    MG_DEBUG(("wecom: active_push chat=%s len=%zu rc=%d", chat_id, strlen(content), rc));
    return rc;
}

static char *extract_incoming_text(const cJSON *body) {
    if (!cJSON_IsObject(body)) return NULL;
    const cJSON *mt = cJSON_GetObjectItemCaseSensitive(body, "msgtype");
    const char *msgtype = (cJSON_IsString(mt) && mt->valuestring) ? mt->valuestring : "";

    char *out = NULL;
    if (strcmp(msgtype, "text") == 0) {
        const cJSON *t = cJSON_GetObjectItemCaseSensitive(body, "text");
        const cJSON *c = cJSON_IsObject(t) ? cJSON_GetObjectItemCaseSensitive(t, "content") : NULL;
        if (cJSON_IsString(c) && c->valuestring) out = strdup(c->valuestring);
    } else if (strcmp(msgtype, "voice") == 0) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "voice");
        const cJSON *c = cJSON_IsObject(v) ? cJSON_GetObjectItemCaseSensitive(v, "content") : NULL;
        if (cJSON_IsString(c) && c->valuestring) out = strdup(c->valuestring);
    } else if (strcmp(msgtype, "mixed") == 0) {
        const cJSON *mixed = cJSON_GetObjectItemCaseSensitive(body, "mixed");
        const cJSON *items = cJSON_IsObject(mixed)
                                 ? cJSON_GetObjectItemCaseSensitive(mixed, "msg_item")
                                 : NULL;
        if (cJSON_IsArray(items)) {
            size_t cap = 256;
            size_t len = 0;
            out = (char *)malloc(cap);
            if (!out) return NULL;
            out[0] = '\0';
            const cJSON *it = NULL;
            cJSON_ArrayForEach(it, items) {
                const cJSON *imt = cJSON_GetObjectItemCaseSensitive(it, "msgtype");
                if (!cJSON_IsString(imt) || strcmp(imt->valuestring, "text") != 0) continue;
                const cJSON *t = cJSON_GetObjectItemCaseSensitive(it, "text");
                const cJSON *c = cJSON_IsObject(t) ? cJSON_GetObjectItemCaseSensitive(t, "content") : NULL;
                if (!cJSON_IsString(c) || !c->valuestring || !c->valuestring[0]) continue;
                size_t clen = strlen(c->valuestring);
                size_t need = len + (len > 0 ? 1 : 0) + clen + 1;
                if (need > WECOM_MAX_PAYLOAD_BYTES) break;
                if (need > cap) {
                    while (cap < need) cap *= 2;
                    char *nb = (char *)realloc(out, cap);
                    if (!nb) {
                        free(out);
                        return NULL;
                    }
                    out = nb;
                }
                if (len > 0) out[len++] = '\n';
                memcpy(out + len, c->valuestring, clen);
                len += clen;
                out[len] = '\0';
            }
        }
    }

    if (!out || !out[0]) {
        free(out);
        out = NULL;
        const cJSON *q = cJSON_GetObjectItemCaseSensitive(body, "quote");
        const cJSON *qt = cJSON_IsObject(q) ? cJSON_GetObjectItemCaseSensitive(q, "text") : NULL;
        const cJSON *qc = cJSON_IsObject(qt) ? cJSON_GetObjectItemCaseSensitive(qt, "content") : NULL;
        if (cJSON_IsString(qc) && qc->valuestring && qc->valuestring[0]) {
            out = strdup(qc->valuestring);
        }
    }
    if (!out) return NULL;

    /* Trim leading/trailing whitespace */
    char *s = out;
    while (*s && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) len--;
    if (len == 0) {
        free(out);
        return NULL;
    }
    if (s != out) memmove(out, s, len);
    out[len] = '\0';
    return out;
}

static void handle_msg_callback(struct wecom_channel *w, const char *req_id, const cJSON *body) {
    if (!w || w->stopped || !valid_wecom_field(req_id, sizeof(w->inbound_req_id)) || !cJSON_IsObject(body)) {
        return;
    }
    const cJSON *ev = cJSON_GetObjectItemCaseSensitive(body, "event");
    if (cJSON_IsObject(ev)) {
        const cJSON *et = cJSON_GetObjectItemCaseSensitive(ev, "eventtype");
        if (cJSON_IsString(et) && et->valuestring && et->valuestring[0]) return;
    }

    const cJSON *mid = cJSON_GetObjectItemCaseSensitive(body, "msgid");
    if (cJSON_IsString(mid) && mid->valuestring && mid->valuestring[0]) {
        if (!recent_msgid_mark(w, mid->valuestring)) return;
    }

    const cJSON *cid = cJSON_GetObjectItemCaseSensitive(body, "chatid");
    const cJSON *from = cJSON_GetObjectItemCaseSensitive(body, "from");
    const cJSON *uid = cJSON_IsObject(from) ? cJSON_GetObjectItemCaseSensitive(from, "userid") : NULL;
    const char *chat_id = (cJSON_IsString(cid) && cid->valuestring && cid->valuestring[0])
                              ? cid->valuestring
                              : ((cJSON_IsString(uid) && uid->valuestring) ? uid->valuestring : "");
    if (!valid_wecom_field(chat_id, sizeof(w->inbound_chat_id))) {
        MG_ERROR(("wecom: dropping message with missing/invalid chat_id"));
        return;
    }

    const cJSON *ct = cJSON_GetObjectItemCaseSensitive(body, "chattype");
    unsigned int chat_type = (cJSON_IsString(ct) && ct->valuestring &&
                              strcmp(ct->valuestring, "group") == 0)
                                 ? 2U
                                 : 1U;

    char *text = extract_incoming_text(body);
    if (!text) {
        char sid[32];
        generate_id(w, "unsup", sid, sizeof(sid));
        (void)send_stream_frame(w, req_id, sid, 1, "暂不支持该消息类型，请发送文字消息。");
        return;
    }
    MG_DEBUG(("wecom: recv req_id=%s chat=%s len=%zu", req_id, chat_id, strlen(text)));

    snprintf(w->inbound_req_id, sizeof(w->inbound_req_id), "%s", req_id);
    snprintf(w->inbound_chat_id, sizeof(w->inbound_chat_id), "%s", chat_id);
    w->inbound_chat_type = chat_type;
    snprintf(w->last_chat_id, sizeof(w->last_chat_id), "%s", chat_id);
    w->last_chat_type = chat_type;

    channel_set_inbound(&w->ch, chat_id);
    if (w->ch.cb.on_message) {
        w->ch.cb.on_message(&w->ch, text, w->ch.cb.ud);
    }
    channel_clear_inbound(&w->ch);

    w->inbound_req_id[0] = '\0';
    w->inbound_chat_id[0] = '\0';
    w->inbound_chat_type = 0;
    free(text);
}

static void handle_ws_frame(struct wecom_channel *w, struct mg_connection *c,
                            const struct mg_ws_message *wm) {
    if (!w || w->stopped || !wm || wm->data.len == 0) return;
    if (wm->data.len > WECOM_MAX_PAYLOAD_BYTES) {
        MG_ERROR(("wecom: dropping oversized frame (%zu bytes)", wm->data.len));
        return;
    }

    cJSON *root = cJSON_ParseWithLength(wm->data.buf, wm->data.len);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return;
    }

    const cJSON *cmd_j = cJSON_GetObjectItemCaseSensitive(root, "cmd");
    const char *cmd = (cJSON_IsString(cmd_j) && cmd_j->valuestring) ? cmd_j->valuestring : "";
    const cJSON *hdrs = cJSON_GetObjectItemCaseSensitive(root, "headers");
    const cJSON *rid_j = cJSON_IsObject(hdrs) ? cJSON_GetObjectItemCaseSensitive(hdrs, "req_id") : NULL;
    const char *req_id = (cJSON_IsString(rid_j) && rid_j->valuestring) ? rid_j->valuestring : "";
    const cJSON *ec_j = cJSON_GetObjectItemCaseSensitive(root, "errcode");
    int errcode = 0;
    if (cJSON_IsNumber(ec_j)) {
        double ev = cJSON_GetNumberValue(ec_j);
        if (ev >= (double)INT_MIN && ev <= (double)INT_MAX) errcode = (int)ev;
        else errcode = -1;
    }

    if (cmd[0] == '\0' && req_id[0] != '\0') {
        /* Command ACK */
        if (w->subscribe_req_id[0] && strcmp(req_id, w->subscribe_req_id) == 0) {
            w->subscribe_req_id[0] = '\0';
            w->subscribe_sent_at = 0;
            if (errcode == 0) {
                w->subscribed = 1;
                w->backoff_ms = WECOM_BACKOFF_INITIAL_MS;
                w->last_ping_at = mg_millis();
                MG_INFO(("wecom: subscribed as bot_id=%s", w->cfg.bot_id));
            } else {
                const cJSON *em = cJSON_GetObjectItemCaseSensitive(root, "errmsg");
                MG_ERROR(("wecom: subscribe failed errcode=%d errmsg=%s",
                          errcode,
                          cJSON_IsString(em) && em->valuestring ? em->valuestring : ""));
                c->is_closing = 1;
            }
        } else if (w->ping_req_id[0] && strcmp(req_id, w->ping_req_id) == 0) {
            w->ping_req_id[0] = '\0';
            w->ping_sent_at = 0;
            if (errcode != 0) {
                MG_ERROR(("wecom: ping ack error errcode=%d", errcode));
                c->is_closing = 1;
            }
        }
    } else if (strcmp(cmd, "aibot_msg_callback") == 0) {
        const cJSON *body = cJSON_GetObjectItemCaseSensitive(root, "body");
        handle_msg_callback(w, req_id, body);
    }

    cJSON_Delete(root);
}

static void wecom_ev_connect_cb(struct mg_connection *c, struct wecom_channel *w) {
    if (!c->is_tls) return;
    http_client_tls_init(c, w->cfg.url);
}

static void wecom_ev_ws_open_cb(struct mg_connection *c, struct wecom_channel *w) {
    w->connected = 1;
    w->connect_started = 0;
    MG_INFO(("wecom: websocket connected to %s", w->cfg.url));
    if (send_subscribe(w) != 0) {
        MG_ERROR(("wecom: failed to send aibot_subscribe"));
        c->is_closing = 1;
    }
}

static void wecom_ev_error_cb(struct mg_connection *c, void *ev_data) {
    const char *msg = ev_data ? (const char *)ev_data : "ws error";
    if (strstr(msg, "DNS timeout") != NULL) http_client_notify_dns_timeout();
    MG_ERROR(("wecom: %lu %s", c->id, msg));
    c->is_closing = 1;
}

static void wecom_ev_close_cb(struct mg_connection *c, struct wecom_channel *w) {
    MG_INFO(("wecom: websocket closed"));
    if (w->conn == c) w->conn = NULL;
    w->connected = 0;
    w->subscribed = 0;
    w->connect_started = 0;
    w->subscribe_sent_at = 0;
    w->ping_sent_at = 0;
    w->subscribe_req_id[0] = '\0';
    w->ping_req_id[0] = '\0';
    /* Old req_id is bound to the closed WS connection; keep task_chat_id for active push fallback. */
    w->task_req_id[0] = '\0';
    w->task_stream_opened = 0;
    if (!w->stopped) {
        w->next_connect_at = mg_millis() + w->backoff_ms;
        if (w->backoff_ms < WECOM_BACKOFF_MAX_MS) {
            w->backoff_ms *= 2;
            if (w->backoff_ms > WECOM_BACKOFF_MAX_MS) w->backoff_ms = WECOM_BACKOFF_MAX_MS;
        }
    }
}

static void wecom_cb(struct mg_connection *c, int ev, void *ev_data) {
    struct wecom_channel *w = (struct wecom_channel *)c->fn_data;
    if (!w) return;

    switch (ev) {
        case MG_EV_CONNECT:
            wecom_ev_connect_cb(c, w);
            break;
        case MG_EV_WS_OPEN:
            wecom_ev_ws_open_cb(c, w);
            break;
        case MG_EV_WS_MSG:
            handle_ws_frame(w, c, (const struct mg_ws_message *)ev_data);
            break;
        case MG_EV_ERROR:
            wecom_ev_error_cb(c, ev_data);
            break;
        case MG_EV_CLOSE:
            wecom_ev_close_cb(c, w);
            break;
        default:
            break;
    }
}

static void wecom_timer_cb(void *arg) {
    struct wecom_channel *w = (struct wecom_channel *)arg;
    if (!w || w->stopped) return;
    uint64_t now = mg_millis();

    if (!w->conn) {
        if (w->next_connect_at && now < w->next_connect_at) return;
        w->connect_started = now;
        w->conn = mg_ws_connect(w->mgr, w->cfg.url, wecom_cb, w, NULL);
        if (!w->conn) {
            w->connect_started = 0;
            w->next_connect_at = now + w->backoff_ms;
            if (w->backoff_ms < WECOM_BACKOFF_MAX_MS) {
                w->backoff_ms *= 2;
                if (w->backoff_ms > WECOM_BACKOFF_MAX_MS) w->backoff_ms = WECOM_BACKOFF_MAX_MS;
            }
        }
        return;
    }

    if (!w->connected) {
        if (w->connect_started && now > w->connect_started &&
            now - w->connect_started > WECOM_CONNECT_TIMEOUT_MS) {
            MG_ERROR(("wecom: websocket connect timeout"));
            w->conn->is_closing = 1;
        }
        return;
    }

    if (!w->subscribed) {
        if (w->subscribe_sent_at && now > w->subscribe_sent_at &&
            now - w->subscribe_sent_at > WECOM_SUBSCRIBE_TIMEOUT_MS) {
            MG_ERROR(("wecom: subscribe ack timeout"));
            w->conn->is_closing = 1;
        }
        return;
    }

    if (w->ping_sent_at && now > w->ping_sent_at &&
        now - w->ping_sent_at > WECOM_HEARTBEAT_TIMEOUT_MS) {
        MG_ERROR(("wecom: heartbeat timeout"));
        w->conn->is_closing = 1;
        return;
    }

    if (!w->ping_sent_at && now >= w->last_ping_at + WECOM_HEARTBEAT_INTERVAL_MS) {
        (void)send_ping(w);
    }

    /* Keep an open stream alive during long tool runs, and close it gracefully
     * before WeCom's server-side stream timeout replaces it with an error bubble. */
    if (w->task_stream_opened && !w->task_stream_finished && w->task_req_id[0]) {
        if (now > w->task_started_at &&
            now - w->task_started_at >= WECOM_STREAM_GRACEFUL_CLOSE_MS) {
            const char *closing = (w->stream_buf && w->stream_len > 0)
                                      ? w->stream_buf
                                      : "正在处理中，完成后将推送结果...";
            (void)send_stream_frame(w, w->task_req_id, w->task_stream_id, 1, closing);
            w->task_req_id[0] = '\0';
            w->task_stream_opened = 0;
            w->task_need_sep = 0;
            w->stream_len = 0;
            if (w->stream_buf) w->stream_buf[0] = '\0';
        } else if (now > w->task_last_stream_at &&
                   now - w->task_last_stream_at >= WECOM_STREAM_KEEPALIVE_MS) {
            const char *content = (w->stream_buf && w->stream_len > 0) ? w->stream_buf : "";
            if (send_stream_frame(w, w->task_req_id, w->task_stream_id, 0, content) == 0) {
                w->task_last_stream_at = now;
            }
        }
    }
}

static int wecom_start(struct channel *ch) {
    struct wecom_channel *w = (struct wecom_channel *)ch->ctx;
    if (!w || w->started) return 0;
    w->stopped = 0;
    w->started = 1;
    w->backoff_ms = WECOM_BACKOFF_INITIAL_MS;
    w->next_connect_at = 0;
    w->timer = mg_timer_add(w->mgr, 1000, MG_TIMER_REPEAT | MG_TIMER_RUN_NOW, wecom_timer_cb, w);
    if (!w->timer) {
        w->started = 0;
        return -1;
    }
    return 0;
}

static void wecom_stop(struct channel *ch) {
    struct wecom_channel *w = (struct wecom_channel *)ch->ctx;
    if (!w) return;
    w->stopped = 1;
    if (w->timer) {
        mg_timer_free(&w->mgr->timers, w->timer);
        mg_free(w->timer);
        w->timer = NULL;
    }
    if (w->conn) {
        w->conn->fn_data = NULL;
        w->conn->is_closing = 1;
        w->conn = NULL;
    }
    w->connected = 0;
    w->subscribed = 0;
    w->connect_started = 0;
    w->subscribe_sent_at = 0;
    w->ping_sent_at = 0;
    w->subscribe_req_id[0] = '\0';
    w->ping_req_id[0] = '\0';
    w->started = 0;
}

static void wecom_destroy(struct channel *ch) {
    struct wecom_channel *w = (struct wecom_channel *)ch->ctx;
    if (!w) return;
    wecom_stop(ch);
    free(w->stream_buf);
    free(w);
}

static void wecom_bind_turn(struct channel *ch) {
    struct wecom_channel *w = (struct wecom_channel *)ch->ctx;
    if (!w) return;
    w->task_req_id[0] = '\0';
    w->task_chat_id[0] = '\0';
    w->task_chat_type = 0;
    w->task_stream_id[0] = '\0';
    w->task_started_at = mg_millis();
    w->task_last_stream_at = 0;
    w->task_stream_opened = 0;
    w->task_stream_finished = 0;
    w->task_mid_stream = 0;
    w->task_need_sep = 0;
    w->stream_len = 0;
    if (w->stream_buf) w->stream_buf[0] = '\0';

    if (!w->inbound_req_id[0]) {
        /* Proactive / cron turn: bind targeted peer for active push delivery. */
        if (ch->inbound_peer && ch->inbound_peer[0] &&
            valid_wecom_field(ch->inbound_peer, sizeof(w->task_chat_id))) {
            snprintf(w->task_chat_id, sizeof(w->task_chat_id), "%s", ch->inbound_peer);
            w->task_chat_type = (strcmp(ch->inbound_peer, w->last_chat_id) == 0)
                                    ? w->last_chat_type
                                    : 0U;
        }
        return;
    }

    snprintf(w->task_req_id, sizeof(w->task_req_id), "%s", w->inbound_req_id);
    snprintf(w->task_chat_id, sizeof(w->task_chat_id), "%s", w->inbound_chat_id);
    w->task_chat_type = w->inbound_chat_type;
    generate_id(w, "st", w->task_stream_id, sizeof(w->task_stream_id));

    if (send_stream_frame(w, w->task_req_id, w->task_stream_id, 0, "") == 0) {
        w->task_stream_opened = 1;
        w->task_last_stream_at = w->task_started_at;
    }
}

static void wecom_unbind_turn(struct channel *ch) {
    struct wecom_channel *w = (struct wecom_channel *)ch->ctx;
    if (!w) return;
    if (!w->task_stream_finished &&
        (w->task_stream_opened || (w->stream_buf && w->stream_len > 0))) {
        const char *closing = (w->stream_buf && w->stream_len > 0) ? w->stream_buf : "";
        uint64_t now = mg_millis();
        int rc = -1;
        if (w->task_req_id[0] && now - w->task_started_at <= WECOM_STREAM_MAX_DURATION_MS) {
            rc = send_stream_frame(w, w->task_req_id, w->task_stream_id, 1, closing);
        }
        if (rc != 0 && closing[0] && w->task_chat_id[0]) {
            (void)send_active_push(w, w->task_chat_id, w->task_chat_type, closing);
        }
    }
    w->task_req_id[0] = '\0';
    w->task_chat_id[0] = '\0';
    w->task_chat_type = 0;
    w->task_stream_id[0] = '\0';
    w->task_started_at = 0;
    w->task_last_stream_at = 0;
    w->task_stream_opened = 0;
    w->task_stream_finished = 0;
    w->task_mid_stream = 0;
    w->task_need_sep = 0;
    w->stream_len = 0;
    if (w->stream_buf) w->stream_buf[0] = '\0';
}

static int wecom_stream_append(struct wecom_channel *w, const char *data, size_t len) {
    if (!data || len == 0) return 0;
    if (w->stream_len >= WECOM_MAX_STREAM_BYTES) return 0;

    size_t avail = WECOM_MAX_STREAM_BYTES - w->stream_len;
    size_t take = len;
    if (take > avail) {
        take = avail;
        if (take > 0 && (((unsigned char)data[take]) & 0xC0) == 0x80) {
            while (take > 0 && (((unsigned char)data[take - 1]) & 0xC0) == 0x80) {
                take--;
            }
            if (take > 0) take--;
        }
    }
    if (take == 0) return 0;

    if (w->stream_len + take + 1 > w->stream_cap) {
        size_t ncap = w->stream_cap ? w->stream_cap * 2 : 1024;
        while (ncap < w->stream_len + take + 1) ncap *= 2;
        char *nb = (char *)realloc(w->stream_buf, ncap);
        if (!nb) return -1;
        w->stream_buf = nb;
        w->stream_cap = ncap;
    }
    memcpy(w->stream_buf + w->stream_len, data, take);
    w->stream_len += take;
    w->stream_buf[w->stream_len] = '\0';
    return 0;
}

static int wecom_send_delta(struct channel *ch, const char *delta, size_t len) {
    struct wecom_channel *w = (struct wecom_channel *)ch->ctx;
    if (!w || w->stopped || !delta || len == 0) return -1;
    if (w->task_stream_finished) return -1;
    if (!w->task_req_id[0] && !w->task_mid_stream) return -1;

    if (w->task_need_sep) {
        w->task_need_sep = 0;
        if (w->stream_len > 0) {
            (void)wecom_stream_append(w, "\n\n", 2);
        }
    }
    if (wecom_stream_append(w, delta, len) != 0) return -1;
    w->task_mid_stream = 1;

    if (!w->task_req_id[0]) return 0;
    uint64_t now = mg_millis();
    if (now - w->task_started_at <= WECOM_STREAM_MAX_DURATION_MS &&
        (w->task_last_stream_at == 0 || now - w->task_last_stream_at >= WECOM_STREAM_MIN_INTERVAL_MS)) {
        if (send_stream_frame(w, w->task_req_id, w->task_stream_id, 0, w->stream_buf) == 0) {
            w->task_stream_opened = 1;
            w->task_last_stream_at = now;
        }
    }
    return 0;
}

static void wecom_send_end(struct channel *ch) {
    struct wecom_channel *w = (struct wecom_channel *)ch->ctx;
    if (!w || w->stopped || w->task_stream_finished) return;
    w->task_mid_stream = 0;

    /* Flush accumulated content with finish=false so WeCom keeps the
     * streaming/typing indicator active across tool-call rounds. The final
     * finish=true frame is emitted once in wecom_unbind_turn(). */
    if (w->stream_buf && w->stream_len > 0) {
        uint64_t now = mg_millis();
        if (w->task_req_id[0] && now - w->task_started_at <= WECOM_STREAM_MAX_DURATION_MS) {
            if (send_stream_frame(w, w->task_req_id, w->task_stream_id, 0, w->stream_buf) == 0) {
                w->task_stream_opened = 1;
                w->task_last_stream_at = now;
            }
        }
        w->task_need_sep = 1;
    }
}

static int wecom_send(struct channel *ch, const char *text, int is_error) {
    (void)is_error;
    struct wecom_channel *w = (struct wecom_channel *)ch->ctx;
    if (!w || w->stopped || !text || !text[0]) return -1;

    if (w->ch.in_inbound && w->inbound_req_id[0]) {
        char sid[32];
        generate_id(w, "imm", sid, sizeof(sid));
        return send_stream_frame(w, w->inbound_req_id, sid, 1, text);
    }

    if (w->task_req_id[0] && !w->task_stream_finished) {
        uint64_t now = mg_millis();
        int rc = -1;
        if (now - w->task_started_at <= WECOM_STREAM_MAX_DURATION_MS) {
            rc = send_stream_frame(w, w->task_req_id, w->task_stream_id, 1, text);
        }
        if (rc != 0 && w->task_chat_id[0]) {
            rc = send_active_push(w, w->task_chat_id, w->task_chat_type, text);
        }
        w->task_stream_finished = 1;
        return rc;
    }

    const char *chat_id = w->task_chat_id[0]
                              ? w->task_chat_id
                              : (w->inbound_chat_id[0] ? w->inbound_chat_id : w->last_chat_id);
    unsigned int chat_type = w->task_chat_id[0]
                                 ? w->task_chat_type
                                 : (w->inbound_chat_id[0] ? w->inbound_chat_type : w->last_chat_type);
    if (chat_id && chat_id[0]) {
        if (!w->ch.in_inbound && w->task_chat_id[0]) {
            w->task_stream_finished = 1;
        }
        return send_active_push(w, chat_id, chat_type, text);
    }
    return -1;
}

static int wecom_is_running(const struct channel *ch) {
    const struct wecom_channel *w = (const struct wecom_channel *)ch->ctx;
    return w && w->connected && w->subscribed && !w->stopped;
}

static const struct channel_ops WECOM_OPS = {
    .name = "wecom",
    .start = wecom_start,
    .stop = wecom_stop,
    .send = wecom_send,
    .send_delta = wecom_send_delta,
    .send_end = wecom_send_end,
    .prompt = NULL,
    .bind_turn = wecom_bind_turn,
    .unbind_turn = wecom_unbind_turn,
    .destroy = wecom_destroy,
    .is_running = wecom_is_running,
};

struct channel *channel_create_wecom(struct mg_mgr *mgr, const struct claw_config *cfg) {
    if (!mgr || !cfg) return NULL;
    struct wecom_channel *w = (struct wecom_channel *)calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->mgr = mgr;
    w->cfg = cfg->wecom;
    w->ch.ops = &WECOM_OPS;
    w->ch.ctx = w;
    return &w->ch;
}
