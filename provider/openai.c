#include "provider/openai.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "secret.h"
#include "utils/http_client.h"

#define OPENAI_MAX_RESPONSE_BYTES (4 * 1024 * 1024)
#define OPENAI_MAX_STREAM_TOOL_CALLS 64
#define OPENAI_MAX_RETRIES 2

struct provider_call;

struct openai_provider {
    struct provider base;
    struct mg_mgr *mgr;
    char *chat_url;
    char *api_key;
    char *model;
    int timeout_sec;
    int available;
    struct provider_call *calls;
};

struct stream_tool_call {
    int used;
    char *id;
    char *name;
    char *args;
    size_t args_len;
    size_t args_cap;
};

struct provider_call {
    struct openai_provider *p;
    struct provider_call *next;
    struct mg_connection *conn;
    struct mg_timer *retry_timer;
    char *req_body;
    size_t req_body_len;
    char *req_headers;
    char *chat_url;
    char *api_key;
    char model[sizeof(((struct claw_config *)0)->model)];
    int retries;
    int cancelled;
    provider_delta_fn on_delta;
    provider_done_fn done;
    void *userdata;

    char *line_buf;
    size_t line_len;
    size_t line_cap;

    char *content_buf;
    size_t content_len;
    size_t content_cap;

    struct stream_tool_call *tool_calls;
    size_t tool_call_cap;
    int got_sse;
    int saw_done;
    int saw_finish_reason;
};

static char *error_dup(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return strdup(buf);
}

static int buf_append(char **buf, size_t *len, size_t *cap, const char *src, size_t n) {
    if (n == 0) return 0;
    size_t need = *len + n + 1;
    if (need > *cap) {
        size_t ncap = *cap ? *cap * 2 : 256;
        while (ncap < need) ncap *= 2;
        char *grown = (char *)realloc(*buf, ncap);
        if (!grown) return -1;
        *buf = grown;
        *cap = ncap;
    }
    memcpy(*buf + *len, src, n);
    *len += n;
    (*buf)[*len] = '\0';
    return 0;
}

static void provider_call_free(struct provider_call *pc) {
    if (!pc) return;
    if (pc->retry_timer && pc->p && pc->p->mgr) {
        int found = 0;
        for (struct mg_timer *t = pc->p->mgr->timers; t; t = t->next) {
            if (t == pc->retry_timer) {
                found = 1;
                break;
            }
        }
        if (found) {
            mg_timer_free(&pc->p->mgr->timers, pc->retry_timer);
            mg_free(pc->retry_timer);
        }
        pc->retry_timer = NULL;
    }
    free(pc->req_body);
    free(pc->req_headers);
    free(pc->chat_url);
    free(pc->api_key);
    free(pc->line_buf);
    free(pc->content_buf);
    for (size_t i = 0; i < pc->tool_call_cap; i++) {
        free(pc->tool_calls[i].id);
        free(pc->tool_calls[i].name);
        free(pc->tool_calls[i].args);
    }
    free(pc->tool_calls);
    free(pc);
}

char *openai_chat_url(const char *api_base) {
    if (!api_base || !api_base[0]) return NULL;
    size_t len = strlen(api_base);
    while (len > 0 && api_base[len - 1] == '/') len--;
    if (len == 0) return NULL;
    static const char *suffix = "/chat/completions";
    size_t slen = strlen(suffix);
    if (len >= slen && strncmp(api_base + len - slen, suffix, slen) == 0) {
        char *out = (char *)malloc(len + 1);
        if (!out) return NULL;
        memcpy(out, api_base, len);
        out[len] = '\0';
        return out;
    }
    char *out = (char *)malloc(len + slen + 1);
    if (!out) return NULL;
    memcpy(out, api_base, len);
    memcpy(out + len, suffix, slen + 1);
    return out;
}

cJSON *openai_build_request(const char *model, const cJSON *messages, const cJSON *tools) {
    if (!model || !messages) return NULL;
    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;
    cJSON_AddStringToObject(root, "model", model);
    cJSON *msgs = cJSON_Duplicate(messages, 1);
    if (!msgs || !cJSON_AddItemToObject(root, "messages", msgs)) {
        cJSON_Delete(msgs);
        cJSON_Delete(root);
        return NULL;
    }
    if (tools && cJSON_IsArray(tools) && cJSON_GetArraySize(tools) > 0) {
        cJSON *t = cJSON_Duplicate(tools, 1);
        if (!t || !cJSON_AddItemToObject(root, "tools", t)) {
            cJSON_Delete(t);
            cJSON_Delete(root);
            return NULL;
        }
        cJSON_AddStringToObject(root, "tool_choice", "auto");
    }
    return root;
}

