#include "provider/openai.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "secret.h"
#include "utils/http_client.h"

#define OPENAI_MAX_RESPONSE_BYTES (4 * 1024 * 1024)

struct openai_provider {
    struct provider base;
    struct mg_mgr *mgr;
    char *chat_url;
    char *api_key;
    char *model;
    int timeout_sec;
};

struct provider_call {
    struct openai_provider *p;
    provider_done_fn done;
    void *userdata;
};

static char *error_dup(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return strdup(buf);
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
    if (!msgs) {
        cJSON_Delete(root);
        return NULL;
    }
    cJSON_AddItemToObject(root, "messages", msgs);
    if (tools && cJSON_IsArray(tools) && cJSON_GetArraySize(tools) > 0) {
        cJSON *t = cJSON_Duplicate(tools, 1);
        if (!t) {
            cJSON_Delete(root);
            return NULL;
        }
        cJSON_AddItemToObject(root, "tools", t);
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

static void on_http_done(void *userdata, const struct http_response *resp) {
    struct provider_call *pc = (struct provider_call *)userdata;
    struct provider_result res;
    memset(&res, 0, sizeof(res));
    if (!resp) {
        res.error = strdup("http request failed");
    } else if (resp->error) {
        res.error = secret_redact_dup(pc->p->api_key, resp->error);
    } else {
        res = openai_parse_response(resp->status, resp->body, resp->body_len);
        if (res.error) {
            char *redacted = secret_redact_dup(pc->p->api_key, res.error);
            free(res.error);
            res.error = redacted;
        }
    }
    pc->done(pc->userdata, res);
    free(pc);
}

static int deliver_error(provider_done_fn done, void *userdata, const char *msg) {
    struct provider_result res;
    memset(&res, 0, sizeof(res));
    res.error = strdup(msg);
    if (done) done(userdata, res);
    else free(res.error);
    return 0;
}

static int openai_chat_op(struct provider *base, const cJSON *messages, const cJSON *tools,
                          provider_done_fn done, void *userdata) {
    struct openai_provider *p = (struct openai_provider *)base->ctx;
    if (!p || !messages || !done) return -1;

    cJSON *req = openai_build_request(p->model, messages, tools);
    if (!req) return deliver_error(done, userdata, "failed to build request");
    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (!body) return deliver_error(done, userdata, "out of memory");

    size_t hlen = 128 + strlen(p->api_key ? p->api_key : "");
    char *headers = (char *)malloc(hlen);
    struct provider_call *pc = (struct provider_call *)calloc(1, sizeof(*pc));
    if (!headers || !pc) {
        free(body);
        free(headers);
        free(pc);
        return deliver_error(done, userdata, "out of memory");
    }
    snprintf(headers, hlen,
             "Content-Type: application/json\r\nAuthorization: Bearer %s\r\n",
             p->api_key ? p->api_key : "");
    pc->p = p;
    pc->done = done;
    pc->userdata = userdata;

    struct http_request hreq;
    memset(&hreq, 0, sizeof(hreq));
    hreq.method = "POST";
    hreq.url = p->chat_url;
    hreq.headers = headers;
    hreq.body = body;
    hreq.body_len = strlen(body);
    hreq.timeout_sec = p->timeout_sec;
    hreq.max_response_bytes = OPENAI_MAX_RESPONSE_BYTES;

    int rc = http_request_async(p->mgr, &hreq, on_http_done, pc);
    free(body);
    free(headers);
    if (rc != 0) {
        free(pc);
        return deliver_error(done, userdata, "failed to start HTTP request");
    }
    return 0;
}

static void openai_destroy_op(struct provider *base) {
    struct openai_provider *p = (struct openai_provider *)base->ctx;
    if (!p) return;
    free(p->chat_url);
    free(p->api_key);
    free(p->model);
    free(p);
}

static const struct provider_ops s_openai_ops = {
    .name = "openai",
    .chat_async = openai_chat_op,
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
    p->timeout_sec = cfg->request_timeout_sec > 0 ? cfg->request_timeout_sec : 60;
    if (!p->chat_url || !p->api_key || !p->model) {
        openai_destroy_op(&p->base);
        return NULL;
    }
    return &p->base;
}
