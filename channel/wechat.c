#include "channel/wechat.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "utils/cJSON.h"
#include "utils/fs_util.h"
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
#define WECHAT_TYPING_CACHE_MAX 16
#define WECHAT_TYPING_CACHE_TTL_MS (30ULL * 60ULL * 1000ULL)
#define WECHAT_TYPING_REFRESH_MS 5000
#define WECHAT_TYPING_STATUS_START 1
#define WECHAT_TYPING_STATUS_CANCEL 2

#define WECHAT_MSG_TYPE_BOT 2
#define WECHAT_MSG_STATE_FINISH 2
#define WECHAT_ITEM_TYPE_TEXT 1
#define WECHAT_ITEM_TYPE_VOICE 3

struct wechat_send_job;

struct wechat_typing_entry {
    char user_id[256];
    char ticket[1024];
    uint64_t cached_at;
};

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
    struct wechat_typing_entry typing_cache[WECHAT_TYPING_CACHE_MAX];
    size_t typing_cache_count;
    size_t typing_cache_next;
    struct mg_timer *typing_timer;
    struct mg_connection *getconfig_conn;
    char getconfig_user_id[256];
    int typing_active;
    int typing_sent;
    struct wechat_send_job *send_jobs;
    size_t send_job_count;
    int poll_timeout_sec;
    int poll_in_flight;
    int consecutive_fails;
    int healthy;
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

static void encode_random_uin(char *dst, size_t dstlen) {
    uint32_t rnd = 0;
    mg_random(&rnd, sizeof(rnd));
    char num[16];
    int nlen = snprintf(num, sizeof(num), "%u", rnd);
    size_t blen = mg_base64_encode((const unsigned char *)num, (size_t)nlen, dst, dstlen);
    if (blen < dstlen) dst[blen] = '\0';
    else dst[dstlen - 1] = '\0';
}