struct provider_result openai_parse_response(int http_status, const char *body, size_t body_len) {
    struct provider_result res;
    memset(&res, 0, sizeof(res));
    if (http_status < 200 || http_status >= 300) {
        size_t snippet_len = body_len < 300 ? body_len : 300;
        char snippet[301];
        if (body && snippet_len > 0) memcpy(snippet, body, snippet_len);
        else snippet_len = 0;
        snippet[snippet_len] = '\0';
        res.error = error_dup("HTTP %d: %s", http_status, snippet);
        return res;
    }
    if (!body) {
        res.error = strdup("invalid JSON response");
        return res;
    }
    cJSON *root = cJSON_ParseWithLength(body, body_len);
    if (!root) {
        res.error = strdup("invalid JSON response");
        return res;
    }
    cJSON *choices = cJSON_GetObjectItemCaseSensitive(root, "choices");
    cJSON *choice0 = cJSON_IsArray(choices) ? cJSON_GetArrayItem(choices, 0) : NULL;
    cJSON *message = choice0 ? cJSON_GetObjectItemCaseSensitive(choice0, "message") : NULL;
    if (!cJSON_IsObject(message)) {
        cJSON_Delete(root);
        res.error = strdup("missing assistant message");
        return res;
    }
    res.message = cJSON_Duplicate(message, 1);
    cJSON_Delete(root);
    if (!res.message) {
        res.error = strdup("out of memory");
        return res;
    }
    cJSON *role = cJSON_GetObjectItemCaseSensitive(res.message, "role");
    if (!cJSON_IsString(role)) {
        cJSON_DeleteItemFromObjectCaseSensitive(res.message, "role");
        cJSON_AddStringToObject(res.message, "role", "assistant");
    }
    return res;
}

static struct stream_tool_call *ensure_tool_slot(struct provider_call *pc, size_t idx) {
    if (idx >= OPENAI_MAX_STREAM_TOOL_CALLS) return NULL;
    if (idx >= pc->tool_call_cap) {
        size_t ncap = idx + 1;
        struct stream_tool_call *grown = (struct stream_tool_call *)realloc(
            pc->tool_calls, ncap * sizeof(*pc->tool_calls));
        if (!grown) return NULL;
        memset(grown + pc->tool_call_cap, 0, (ncap - pc->tool_call_cap) * sizeof(*grown));
        pc->tool_calls = grown;
        pc->tool_call_cap = ncap;
    }
    pc->tool_calls[idx].used = 1;
    return &pc->tool_calls[idx];
}

static void handle_sse_tool_calls(struct provider_call *pc, const cJSON *tcs) {
    const cJSON *tc = NULL;
    cJSON_ArrayForEach(tc, tcs) {
        if (!cJSON_IsObject(tc)) continue;
        const cJSON *idx_j = cJSON_GetObjectItemCaseSensitive(tc, "index");
        size_t idx = 0;
        if (cJSON_IsNumber(idx_j)) {
            double d = cJSON_GetNumberValue(idx_j);
            if (!(d >= 0.0 && d < (double)OPENAI_MAX_STREAM_TOOL_CALLS)) continue;
            idx = (size_t)d;
        }
        struct stream_tool_call *slot = ensure_tool_slot(pc, idx);
        if (!slot) continue;

        const cJSON *id = cJSON_GetObjectItemCaseSensitive(tc, "id");
        if (cJSON_IsString(id) && id->valuestring && id->valuestring[0]) {
            free(slot->id);
            slot->id = strdup(id->valuestring);
        }
        const cJSON *fn = cJSON_GetObjectItemCaseSensitive(tc, "function");
        if (cJSON_IsObject(fn)) {
            const cJSON *name = cJSON_GetObjectItemCaseSensitive(fn, "name");
            if (cJSON_IsString(name) && name->valuestring && name->valuestring[0]) {
                size_t cur = slot->name ? strlen(slot->name) : 0;
                size_t add = strlen(name->valuestring);
                char *grown = (char *)realloc(slot->name, cur + add + 1);
                if (grown) {
                    memcpy(grown + cur, name->valuestring, add + 1);
                    slot->name = grown;
                }
            }
            const cJSON *args = cJSON_GetObjectItemCaseSensitive(fn, "arguments");
            if (cJSON_IsString(args) && args->valuestring && args->valuestring[0]) {
                (void)buf_append(&slot->args, &slot->args_len, &slot->args_cap,
                                 args->valuestring, strlen(args->valuestring));
            }
        }
    }
}

