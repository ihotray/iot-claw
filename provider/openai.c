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
    char *ca_file;
    char *ca_cache;
    int timeout_sec;
};

struct provider_call {
    struct openai_provider *p;
    openai_done_fn openai_done;
    provider_done_fn generic_done;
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

struct openai_result openai_parse_response(int http_status, const char *body, size_t body_len) {
    struct openai_result res;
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

static void dispatch_result(struct provider_call *pc, struct openai_result res) {
    if (pc->openai_done) {
        pc->openai_done(pc->userdata, res);
    } else if (pc->generic_done) {
        struct provider_result pres;
        pres.message = res.message;
        pres.error = res.error;
        pc->generic_done(pc->userdata, pres);
    } else {
        cJSON_Delete(res.message);
        free(res.error);
    }
}

static void on_http_done(void *userdata, const struct http_response *resp) {
    struct provider_call *pc = (struct provider_call *)userdata;
    struct openai_result res;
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
    dispatch_result(pc, res);
    free(pc);
}

static int deliver_error(openai_done_fn openai_done, provider_done_fn generic_done,
                         void *userdata, const char *msg) {
    struct openai_result res;
    memset(&res, 0, sizeof(res));
    res.error = strdup(msg);
    if (openai_done) {
        openai_done(userdata, res);
    } else if (generic_done) {
        struct provider_result pres = { .message = NULL, .error = res.error };
        generic_done(userdata, pres);
    } else {
        free(res.error);
    }
    return 0;
}

static int ensure_ca_cache(struct openai_provider *p, char *err, size_t errlen) {
    if (p->ca_cache) return 0;
    if (!mg_url_is_ssl(p->chat_url)) return 0;
    p->ca_cache = http_client_load_ca_bundle(p->ca_file, err, errlen);
    return p->ca_cache ? 0 : -1;
}

static int openai_chat_internal(struct openai_provider *p, const cJSON *messages, const cJSON *tools,
                                openai_done_fn openai_done, provider_done_fn generic_done,
                                void *userdata) {
    if (!p || !messages || (!openai_done && !generic_done)) return -1;

    char ca_err[160];
    ca_err[0] = '\0';
    if (ensure_ca_cache(p, ca_err, sizeof(ca_err)) != 0) {
        return deliver_error(openai_done, generic_done, userdata,
                             ca_err[0] ? ca_err : "failed to load TLS CA file");
    }

    cJSON *req = openai_build_request(p->model, messages, tools);
    if (!req) return deliver_error(openai_done, generic_done, userdata, "failed to build request");
    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (!body) return deliver_error(openai_done, generic_done, userdata, "out of memory");

    size_t hlen = 128 + strlen(p->api_key ? p->api_key : "");
    char *headers = (char *)malloc(hlen);
    struct provider_call *pc = (struct provider_call *)calloc(1, sizeof(*pc));
    if (!headers || !pc) {
        free(body);
        free(headers);
        free(pc);
        return deliver_error(openai_done, generic_done, userdata, "out of memory");
    }
    snprintf(headers, hlen,
             "Content-Type: application/json\r\nAuthorization: Bearer %s\r\n",
             p->api_key ? p->api_key : "");
    pc->p = p;
    pc->openai_done = openai_done;
    pc->generic_done = generic_done;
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
    hreq.ca_file = p->ca_file;
    hreq.ca_data = p->ca_cache;

    int rc = http_request_async(p->mgr, &hreq, on_http_done, pc);
    free(body);
    free(headers);
    if (rc != 0) {
        free(pc);
        return deliver_error(openai_done, generic_done, userdata, "failed to start HTTP request");
    }
    return 0;
}

static int openai_provider_chat_op(struct provider *base, const cJSON *messages, const cJSON *tools,
                                   provider_done_fn done, void *userdata) {
    struct openai_provider *p = (struct openai_provider *)base->ctx;
    return openai_chat_internal(p, messages, tools, NULL, done, userdata);
}

static void openai_provider_destroy_op(struct provider *base) {
    struct openai_provider *p = (struct openai_provider *)base->ctx;
    openai_destroy(p);
}

static const struct provider_ops s_openai_ops = {
    .name = "openai",
    .chat_async = openai_provider_chat_op,
    .destroy = openai_provider_destroy_op,
};

struct openai_provider *openai_create(struct mg_mgr *mgr, const struct claw_config *cfg) {
    if (!mgr || !cfg || !cfg->api_base[0]) return NULL;
    struct openai_provider *p = (struct openai_provider *)calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->base.ops = &s_openai_ops;
    p->base.ctx = p;
    p->mgr = mgr;
    p->chat_url = openai_chat_url(cfg->api_base);
    p->api_key = strdup(cfg->api_key);
    p->model = strdup(cfg->model);
    p->ca_file = strdup(cfg->tls_ca_file);
    p->timeout_sec = cfg->request_timeout_sec > 0 ? cfg->request_timeout_sec : 60;
    if (!p->chat_url || !p->api_key || !p->model || !p->ca_file) {
        openai_destroy(p);
        return NULL;
    }
    return p;
}

struct provider *provider_create_openai(struct mg_mgr *mgr, const struct claw_config *cfg) {
    struct openai_provider *p = openai_create(mgr, cfg);
    return p ? &p->base : NULL;
}

void openai_destroy(struct openai_provider *p) {
    if (!p) return;
    free(p->chat_url);
    free(p->api_key);
    free(p->model);
    free(p->ca_file);
    free(p->ca_cache);
    free(p);
}

int openai_chat_async(struct openai_provider *p, const cJSON *messages, const cJSON *tools,
                      openai_done_fn done, void *userdata) {
    return openai_chat_internal(p, messages, tools, done, NULL, userdata);
}