static void build_headers(const struct wechat_channel *w, char *dst, size_t dstlen) {
    char uin_b64[32];
    encode_random_uin(uin_b64, sizeof(uin_b64));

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
    int fd = open(w->sync_buf_path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size >= 1024 * 1024) {
        close(fd);
        return;
    }
    size_t sz = (size_t)st.st_size;
    char *buf = (char *)malloc(sz + 1);
    if (!buf) {
        close(fd);
        return;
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
    if (off != sz || memchr(buf, '\0', sz) != NULL) {
        free(buf);
        return;
    }
    buf[sz] = '\0';
    free(w->get_updates_buf);
    w->get_updates_buf = buf;
}

int wechat_sync_buf_path(const char *state_dir, const char *account_id,
                         char *out, size_t out_cap) {
    if (!state_dir || !state_dir[0] || !out || out_cap == 0) return -1;
    int n;
    if (account_id && account_id[0]) {
        char hash[65];
        if (fs_sha256_hex(account_id, hash, sizeof(hash)) != 0) return -1;
        n = snprintf(out, out_cap, "%s/wechat_sync_buf_%s.txt", state_dir, hash);
    } else {
        n = snprintf(out, out_cap, "%s/wechat_sync_buf.txt", state_dir);
    }
    return (n < 0 || (size_t)n >= out_cap) ? -1 : 0;
}

static void save_sync_buf(const struct wechat_channel *w) {
    if (!w->sync_buf_path[0] || !w->get_updates_buf) return;
    char tmp[704];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp.XXXXXX", w->sync_buf_path);
    if (n < 0 || (size_t)n >= sizeof(tmp)) return;
    int fd = mkstemp(tmp);
    if (fd < 0) return;
    size_t len = strlen(w->get_updates_buf);
    size_t off = 0;
    int ok = 1;
    while (off < len) {
        ssize_t r = write(fd, w->get_updates_buf + off, len - off);
        if (r < 0) {
            if (errno == EINTR) continue;
            ok = 0;
            break;
        }
        if (r == 0) {
            ok = 0;
            break;
        }
        off += (size_t)r;
    }
    if (ok && fchmod(fd, 0644) != 0) ok = 0;
    if (ok && fsync(fd) != 0) ok = 0;
    if (close(fd) != 0) ok = 0;
    if (!ok || rename(tmp, w->sync_buf_path) != 0) {
        unlink(tmp);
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
        w->healthy = 0;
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

static int wechat_send(struct channel *ch, const char *text, int is_error);

static void handle_inbound_msg(struct wechat_channel *w, const cJSON *msg) {
    if (!cJSON_IsObject(msg) || w->stopped) return;
    const cJSON *mtype_j = cJSON_GetObjectItemCaseSensitive(msg, "message_type");
    if (json_int_or(mtype_j, 1) == WECHAT_MSG_TYPE_BOT) return;

    const cJSON *from = cJSON_GetObjectItemCaseSensitive(msg, "from_user_id");
    if (!cJSON_IsString(from) || !from->valuestring || !from->valuestring[0]) return;
    if (!valid_wechat_field(from->valuestring, sizeof(w->inbound_user_id))) {
        MG_ERROR(("wechat: invalid or overly long from_user_id; rejected"));
        return;
    }

    char *text = extract_message_text(msg);
    const cJSON *ct = cJSON_GetObjectItemCaseSensitive(msg, "context_token");
    w->inbound_context_token[0] = '\0';
    if (!cJSON_IsString(ct) || !valid_wechat_field(ct->valuestring, sizeof(w->inbound_context_token))) {
        if (text) {
            MG_ERROR(("wechat: message from %s has missing/invalid context_token; rejected", from->valuestring));
            free(text);
        }
        return;
    }
    snprintf(w->inbound_user_id, sizeof(w->inbound_user_id), "%s", from->valuestring);
    snprintf(w->inbound_context_token, sizeof(w->inbound_context_token), "%s", ct->valuestring);

    if (!text) {
        const cJSON *items = cJSON_GetObjectItemCaseSensitive(msg, "item_list");
        if (cJSON_IsArray(items) && cJSON_GetArraySize(items) > 0) {
            channel_set_inbound(&w->ch, w->inbound_user_id);
            (void)wechat_send(&w->ch, "暂不支持该消息类型，请发送文字消息。", 0);
            channel_clear_inbound(&w->ch);
        }
        return;
    }
    MG_DEBUG(("wechat: recv from=%s len=%zu", w->inbound_user_id, strlen(text)));

    channel_set_inbound(&w->ch, w->inbound_user_id);
    if (w->ch.cb.on_message) {
        w->ch.cb.on_message(&w->ch, text, w->ch.cb.ud);
    }
    channel_clear_inbound(&w->ch);
    free(text);
}

static const char *typing_cache_get(const struct wechat_channel *w, const char *user_id) {
    if (!w || !user_id || !user_id[0]) return NULL;
    uint64_t now = mg_millis();
    for (size_t i = 0; i < w->typing_cache_count; i++) {
        if (strcmp(w->typing_cache[i].user_id, user_id) == 0) {
            if (now >= w->typing_cache[i].cached_at &&
                now - w->typing_cache[i].cached_at > WECHAT_TYPING_CACHE_TTL_MS) {
                return NULL;
            }
            return w->typing_cache[i].ticket;
        }
    }
    return NULL;
}

static void typing_cache_put(struct wechat_channel *w, const char *user_id, const char *ticket) {
    if (!w || !user_id || !ticket) return;
    uint64_t now = mg_millis();
    for (size_t i = 0; i < w->typing_cache_count; i++) {
        if (strcmp(w->typing_cache[i].user_id, user_id) == 0) {
            snprintf(w->typing_cache[i].ticket, sizeof(w->typing_cache[i].ticket), "%s", ticket);
            w->typing_cache[i].cached_at = now;
            return;
        }
    }
    size_t idx = w->typing_cache_count < WECHAT_TYPING_CACHE_MAX
                     ? w->typing_cache_count++
                     : (w->typing_cache_next++ % WECHAT_TYPING_CACHE_MAX);
    snprintf(w->typing_cache[idx].user_id, sizeof(w->typing_cache[idx].user_id), "%s", user_id);
    snprintf(w->typing_cache[idx].ticket, sizeof(w->typing_cache[idx].ticket), "%s", ticket);
    w->typing_cache[idx].cached_at = now;
}

static void on_typing_noop(void *userdata, const struct http_response *resp) {
    (void)userdata;
    (void)resp;
}

static void send_typing_status(struct wechat_channel *w, const char *user_id,
                               const char *ticket, int status) {
    if (!w || w->stopped || !user_id || !user_id[0] || !ticket || !ticket[0]) return;

    cJSON *root = cJSON_CreateObject();
    if (!root) return;
    cJSON_AddStringToObject(root, "ilink_user_id", user_id);
    cJSON_AddStringToObject(root, "typing_ticket", ticket);
    cJSON_AddNumberToObject(root, "status", status);
    cJSON *bi = cJSON_AddObjectToObject(root, "base_info");
    cJSON_AddStringToObject(bi, "channel_version", WECHAT_CHANNEL_VERSION);
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) return;

    char url[512];
    char headers[1024];
    build_endpoint_url(w->cfg.base_url, "ilink/bot/sendtyping", url, sizeof(url));
    build_headers(w, headers, sizeof(headers));

    struct http_request req;
    memset(&req, 0, sizeof(req));
    req.method = "POST";
    req.url = url;
    req.headers = headers;
    req.body = body;
    req.body_len = strlen(body);
    req.timeout_sec = 10;
    req.max_response_bytes = 64 * 1024;

    if (http_request_async(w->mgr, &req, on_typing_noop, NULL) == 0 &&
        status == WECHAT_TYPING_STATUS_START) {
        w->typing_sent = 1;
        MG_DEBUG(("wechat: sent typing status=%d for %s", status, user_id));
    }
    free(body);
}

static void typing_timer_cb(void *arg) {
    struct wechat_channel *w = (struct wechat_channel *)arg;
    if (!w || w->stopped || !w->typing_active) return;
    const char *ticket = typing_cache_get(w, w->task_user_id);
    if (ticket) {
        send_typing_status(w, w->task_user_id, ticket, WECHAT_TYPING_STATUS_START);
    }
}

static void start_typing_timer(struct wechat_channel *w) {
    if (!w || w->stopped) return;
    if (w->typing_timer) {
        mg_timer_free(&w->mgr->timers, w->typing_timer);
        mg_free(w->typing_timer);
        w->typing_timer = NULL;
    }
    w->typing_timer = mg_timer_add(w->mgr, WECHAT_TYPING_REFRESH_MS, MG_TIMER_REPEAT,
                                   typing_timer_cb, w);
}

static void stop_typing_timer(struct wechat_channel *w) {
    if (!w || !w->typing_timer) return;
    mg_timer_free(&w->mgr->timers, w->typing_timer);
    mg_free(w->typing_timer);
    w->typing_timer = NULL;
}

static void on_getconfig_done(void *userdata, const struct http_response *resp) {
    struct wechat_channel *w = (struct wechat_channel *)userdata;
    if (!w) return;
    w->getconfig_conn = NULL;
    if (w->stopped) return;
    if (!resp || resp->error || resp->status < 200 || resp->status >= 300 ||
        !resp->body || resp->truncated) {
        MG_DEBUG(("wechat: getconfig failed: %s (status=%d)",
                  resp && resp->error ? resp->error : "http error",
                  resp ? resp->status : 0));
        return;
    }
    cJSON *root = cJSON_ParseWithLength(resp->body, resp->body_len);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return;
    }
    int ret = json_int_or(cJSON_GetObjectItemCaseSensitive(root, "ret"), 0);
    cJSON *tkt = cJSON_GetObjectItemCaseSensitive(root, "typing_ticket");
    if (ret == 0 && cJSON_IsString(tkt) && valid_wechat_field(tkt->valuestring, 1024) &&
        w->getconfig_user_id[0]) {
        typing_cache_put(w, w->getconfig_user_id, tkt->valuestring);
        if (w->typing_active && strcmp(w->task_user_id, w->getconfig_user_id) == 0) {
            send_typing_status(w, w->task_user_id, tkt->valuestring, WECHAT_TYPING_STATUS_START);
            start_typing_timer(w);
        }
    } else {
        MG_DEBUG(("wechat: getconfig returned no usable typing_ticket (ret=%d)", ret));
    }
    cJSON_Delete(root);
}

static void fetch_typing_ticket(struct wechat_channel *w) {
    if (!w || w->stopped || w->getconfig_conn || !w->task_user_id[0]) return;

    cJSON *root = cJSON_CreateObject();
    if (!root) return;
    cJSON_AddStringToObject(root, "ilink_user_id", w->task_user_id);
    if (w->task_context_token[0]) {
        cJSON_AddStringToObject(root, "context_token", w->task_context_token);
    }
    cJSON *bi = cJSON_AddObjectToObject(root, "base_info");
    cJSON_AddStringToObject(bi, "channel_version", WECHAT_CHANNEL_VERSION);
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) return;

    char url[512];
    char headers[1024];
    build_endpoint_url(w->cfg.base_url, "ilink/bot/getconfig", url, sizeof(url));
    build_headers(w, headers, sizeof(headers));

    struct http_request req;
    memset(&req, 0, sizeof(req));
    req.method = "POST";
    req.url = url;
    req.headers = headers;
    req.body = body;
    req.body_len = strlen(body);
    req.timeout_sec = 10;
    req.max_response_bytes = 64 * 1024;

    snprintf(w->getconfig_user_id, sizeof(w->getconfig_user_id), "%s", w->task_user_id);
    if (http_request_async_conn(w->mgr, &req, on_getconfig_done, w, &w->getconfig_conn) != 0) {
        w->getconfig_conn = NULL;
    }
    free(body);
}