static void process_sse_line(struct provider_call *pc, const char *line, size_t len) {
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) len--;
    if (len < 5 || strncmp(line, "data:", 5) != 0) return;

    const char *p = line + 5;
    size_t plen = len - 5;
    while (plen > 0 && *p == ' ') {
        p++;
        plen--;
    }
    if (plen == 0) return;
    pc->got_sse = 1;
    if (plen == 6 && strncmp(p, "[DONE]", 6) == 0) {
        pc->saw_done = 1;
        return;
    }

    cJSON *root = cJSON_ParseWithLength(p, plen);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return;
    }
    cJSON *choices = cJSON_GetObjectItemCaseSensitive(root, "choices");
    cJSON *choice0 = cJSON_IsArray(choices) ? cJSON_GetArrayItem(choices, 0) : NULL;
    cJSON *finish = choice0 ? cJSON_GetObjectItemCaseSensitive(choice0, "finish_reason") : NULL;
    if (finish && !cJSON_IsNull(finish)) pc->saw_finish_reason = 1;
    cJSON *delta = choice0 ? cJSON_GetObjectItemCaseSensitive(choice0, "delta") : NULL;
    if (cJSON_IsObject(delta)) {
        cJSON *content = cJSON_GetObjectItemCaseSensitive(delta, "content");
        cJSON *tcs = cJSON_GetObjectItemCaseSensitive(delta, "tool_calls");
        int has_content = cJSON_IsString(content) && content->valuestring &&
                          content->valuestring[0] != '\0';
        int has_calls = cJSON_IsArray(tcs) && cJSON_GetArraySize(tcs) > 0;
        if ((has_content || has_calls) && pc->conn && pc->p) {
            http_client_extend_timeout(pc->conn, pc->p->timeout_sec);
        }
        if (has_content) {
            size_t clen = strlen(content->valuestring);
            (void)buf_append(&pc->content_buf, &pc->content_len, &pc->content_cap,
                             content->valuestring, clen);
            if (pc->on_delta) pc->on_delta(pc->userdata, content->valuestring, clen);
        }
        if (has_calls) {
            handle_sse_tool_calls(pc, tcs);
        }
    }
    cJSON_Delete(root);
}

static void on_http_chunk(void *userdata, const char *data, size_t len) {
    struct provider_call *pc = (struct provider_call *)userdata;
    if (!pc || !data || len == 0) return;

    const char *p = data;
    size_t rem = len;
    while (rem > 0) {
        const char *nl = (const char *)memchr(p, '\n', rem);
        if (!nl) {
            (void)buf_append(&pc->line_buf, &pc->line_len, &pc->line_cap, p, rem);
            break;
        }
        size_t part = (size_t)(nl - p);
        if (pc->line_len > 0) {
            if (buf_append(&pc->line_buf, &pc->line_len, &pc->line_cap, p, part) == 0) {
                process_sse_line(pc, pc->line_buf, pc->line_len);
            }
            pc->line_len = 0;
        } else {
            process_sse_line(pc, p, part);
        }
        p = nl + 1;
        rem -= part + 1;
    }
}

static struct provider_result build_stream_result(struct provider_call *pc) {
    struct provider_result res;
    memset(&res, 0, sizeof(res));

    if (pc->line_len > 0) {
        process_sse_line(pc, pc->line_buf, pc->line_len);
        pc->line_len = 0;
    }

    int has_tools = 0;
    for (size_t i = 0; i < pc->tool_call_cap; i++) {
        if (pc->tool_calls[i].used) {
            has_tools = 1;
            break;
        }
    }
    if (!pc->saw_done && !pc->saw_finish_reason) {
        res.error = strdup("incomplete streaming response");
        return res;
    }
    if (!pc->got_sse || (pc->content_len == 0 && !has_tools)) {
        res.error = strdup("missing assistant content");
        return res;
    }