static void wechat_bind_turn(struct channel *ch) {
    struct wechat_channel *w = (struct wechat_channel *)ch->ctx;
    if (!w) return;
    /* Fail closed: never reuse a previous turn's peer/context token. */
    int peer_matches = ch->inbound_peer && ch->inbound_peer[0] && w->inbound_user_id[0] &&
                       strcmp(ch->inbound_peer, w->inbound_user_id) == 0;
    if (!peer_matches || !w->inbound_context_token[0]) {
        w->task_user_id[0] = '\0';
        w->task_context_token[0] = '\0';
        w->typing_active = 0;
        w->typing_sent = 0;
        return;
    }
    snprintf(w->task_user_id, sizeof(w->task_user_id), "%s", w->inbound_user_id);
    snprintf(w->task_context_token, sizeof(w->task_context_token), "%s", w->inbound_context_token);
    w->typing_active = 1;
    w->typing_sent = 0;
    const char *ticket = typing_cache_get(w, w->task_user_id);
    if (ticket) {
        send_typing_status(w, w->task_user_id, ticket, WECHAT_TYPING_STATUS_START);
        start_typing_timer(w);
    } else {
        fetch_typing_ticket(w);
    }
}

static void wechat_unbind_turn(struct channel *ch) {
    struct wechat_channel *w = (struct wechat_channel *)ch->ctx;
    if (!w) return;
    stop_typing_timer(w);
    if (w->typing_active && w->typing_sent && !w->stopped && w->task_user_id[0]) {
        const char *ticket = typing_cache_get(w, w->task_user_id);
        if (ticket) {
            send_typing_status(w, w->task_user_id, ticket, WECHAT_TYPING_STATUS_CANCEL);
        }
    }
    w->typing_active = 0;
    w->typing_sent = 0;
    w->task_user_id[0] = '\0';
    w->task_context_token[0] = '\0';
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
    w->healthy = 1;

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
    w->healthy = 1;
    w->consecutive_fails = 0;
    load_sync_buf(w);
    start_getupdates(w);
    return 0;
}

static void wechat_stop(struct channel *ch) {
    struct wechat_channel *w = (struct wechat_channel *)ch->ctx;
    if (!w) return;
    w->stopped = 1;
    w->healthy = 0;
    if (w->poll_timer) {
        mg_timer_free(&w->mgr->timers, w->poll_timer);
        mg_free(w->poll_timer);
        w->poll_timer = NULL;
    }
    if (w->poll_conn) {
        http_client_abort(w->poll_conn);
        w->poll_conn = NULL;
    }
    w->poll_in_flight = 0;
    stop_typing_timer(w);
    if (w->getconfig_conn) {
        http_client_abort(w->getconfig_conn);
        w->getconfig_conn = NULL;
    }
    w->typing_active = 0;
    w->typing_sent = 0;
    struct wechat_send_job *job = w->send_jobs;
    while (job) {
        struct wechat_send_job *next = job->next;
        if (job->conn) {
            http_client_abort(job->conn);
            job->conn = NULL;
        }
        if (job->retry_timer) {
            mg_timer_free(&w->mgr->timers, job->retry_timer);
            mg_free(job->retry_timer);
            job->retry_timer = NULL;
        }
        free(job->body);
        free(job);
        job = next;
    }
    w->send_jobs = NULL;
    w->send_job_count = 0;
    w->started = 0;
}

static void wechat_destroy(struct channel *ch) {
    struct wechat_channel *w = (struct wechat_channel *)ch->ctx;
    if (!w) return;
    wechat_stop(ch);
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
    cJSON *item = items ? cJSON_CreateObject() : NULL;
    if (!items || !item) {
        cJSON_Delete(root);
        return -1;
    }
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
    MG_DEBUG(("wechat: send to=%s len=%zu", user_id, strlen(text)));
    start_send_job(job);
    return 0;
}

static int wechat_is_running(const struct channel *ch) {
    const struct wechat_channel *w = (const struct wechat_channel *)ch->ctx;
    return w && w->started && !w->stopped && w->healthy;
}

static const struct channel_ops s_wechat_ops = {
    .name = "wechat",
    .start = wechat_start,
    .stop = wechat_stop,
    .destroy = wechat_destroy,
    .send = wechat_send,
    .prompt = NULL,
    .bind_turn = wechat_bind_turn,
    .unbind_turn = wechat_unbind_turn,
    .is_running = wechat_is_running,
};

struct channel *channel_create_wechat(struct mg_mgr *mgr, const struct claw_config *cfg) {
    if (!mgr || !cfg || !cfg->wechat.base_url[0] || !config_valid_wechat_token(cfg->wechat.token)) return NULL;
    struct wechat_channel *w = (struct wechat_channel *)calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->mgr = mgr;
    w->cfg = cfg->wechat;
    w->poll_timeout_sec = cfg->wechat.poll_timeout_sec > 0 ? cfg->wechat.poll_timeout_sec : 35;
    const char *state_dir = cfg->sessions_dir[0] ? cfg->sessions_dir : cfg->workspace;
    if (state_dir[0]) {
        (void)fs_mkdir_p(state_dir);
        (void)wechat_sync_buf_path(state_dir, cfg->wechat.account_id[0] ? cfg->wechat.account_id : cfg->wechat.token,
                                  w->sync_buf_path, sizeof(w->sync_buf_path));
    }
    w->ch.ops = &s_wechat_ops;
    w->ch.ctx = w;
    return &w->ch;
}

#define WECHAT_LOGIN_BOT_TYPE "3"
#define WECHAT_LOGIN_POLL_TIMEOUT_SEC 40
#define WECHAT_LOGIN_MAX_REFRESHES 3
#define WECHAT_LOGIN_TOTAL_TIMEOUT_MS 300000ULL

struct login_http_state {
    int done;
    int status;
    char *body;
    size_t body_len;
    char *error;
};

static void on_login_http_done(void *ud, const struct http_response *resp) {
    struct login_http_state *st = (struct login_http_state *)ud;
    if (!st) return;
    st->done = 1;
    if (!resp) {
        st->error = strdup("http request failed");
        return;
    }
    st->status = resp->status;
    if (resp->error) {
        st->error = strdup(resp->error);
    } else if (resp->truncated) {
        st->error = strdup("response truncated");
    } else if (resp->body && resp->body_len > 0) {
        st->body = (char *)malloc(resp->body_len + 1);
        if (st->body) {
            memcpy(st->body, resp->body, resp->body_len);
            st->body[resp->body_len] = '\0';
            st->body_len = resp->body_len;
        }
    }
}

static void login_http_state_free(struct login_http_state *st) {
    free(st->body);
    free(st->error);
    memset(st, 0, sizeof(*st));
}

static int login_http_sync(struct mg_mgr *mgr, const struct http_request *req,
                           struct login_http_state *st, volatile sig_atomic_t *stop_flag) {
    memset(st, 0, sizeof(*st));
    struct mg_connection *conn = NULL;
    if (http_request_async_conn(mgr, req, on_login_http_done, st, &conn) != 0) {
        st->error = strdup("failed to start HTTP request");
        return -1;
    }
    int cancelled = 0;
    while (!st->done) {
        if (!cancelled && stop_flag && *stop_flag) {
            cancelled = 1;
            if (conn) conn->is_closing = 1;
        }
        mg_mgr_poll(mgr, cancelled ? 10 : 100);
    }
    if (cancelled) return -1;
    return (st->error || st->status < 200 || st->status >= 300) ? -1 : 0;
}

static void login_sleep_ms(struct mg_mgr *mgr, uint64_t ms, volatile sig_atomic_t *stop_flag) {
    uint64_t until = mg_millis() + ms;
    while (!(stop_flag && *stop_flag) && mg_millis() < until) {
        mg_mgr_poll(mgr, 100);
    }
}

static void build_login_post_headers(char *dst, size_t dstlen) {
    char uin_b64[32];
    encode_random_uin(uin_b64, sizeof(uin_b64));

    snprintf(dst, dstlen,
             "Content-Type: application/json\r\n"
             "iLink-App-Id: %s\r\n"
             "iLink-App-ClientVersion: %d\r\n"
             "AuthorizationType: ilink_bot_token\r\n"
             "X-WECHAT-UIN: %s\r\n",
             WECHAT_ILINK_APP_ID, WECHAT_CLIENT_VERSION, uin_b64);
}

static void build_login_poll_headers(char *dst, size_t dstlen) {
    snprintf(dst, dstlen,
             "iLink-App-Id: %s\r\n"
             "iLink-App-ClientVersion: %d\r\n",
             WECHAT_ILINK_APP_ID, WECHAT_CLIENT_VERSION);
}

static int url_encode(const char *src, char *dst, size_t dstlen) {
    static const char hex[] = "0123456789ABCDEF";
    size_t pos = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p; p++) {
        unsigned char c = *p;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            if (pos + 1 >= dstlen) return -1;
            dst[pos++] = (char)c;
        } else {
            if (pos + 3 >= dstlen) return -1;
            dst[pos++] = '%';
            dst[pos++] = hex[c >> 4];
            dst[pos++] = hex[c & 0x0F];
        }
    }
    dst[pos] = '\0';
    return 0;
}

static int host_eq_ci(const char *a, size_t alen, const char *b, size_t blen) {
    if (alen != blen) return 0;
    for (size_t i = 0; i < alen; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return 0;
    }
    return 1;
}

static int is_weixin_domain(const char *host, size_t len) {
    static const char suffix[] = ".weixin.qq.com";
    size_t slen = sizeof(suffix) - 1;
    if (host_eq_ci(host, len, "weixin.qq.com", 13)) return 1;
    if (len > slen && host_eq_ci(host + (len - slen), slen, suffix, slen)) return 1;
    return 0;
}