    cJSON *msg = cJSON_CreateObject();
    if (!msg) {
        res.error = strdup("out of memory");
        return res;
    }
    cJSON_AddStringToObject(msg, "role", "assistant");
    if (pc->content_len > 0) {
        cJSON_AddStringToObject(msg, "content", pc->content_buf);
    } else {
        cJSON_AddNullToObject(msg, "content");
    }
    if (has_tools) {
        cJSON *arr = cJSON_AddArrayToObject(msg, "tool_calls");
        if (arr) {
            for (size_t i = 0; i < pc->tool_call_cap; i++) {
                if (!pc->tool_calls[i].used) continue;
                cJSON *item = cJSON_CreateObject();
                if (!item) continue;
                char fallback[32];
                snprintf(fallback, sizeof(fallback), "call_%zu", i + 1);
                cJSON_AddStringToObject(item, "id", pc->tool_calls[i].id ? pc->tool_calls[i].id : fallback);
                cJSON_AddStringToObject(item, "type", "function");
                cJSON *fn = cJSON_AddObjectToObject(item, "function");
                cJSON_AddStringToObject(fn, "name", pc->tool_calls[i].name ? pc->tool_calls[i].name : "");
                cJSON_AddStringToObject(fn, "arguments", pc->tool_calls[i].args ? pc->tool_calls[i].args : "{}");
                cJSON_AddItemToArray(arr, item);
            }
        }
    }
    res.message = msg;
    return res;
}

static void unlink_call(struct openai_provider *p, struct provider_call *pc) {
    struct provider_call **pp = &p->calls;
    while (*pp) {
        if (*pp == pc) {
            *pp = pc->next;
            return;
        }
        pp = &(*pp)->next;
    }
}

static int is_retryable_status(int status) {
    return status == 429 || status == 502 || status == 503 || status == 504;
}

static void on_http_done(void *userdata, const struct http_response *resp);

static int start_call_http(struct provider_call *pc) {
    struct openai_provider *p = pc->p;
    /* A retry must still match the live model and credentials. */
    if (!p->available || strcmp(pc->chat_url, p->chat_url) ||
        strcmp(pc->api_key, p->api_key) || strcmp(pc->model, p->model)) return -1;
    struct http_request hreq;
    memset(&hreq, 0, sizeof(hreq));
    hreq.method = "POST";
    hreq.url = pc->chat_url ? pc->chat_url : p->chat_url;
    hreq.headers = pc->req_headers;
    hreq.body = pc->req_body;
    hreq.body_len = pc->req_body_len;
    hreq.timeout_sec = p->timeout_sec;
    hreq.max_response_bytes = OPENAI_MAX_RESPONSE_BYTES;
    hreq.on_chunk = pc->on_delta ? on_http_chunk : NULL;
    MG_DEBUG(("openai: POST %s model=%s stream=%d body_bytes=%zu attempt=%d",
              hreq.url, p->model, pc->on_delta ? 1 : 0, hreq.body_len, pc->retries + 1));

    struct mg_connection *conn = NULL;
    int rc = http_request_async_conn(p->mgr, &hreq, on_http_done, pc, &conn);
    if (rc != 0) return -1;
    pc->conn = conn;
    return 0;
}

static void on_retry_timer(void *arg) {
    struct provider_call *pc = (struct provider_call *)arg;
    if (!pc || !pc->p) return;
    /* MG_TIMER_ONCE timers are auto-deleted by mg_timer_poll() after this callback returns. */
    pc->retry_timer = NULL;
    if (pc->cancelled || start_call_http(pc) != 0) {
        struct provider_result res;
        memset(&res, 0, sizeof(res));
        res.error = strdup(pc->cancelled ? "request cancelled" : "failed to start HTTP retry");
        unlink_call(pc->p, pc);
        pc->done(pc->userdata, res);
        provider_call_free(pc);
    }
}