static int valid_redirect_host_for_origin(const char *orig_base, const char *host_port) {
    if (!orig_base || !host_port || !host_port[0] || strlen(host_port) >= 200) return 0;
    const char *colon = NULL;
    for (const unsigned char *p = (const unsigned char *)host_port; *p; p++) {
        if (*p == ':') {
            if (colon) return 0;
            colon = (const char *)p;
            continue;
        }
        if (!(isalnum(*p) || *p == '.' || *p == '-')) return 0;
    }
    size_t hlen = colon ? (size_t)(colon - host_port) : strlen(host_port);
    if (hlen == 0) return 0;
    if (colon) {
        const char *port = colon + 1;
        if (!port[0] || strlen(port) > 5) return 0;
        unsigned long pv = 0;
        for (const char *p = port; *p; p++) {
            if (!isdigit((unsigned char)*p)) return 0;
            pv = pv * 10 + (unsigned long)(*p - '0');
        }
        if (pv == 0 || pv > 65535) return 0;
    }
    struct mg_str orig_host = mg_url_host(orig_base);
    if (host_eq_ci(host_port, hlen, orig_host.buf, orig_host.len)) return 1;
    if (is_weixin_domain(host_port, hlen)) return 1;
    return 0;
}

static int valid_wechat_baseurl_for_origin(const char *orig_base, const char *cand) {
    if (!orig_base || !cand || !cand[0] || strlen(cand) >= 256) return 0;
    for (const unsigned char *p = (const unsigned char *)cand; *p; p++) {
        if (*p <= 0x20 || *p == 0x7F) return 0;
    }
    int orig_is_https = (strncmp(orig_base, "https://", 8) == 0);
    const char *rest = NULL;
    if (strncmp(cand, "https://", 8) == 0) rest = cand + 8;
    else if (!orig_is_https && strncmp(cand, "http://", 7) == 0) rest = cand + 7;
    else return 0;
    const char *end = rest;
    while (*end && *end != '/' && *end != '?' && *end != '#') {
        if (*end == '@') return 0;
        end++;
    }
    size_t alen = (size_t)(end - rest);
    if (alen == 0 || alen >= 200) return 0;
    char auth[200];
    memcpy(auth, rest, alen);
    auth[alen] = '\0';
    return valid_redirect_host_for_origin(orig_base, auth);
}

static int fetch_login_qrcode(struct mg_mgr *mgr, const char *base_url,
                              char *qrcode, size_t qlen,
                              char *qr_img, size_t ilen,
                              volatile sig_atomic_t *stop_flag) {
    char url[512];
    char headers[512];
    build_endpoint_url(base_url, "ilink/bot/get_bot_qrcode?bot_type=" WECHAT_LOGIN_BOT_TYPE,
                       url, sizeof(url));
    build_login_post_headers(headers, sizeof(headers));

    static const char body[] = "{\"local_token_list\":[]}";
    struct http_request req;
    memset(&req, 0, sizeof(req));
    req.method = "POST";
    req.url = url;
    req.headers = headers;
    req.body = body;
    req.body_len = sizeof(body) - 1;
    req.timeout_sec = 30;
    req.max_response_bytes = WECHAT_MAX_RESPONSE_BYTES;

    struct login_http_state st;
    if (login_http_sync(mgr, &req, &st, stop_flag) != 0) {
        fprintf(stderr, "iot-claw: wechat login: failed to fetch QR code: %s (status=%d)\n",
                st.error ? st.error : "http error", st.status);
        login_http_state_free(&st);
        return -1;
    }
    cJSON *root = st.body ? cJSON_ParseWithLength(st.body, st.body_len) : NULL;
    login_http_state_free(&st);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        fprintf(stderr, "iot-claw: wechat login: invalid QR code JSON response\n");
        return -1;
    }
    cJSON *qr_j = cJSON_GetObjectItemCaseSensitive(root, "qrcode");
    cJSON *img_j = cJSON_GetObjectItemCaseSensitive(root, "qrcode_img_content");
    if (!cJSON_IsString(qr_j) || !valid_wechat_field(qr_j->valuestring, qlen) ||
        !cJSON_IsString(img_j) || !valid_wechat_field(img_j->valuestring, ilen)) {
        cJSON_Delete(root);
        fprintf(stderr, "iot-claw: wechat login: missing or invalid qrcode fields in response\n");
        return -1;
    }
    snprintf(qrcode, qlen, "%s", qr_j->valuestring);
    snprintf(qr_img, ilen, "%s", img_j->valuestring);
    cJSON_Delete(root);
    return 0;
}