static void on_http_done(void *userdata, const struct http_response *resp) {
    struct provider_call *pc = (struct provider_call *)userdata;
    struct openai_provider *p = pc->p;
    pc->conn = NULL;
    MG_DEBUG(("openai: response status=%d streamed=%d bytes=%zu",
              resp ? resp->status : 0, resp ? resp->streamed : 0, resp ? resp->body_len : 0));
    int dns_retry = (!pc->cancelled && resp && resp->error && !resp->streamed && pc->retries == 0 &&
                     strstr(resp->error, "DNS timeout") != NULL);
    int http_retry = (!pc->cancelled && resp && !resp->error && !resp->streamed &&
                      is_retryable_status(resp->status) && pc->retries < OPENAI_MAX_RETRIES);
    if (dns_retry || http_retry) {
        unsigned delay_ms = 500U << pc->retries;
        pc->retries++;
        MG_INFO(("openai: transient %s (status=%d), retrying in %u ms (attempt %d/%d)",
                 dns_retry ? "DNS timeout" : "HTTP error",
                 resp->status, delay_ms, pc->retries + 1, OPENAI_MAX_RETRIES + 1));
        pc->retry_timer = mg_timer_add(p->mgr, delay_ms, MG_TIMER_ONCE, on_retry_timer, pc);
        if (pc->retry_timer) return;
    }
    struct provider_result res;
    memset(&res, 0, sizeof(res));
    const char *redact_key = pc->api_key ? pc->api_key : p->api_key;
    if (!resp) {
        res.error = strdup("http request failed");
    } else if (resp->error) {
        res.error = secret_redact_dup(redact_key, resp->error);
    } else if (resp->streamed) {
        res = build_stream_result(pc);
    } else if (resp->truncated) {
        res.error = strdup("response truncated");
    } else {
        if ((resp->status < 200 || resp->status >= 300) && resp->body && redact_key && *redact_key) {
            /* Match against the original bytes. Repeated replacements can shorten
             * the output, so a fixed input window is not sufficient. */
            char safe[300];
            size_t used = 0, key_len = strlen(redact_key);
            for (size_t i = 0; i < resp->body_len && used < sizeof(safe);) {
                if (key_len <= resp->body_len - i && memcmp(resp->body + i, redact_key, key_len) == 0) {
                    if (sizeof(safe) - used < 3) break;
                    memcpy(safe + used, "***", 3);
                    used += 3;
                    i += key_len;
                } else {
                    safe[used++] = resp->body[i++];
                }
            }
            res = openai_parse_response(resp->status, safe, used);
        } else {
            res = openai_parse_response(resp->status, resp->body, resp->body_len);
        }
    }
    unlink_call(p, pc);
    pc->done(pc->userdata, res);
    provider_call_free(pc);
}

static int deliver_error(provider_done_fn done, void *userdata, const char *msg) {
    struct provider_result res;
    memset(&res, 0, sizeof(res));
    res.error = strdup(msg);
    if (done) done(userdata, res);
    else free(res.error);
    return 0;
}

static int openai_send_request(struct openai_provider *p, const cJSON *messages, const cJSON *tools,
                               provider_delta_fn on_delta, provider_done_fn done, void *userdata) {
    if (!p || !messages || !done) return -1;

    cJSON *req = openai_build_request(p->model, messages, tools);
    if (!req) return deliver_error(done, userdata, "failed to build request");
    if (on_delta) cJSON_AddTrueToObject(req, "stream");
    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (!body) return deliver_error(done, userdata, "out of memory");

    size_t hlen = 160 + strlen(p->api_key ? p->api_key : "");
    char *headers = (char *)malloc(hlen);
    struct provider_call *pc = (struct provider_call *)calloc(1, sizeof(*pc));
    char *url_copy = strdup(p->chat_url ? p->chat_url : "");
    char *key_copy = strdup(p->api_key ? p->api_key : "");
    if (!headers || !pc || !url_copy || !key_copy) {
        free(body);
        free(headers);
        free(url_copy);
        free(key_copy);
        provider_call_free(pc);
        return deliver_error(done, userdata, "out of memory");
    }
    snprintf(headers, hlen,
             "Content-Type: application/json\r\n"
             "%s"
             "Authorization: Bearer %s\r\n",
             on_delta ? "Accept: text/event-stream\r\n" : "",
             key_copy);
    pc->p = p;
    snprintf(pc->model, sizeof(pc->model), "%s", p->model);
    pc->req_body = body;
    pc->req_body_len = strlen(body);
    pc->req_headers = headers;
    pc->chat_url = url_copy;
    pc->api_key = key_copy;
    pc->on_delta = on_delta;
    pc->done = done;
    pc->userdata = userdata;

    if (start_call_http(pc) != 0) {
        provider_call_free(pc);
        return deliver_error(done, userdata, "failed to start HTTP request");
    }
    pc->next = p->calls;
    p->calls = pc;
    return 0;
}