int wechat_qr_login(const char *base_url, volatile sig_atomic_t *stop_flag,
                    struct wechat_login_result *out) {
    if (out) memset(out, 0, sizeof(*out));
    const char *orig_base = (base_url && base_url[0]) ? base_url : "https://ilinkai.weixin.qq.com";
    const char *scheme = (strncmp(orig_base, "http://", 7) == 0) ? "http://" : "https://";

    struct mg_mgr mgr;
    struct http_dns_state dns;
    mg_mgr_init(&mgr);
    http_client_init_dns(&mgr, &dns);

    char poll_base[256];
    snprintf(poll_base, sizeof(poll_base), "%s", orig_base);
    char qrcode[512];
    char qr_img[1024];
    char verify_code[64];
    verify_code[0] = '\0';

    int refreshes = 0;
    int need_qr = 1;
    int rc = -1;
    char last_status[64] = "";
    uint64_t deadline = mg_millis() + WECHAT_LOGIN_TOTAL_TIMEOUT_MS;

    while (!(stop_flag && *stop_flag) && mg_millis() < deadline) {
        if (need_qr) {
            if (refreshes > WECHAT_LOGIN_MAX_REFRESHES) {
                fprintf(stderr, "iot-claw: wechat login: exceeded max QR code refreshes\n");
                break;
            }
            if (fetch_login_qrcode(&mgr, orig_base, qrcode, sizeof(qrcode),
                                   qr_img, sizeof(qr_img), stop_flag) != 0) {
                break;
            }
            snprintf(poll_base, sizeof(poll_base), "%s", orig_base);
            verify_code[0] = '\0';
            last_status[0] = '\0';
            need_qr = 0;
            refreshes++;

            printf("Scan the QR code with WeChat to bind the bot:\n");
            printf("QR content: %s\n", qr_img);
            if (!strchr(qr_img, '\'')) {
                printf("Tip: render in terminal with: qrencode -t ANSIUTF8 '%s'\n", qr_img);
            }
            printf("Waiting for scan...\n");
            fflush(stdout);
        }

        char enc_qr[1536];
        if (url_encode(qrcode, enc_qr, sizeof(enc_qr)) != 0) {
            fprintf(stderr, "iot-claw: wechat login: qrcode too long to encode\n");
            break;
        }
        char endpoint[2048];
        if (verify_code[0]) {
            char enc_vc[256];
            if (url_encode(verify_code, enc_vc, sizeof(enc_vc)) != 0) {
                verify_code[0] = '\0';
                continue;
            }
            snprintf(endpoint, sizeof(endpoint),
                     "ilink/bot/get_qrcode_status?qrcode=%s&verify_code=%s", enc_qr, enc_vc);
        } else {
            snprintf(endpoint, sizeof(endpoint), "ilink/bot/get_qrcode_status?qrcode=%s", enc_qr);
        }

        char url[2560];
        char headers[256];
        build_endpoint_url(poll_base, endpoint, url, sizeof(url));
        build_login_poll_headers(headers, sizeof(headers));

        struct http_request req;
        memset(&req, 0, sizeof(req));
        req.method = "GET";
        req.url = url;
        req.headers = headers;
        req.timeout_sec = WECHAT_LOGIN_POLL_TIMEOUT_SEC;
        req.max_response_bytes = WECHAT_MAX_RESPONSE_BYTES;

        struct login_http_state st;
        if (login_http_sync(&mgr, &req, &st, stop_flag) != 0) {
            login_http_state_free(&st);
            login_sleep_ms(&mgr, 1500, stop_flag);
            continue;
        }

        cJSON *root = st.body ? cJSON_ParseWithLength(st.body, st.body_len) : NULL;
        login_http_state_free(&st);
        if (!cJSON_IsObject(root)) {
            cJSON_Delete(root);
            login_sleep_ms(&mgr, 1500, stop_flag);
            continue;
        }

        cJSON *status_j = cJSON_GetObjectItemCaseSensitive(root, "status");
        const char *status = (cJSON_IsString(status_j) && status_j->valuestring)
                                 ? status_j->valuestring
                                 : "wait";

        if (strcmp(status, "confirmed") == 0) {
            cJSON *tok = cJSON_GetObjectItemCaseSensitive(root, "bot_token");
            cJSON *bu = cJSON_GetObjectItemCaseSensitive(root, "baseurl");
            cJSON *bid = cJSON_GetObjectItemCaseSensitive(root, "ilink_bot_id");
            cJSON *uid = cJSON_GetObjectItemCaseSensitive(root, "ilink_user_id");
            if (!cJSON_IsString(tok) || !config_valid_wechat_token(tok->valuestring)) {
                fprintf(stderr, "iot-claw: wechat login: confirmed with missing/invalid bot_token\n");
                cJSON_Delete(root);
                break;
            }
            int valid_bu = cJSON_IsString(bu) && valid_wechat_baseurl_for_origin(orig_base, bu->valuestring);
            const char *res_base = valid_bu ? bu->valuestring : orig_base;
            char account_id[sizeof(((struct wechat_login_result *)0)->account_id)];
            account_id[0] = '\0';
            if (cJSON_IsString(bid) && valid_wechat_field(bid->valuestring, sizeof(account_id))) {
                snprintf(account_id, sizeof(account_id), "%s", bid->valuestring);
            } else if (cJSON_IsString(uid) && valid_wechat_field(uid->valuestring, sizeof(account_id))) {
                snprintf(account_id, sizeof(account_id), "%s", uid->valuestring);
            }
            if (!account_id[0]) {
                fprintf(stderr, "iot-claw: wechat login: confirmed with missing/invalid account id\n");
                cJSON_Delete(root);
                break;
            }
            if (out) {
                snprintf(out->token, sizeof(out->token), "%s", tok->valuestring);
                snprintf(out->base_url, sizeof(out->base_url), "%s", res_base);
                snprintf(out->account_id, sizeof(out->account_id), "%s", account_id);
            }
            printf("\nWeChat login confirmed!\n");
            printf("bot_token: %s\n", tok->valuestring);
            printf("base_url: %s\n", res_base);
            if (cJSON_IsString(bid) && valid_wechat_field(bid->valuestring, 256)) {
                printf("ilink_bot_id: %s\n", bid->valuestring);
            }
            if (cJSON_IsString(uid) && valid_wechat_field(uid->valuestring, 256)) {
                printf("ilink_user_id: %s\n", uid->valuestring);
            }
            if (!strchr(tok->valuestring, '\'')) {
                printf("\nExport the token and enable wechat in config.json:\n");
                printf("  export IOT_CLAW_WECHAT_TOKEN='%s'\n", tok->valuestring);
            }
            fflush(stdout);
            cJSON_Delete(root);
            rc = 0;
            break;
        } else if (strcmp(status, "scaned_but_redirect") == 0) {
            cJSON *rh = cJSON_GetObjectItemCaseSensitive(root, "redirect_host");
            if (cJSON_IsString(rh) && valid_redirect_host_for_origin(orig_base, rh->valuestring)) {
                snprintf(poll_base, sizeof(poll_base), "%s%s", scheme, rh->valuestring);
            }
        } else if (strstr(status, "need_verifycode") != NULL) {
            printf("Enter verification code shown on phone: ");
            fflush(stdout);
            if (!fgets(verify_code, sizeof(verify_code), stdin)) {
                cJSON_Delete(root);
                break;
            }
            if (!strchr(verify_code, '\n')) {
                int ch;
                while ((ch = fgetc(stdin)) != '\n' && ch != EOF) {
                }
            }
            size_t vlen = strlen(verify_code);
            while (vlen > 0 && isspace((unsigned char)verify_code[vlen - 1])) {
                verify_code[--vlen] = '\0';
            }
        } else if (strcmp(status, "scaned") == 0) {
            verify_code[0] = '\0';
            if (strcmp(last_status, "scaned") != 0) {
                printf("QR code scanned; please confirm on your phone...\n");
                fflush(stdout);
            }
        } else if (strcmp(status, "verify_code_blocked") == 0) {
            printf("Too many wrong verification codes; refreshing QR code...\n");
            fflush(stdout);
            need_qr = 1;
        } else if (strcmp(status, "expired") == 0) {
            printf("QR code expired; refreshing...\n");
            fflush(stdout);
            need_qr = 1;
        }

        snprintf(last_status, sizeof(last_status), "%s", status);
        cJSON_Delete(root);
    }

    mg_mgr_free(&mgr);
    return rc;
}

struct wechat_qr_session {
    struct mg_mgr *mgr;
    char orig_base[256];
    char poll_base[256];
    char scheme[16];
    char qrcode[512];
    struct mg_connection *http_conn;
    struct mg_timer *retry_timer;
    uint64_t deadline;
    wechat_qr_ready_fn on_ready;
    wechat_qr_confirmed_fn on_confirmed;
    void *ud;
};

static void start_async_qr_poll(struct wechat_qr_session *sess);

static void on_async_qr_retry_timer(void *arg) {
    struct wechat_qr_session *sess = (struct wechat_qr_session *)arg;
    if (!sess) return;
    sess->retry_timer = NULL;
    if (mg_millis() >= sess->deadline) {
        MG_INFO(("wechat: async QR login timed out"));
        wechat_qr_confirmed_fn cb = sess->on_confirmed;
        void *ud = sess->ud;
        if (cb) cb(ud, NULL);
        return;
    }
    start_async_qr_poll(sess);
}

static void schedule_async_qr_poll(struct wechat_qr_session *sess, uint64_t delay_ms) {
    if (!sess || !sess->mgr) return;
    if (sess->retry_timer) {
        mg_timer_free(&sess->mgr->timers, sess->retry_timer);
        mg_free(sess->retry_timer);
        sess->retry_timer = NULL;
    }
    if (mg_millis() >= sess->deadline) {
        MG_INFO(("wechat: async QR login timed out"));
        wechat_qr_confirmed_fn cb = sess->on_confirmed;
        void *ud = sess->ud;
        if (cb) cb(ud, NULL);
        return;
    }
    sess->retry_timer = mg_timer_add(sess->mgr, delay_ms, MG_TIMER_ONCE,
                                     on_async_qr_retry_timer, sess);
}

static void on_async_qr_poll_done(void *userdata, const struct http_response *resp) {
    struct wechat_qr_session *sess = (struct wechat_qr_session *)userdata;
    if (!sess) return;
    sess->http_conn = NULL;

    if (!resp || resp->error || resp->status < 200 || resp->status >= 300 || !resp->body) {
        schedule_async_qr_poll(sess, 1500);
        return;
    }
    cJSON *root = cJSON_ParseWithLength(resp->body, resp->body_len);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        schedule_async_qr_poll(sess, 1500);
        return;
    }

    cJSON *status_j = cJSON_GetObjectItemCaseSensitive(root, "status");
    const char *status = (cJSON_IsString(status_j) && status_j->valuestring)
                             ? status_j->valuestring
                             : "wait";

    if (strcmp(status, "confirmed") == 0) {
        cJSON *tok = cJSON_GetObjectItemCaseSensitive(root, "bot_token");
        cJSON *bu = cJSON_GetObjectItemCaseSensitive(root, "baseurl");
        cJSON *bid = cJSON_GetObjectItemCaseSensitive(root, "ilink_bot_id");
        cJSON *uid = cJSON_GetObjectItemCaseSensitive(root, "ilink_user_id");
        if (!cJSON_IsString(tok) || !config_valid_wechat_token(tok->valuestring)) {
            MG_ERROR(("wechat: async QR confirmed with invalid bot_token"));
            cJSON_Delete(root);
            wechat_qr_confirmed_fn cb = sess->on_confirmed;
            void *ud = sess->ud;
            if (cb) cb(ud, NULL);
            return;
        }
        int valid_bu = cJSON_IsString(bu) &&
                       valid_wechat_baseurl_for_origin(sess->orig_base, bu->valuestring);
        struct wechat_login_result res;
        memset(&res, 0, sizeof(res));
        if (cJSON_IsString(bid) && valid_wechat_field(bid->valuestring, sizeof(res.account_id))) {
            snprintf(res.account_id, sizeof(res.account_id), "%s", bid->valuestring);
        } else if (cJSON_IsString(uid) && valid_wechat_field(uid->valuestring, sizeof(res.account_id))) {
            snprintf(res.account_id, sizeof(res.account_id), "%s", uid->valuestring);
        }
        if (!res.account_id[0]) {
            MG_ERROR(("wechat: async QR confirmed with missing/invalid account id"));
            cJSON_Delete(root);
            wechat_qr_confirmed_fn cb = sess->on_confirmed;
            void *ud = sess->ud;
            if (cb) cb(ud, NULL);
            return;
        }
        snprintf(res.token, sizeof(res.token), "%s", tok->valuestring);
        snprintf(res.base_url, sizeof(res.base_url), "%s", valid_bu ? bu->valuestring : sess->orig_base);
        cJSON_Delete(root);
        wechat_qr_confirmed_fn cb = sess->on_confirmed;
        void *ud = sess->ud;
        if (cb) cb(ud, &res);
        return;
    }

    if (strcmp(status, "expired") == 0) {
        MG_INFO(("wechat: async QR code expired"));
        cJSON_Delete(root);
        wechat_qr_confirmed_fn cb = sess->on_confirmed;
        void *ud = sess->ud;
        if (cb) cb(ud, NULL);
        return;
    }

    uint64_t next_delay = 200;
    if (strcmp(status, "need_verifycode") == 0) {
        next_delay = 2000;
    } else if (strcmp(status, "scaned_but_redirect") == 0) {
        cJSON *rh = cJSON_GetObjectItemCaseSensitive(root, "redirect_host");
        if (cJSON_IsString(rh) && valid_redirect_host_for_origin(sess->orig_base, rh->valuestring)) {
            snprintf(sess->poll_base, sizeof(sess->poll_base), "%s%s", sess->scheme, rh->valuestring);
        }
    }
    cJSON_Delete(root);
    schedule_async_qr_poll(sess, next_delay);
}