static int openai_chat_op(struct provider *base, const cJSON *messages, const cJSON *tools,
                          provider_done_fn done, void *userdata) {
    struct openai_provider *p = (struct openai_provider *)base->ctx;
    return openai_send_request(p, messages, tools, NULL, done, userdata);
}

static int openai_chat_stream_op(struct provider *base, const cJSON *messages, const cJSON *tools,
                                 provider_delta_fn on_delta, provider_done_fn done, void *userdata) {
    struct openai_provider *p = (struct openai_provider *)base->ctx;
    return openai_send_request(p, messages, tools, on_delta, done, userdata);
}

static void openai_cancel_op(struct provider *base, void *userdata) {
    struct openai_provider *p = (struct openai_provider *)base->ctx;
    if (!p) return;
    for (struct provider_call *pc = p->calls; pc; pc = pc->next) {
        if (pc->userdata == userdata) {
            pc->cancelled = 1;
            if (pc->conn) {
                pc->conn->is_closing = 1;
            } else if (pc->retry_timer) {
                provider_done_fn done = pc->done;
                void *ud = pc->userdata;
                unlink_call(p, pc);
                provider_call_free(pc);
                if (done) {
                    struct provider_result res;
                    memset(&res, 0, sizeof(res));
                    res.error = strdup("request cancelled");
                    done(ud, res);
                }
            }
            return;
        }
    }
}

static void openai_destroy_op(struct provider *base) {
    struct openai_provider *p = (struct openai_provider *)base->ctx;
    if (!p) return;
    while (p->calls) {
        struct provider_call *pc = p->calls;
        p->calls = pc->next;
        if (pc->conn) {
            http_client_abort(pc->conn);
            pc->conn = NULL;
        }
        provider_done_fn done = pc->done;
        void *ud = pc->userdata;
        provider_call_free(pc);
        if (done) {
            struct provider_result res;
            memset(&res, 0, sizeof(res));
            res.error = strdup("provider destroyed");
            done(ud, res);
        }
    }
    free(p->chat_url);
    free(p->api_key);
    free(p->model);
    free(p);
}

static const struct provider_ops s_openai_ops = {
    .name = "openai",
    .chat_async = openai_chat_op,
    .chat_stream_async = openai_chat_stream_op,
    .cancel = openai_cancel_op,
    .destroy = openai_destroy_op,
};

struct provider *provider_create_openai(struct mg_mgr *mgr, const struct claw_config *cfg) {
    if (!mgr || !cfg || !cfg->api_base[0]) return NULL;
    struct openai_provider *p = (struct openai_provider *)calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->base.ops = &s_openai_ops;
    p->base.ctx = p;
    p->mgr = mgr;
    p->chat_url = openai_chat_url(cfg->api_base);
    p->api_key = strdup(cfg->api_key);
    p->model = strdup(cfg->model);
    p->available = config_has_enabled_model(cfg);
    p->timeout_sec = cfg->request_timeout_sec > 0 ? cfg->request_timeout_sec : 60;
    if (!p->chat_url || !p->api_key || !p->model) {
        openai_destroy_op(&p->base);
        return NULL;
    }
    return &p->base;
}

int provider_openai_update(struct provider *base, const struct claw_config *cfg) {
    if (!base || !base->ctx || !cfg || !cfg->api_base[0]) return -1;
    struct openai_provider *p = (struct openai_provider *)base->ctx;
    char *chat_url = openai_chat_url(cfg->api_base);
    char *api_key = strdup(cfg->api_key);
    char *model = strdup(cfg->model);
    if (!chat_url || !api_key || !model) {
        free(chat_url);
        free(api_key);
        free(model);
        return -1;
    }
    free(p->chat_url);
    free(p->api_key);
    free(p->model);
    p->chat_url = chat_url;
    p->api_key = api_key;
    p->model = model;
    p->available = config_has_enabled_model(cfg);
    p->timeout_sec = cfg->request_timeout_sec > 0 ? cfg->request_timeout_sec : 60;
    return 0;
}