static void start_async_qr_poll(struct wechat_qr_session *sess) {
    if (!sess || !sess->mgr) return;
    if (mg_millis() >= sess->deadline) {
        MG_INFO(("wechat: async QR login timed out"));
        wechat_qr_confirmed_fn cb = sess->on_confirmed;
        void *ud = sess->ud;
        if (cb) cb(ud, NULL);
        return;
    }

    char enc_qr[1536];
    if (url_encode(sess->qrcode, enc_qr, sizeof(enc_qr)) != 0) return;
    char endpoint[2048];
    snprintf(endpoint, sizeof(endpoint), "ilink/bot/get_qrcode_status?qrcode=%s", enc_qr);

    char url[2560];
    char headers[256];
    build_endpoint_url(sess->poll_base, endpoint, url, sizeof(url));
    build_login_poll_headers(headers, sizeof(headers));

    struct http_request req;
    memset(&req, 0, sizeof(req));
    req.method = "GET";
    req.url = url;
    req.headers = headers;
    req.timeout_sec = WECHAT_LOGIN_POLL_TIMEOUT_SEC;
    req.max_response_bytes = WECHAT_MAX_RESPONSE_BYTES;

    if (http_request_async_conn(sess->mgr, &req, on_async_qr_poll_done, sess, &sess->http_conn) != 0) {
        sess->http_conn = NULL;
        schedule_async_qr_poll(sess, 1500);
    }
}

static void on_async_qr_fetch_done(void *userdata, const struct http_response *resp) {
    struct wechat_qr_session *sess = (struct wechat_qr_session *)userdata;
    if (!sess) return;
    sess->http_conn = NULL;

    wechat_qr_ready_fn ready_cb = sess->on_ready;
    void *ud = sess->ud;

    if (!resp || resp->error || resp->status < 200 || resp->status >= 300 || !resp->body) {
        if (ready_cb) {
            ready_cb(ud, 0, NULL, NULL,
                     (resp && resp->error) ? resp->error : "failed to fetch WeChat QR code");
        }
        return;
    }

    cJSON *root = cJSON_ParseWithLength(resp->body, resp->body_len);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        if (ready_cb) ready_cb(ud, 0, NULL, NULL, "invalid QR code JSON response");
        return;
    }
    cJSON *qr_j = cJSON_GetObjectItemCaseSensitive(root, "qrcode");
    cJSON *img_j = cJSON_GetObjectItemCaseSensitive(root, "qrcode_img_content");
    if (!cJSON_IsString(qr_j) || !valid_wechat_field(qr_j->valuestring, sizeof(sess->qrcode)) ||
        !cJSON_IsString(img_j) || !valid_wechat_field(img_j->valuestring, 1024)) {
        cJSON_Delete(root);
        if (ready_cb) ready_cb(ud, 0, NULL, NULL, "missing or invalid qrcode fields in response");
        return;
    }
    char qr_copy[512];
    char url_copy[1024];
    snprintf(sess->qrcode, sizeof(sess->qrcode), "%s", qr_j->valuestring);
    snprintf(qr_copy, sizeof(qr_copy), "%s", qr_j->valuestring);
    snprintf(url_copy, sizeof(url_copy), "%s", img_j->valuestring);
    cJSON_Delete(root);

    schedule_async_qr_poll(sess, 100);
    if (ready_cb) ready_cb(ud, 1, qr_copy, url_copy, NULL);
}

struct wechat_qr_session *wechat_qr_async_start(struct mg_mgr *mgr, const char *base_url,
                                                wechat_qr_ready_fn on_ready,
                                                wechat_qr_confirmed_fn on_confirmed,
                                                void *ud) {
    if (!mgr) return NULL;
    struct wechat_qr_session *sess = (struct wechat_qr_session *)calloc(1, sizeof(*sess));
    if (!sess) return NULL;
    sess->mgr = mgr;
    const char *orig = (base_url && base_url[0]) ? base_url : "https://ilinkai.weixin.qq.com";
    snprintf(sess->orig_base, sizeof(sess->orig_base), "%s", orig);
    snprintf(sess->poll_base, sizeof(sess->poll_base), "%s", orig);
    snprintf(sess->scheme, sizeof(sess->scheme), "%s",
             (strncmp(orig, "http://", 7) == 0) ? "http://" : "https://");
    sess->deadline = mg_millis() + WECHAT_LOGIN_TOTAL_TIMEOUT_MS;
    sess->on_ready = on_ready;
    sess->on_confirmed = on_confirmed;
    sess->ud = ud;

    char url[512];
    char headers[512];
    build_endpoint_url(sess->orig_base, "ilink/bot/get_bot_qrcode?bot_type=" WECHAT_LOGIN_BOT_TYPE,
                       url, sizeof(url));
    build_login_post_headers(headers, sizeof(headers));

    static const char body[] = "{\"local_token_list\":[]}";
    struct http_request req;
    memset(&req, 0, sizeof(req));
    req.method = "POST";
    req.url = url;
    req.headers = headers;
    req.body = body;
    req.body_len = sizeof(body) - 1;
    req.timeout_sec = 30;
    req.max_response_bytes = WECHAT_MAX_RESPONSE_BYTES;

    if (http_request_async_conn(mgr, &req, on_async_qr_fetch_done, sess, &sess->http_conn) != 0) {
        free(sess);
        return NULL;
    }
    return sess;
}

void wechat_qr_async_cancel(struct wechat_qr_session *sess) {
    if (!sess) return;
    if (sess->http_conn) {
        http_client_abort(sess->http_conn);
        sess->http_conn = NULL;
    }
    if (sess->retry_timer && sess->mgr) {
        mg_timer_free(&sess->mgr->timers, sess->retry_timer);
        mg_free(sess->retry_timer);
        sess->retry_timer = NULL;
    }
    free(sess);
}
