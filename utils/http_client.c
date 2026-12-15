#include "utils/http_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define HTTP_DEFAULT_TIMEOUT 30
#define HTTP_DEFAULT_MAX_RESPONSE (4 * 1024 * 1024)

struct http_ctx {
    char *method;
    char *url;
    char *headers;
    char *body;
    size_t body_len;
    int timeout_sec;
    size_t max_response_bytes;
    char *ca_file;
    const char *external_ca_data; /* borrowed from caller (must outlive request) */
    char *owned_ca_data;          /* loaded on demand if external_ca_data is NULL */
    http_done_fn done;
    void *userdata;
    uint64_t deadline;
    int request_sent;
    int completed;
    char *pending_error;
};

static void ctx_free(struct http_ctx *ctx) {
    if (!ctx) return;
    free(ctx->method);
    free(ctx->url);
    free(ctx->headers);
    free(ctx->body);
    free(ctx->ca_file);
    free(ctx->owned_ca_data);
    free(ctx->pending_error);
    free(ctx);
}

static void deliver(struct http_ctx *ctx, const struct http_response *resp) {
    if (ctx->completed) return;
    ctx->completed = 1;
    if (ctx->done) ctx->done(ctx->userdata, resp);
}

static void complete_error(struct http_ctx *ctx, const char *msg) {
    if (ctx->completed) return;
    char *err = strdup(msg ? msg : "request failed");
    if (!err) err = strdup("out of memory");
    struct http_response resp;
    memset(&resp, 0, sizeof(resp));
    resp.error = err;
    deliver(ctx, &resp);
    free(err);
}

const char *http_client_resolve_ca_file(const char *configured) {
    if (configured && configured[0] != '\0') return configured;
    const char *env = getenv("SSL_CERT_FILE");
    if (env && env[0] != '\0') return env;
    static const char *candidates[] = {
        "/etc/ssl/certs/ca-certificates.crt",
        "/etc/pki/tls/certs/ca-bundle.crt",
        "/etc/ssl/ca-bundle.pem",
        "/etc/ssl/cert.pem",
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
        "/usr/local/etc/ssl/cert.pem",
        NULL
    };
    for (size_t i = 0; candidates[i]; i++) {
        if (access(candidates[i], R_OK) == 0) return candidates[i];
    }
    return NULL;
}

static char *read_ca_file(const char *path) {
    if (!path || !path[0]) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long size = ftell(f);
    if (size <= 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    char *buf = (char *)malloc((size_t)size + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t n = fread(buf, 1, (size_t)size, f);
    fclose(f);
    if (n != (size_t)size) {
        free(buf);
        return NULL;
    }
    buf[n] = '\0';
    return buf;
}

char *http_client_load_ca_bundle(const char *configured, char *err, size_t errlen) {
    const char *ca_path = http_client_resolve_ca_file(configured);
    if (!ca_path) {
        if (err && errlen > 0) {
            snprintf(err, errlen, "no system CA bundle found; set tls_ca_file or SSL_CERT_FILE");
        }
        return NULL;
    }
    char *data = read_ca_file(ca_path);
    if (!data) {
        if (err && errlen > 0) {
            snprintf(err, errlen, "failed to load TLS CA file");
        }
        return NULL;
    }
    return data;
}

static void format_host_header(const struct http_ctx *ctx, struct mg_connection *c,
                               char *buf, size_t len) {
    struct mg_str host = mg_url_host(ctx->url);
    unsigned short port = mg_url_port(ctx->url);
    int default_port = c->is_tls ? 443 : 80;
    if (port != 0 && port != (unsigned short)default_port) {
        snprintf(buf, len, "%.*s:%u", (int)host.len, host.buf, (unsigned)port);
    } else {
        snprintf(buf, len, "%.*s", (int)host.len, host.buf);
    }
}

static void send_request(struct mg_connection *c, struct http_ctx *ctx) {
    if (ctx->request_sent || ctx->completed) return;
    char hosthdr[320];
    format_host_header(ctx, c, hosthdr, sizeof(hosthdr));
    const char *uri = mg_url_uri(ctx->url);
    if (!uri || !uri[0]) uri = "/";
    const char *method = ctx->method ? ctx->method : "GET";
    const char *headers = ctx->headers ? ctx->headers : "";
    mg_printf(c,
              "%s %s HTTP/1.1\r\n"
              "Host: %s\r\n"
              "Connection: close\r\n"
              "Content-Length: %lu\r\n"
              "%s\r\n",
              method, uri, hosthdr, (unsigned long)ctx->body_len, headers);
    if (ctx->body && ctx->body_len > 0) {
        mg_send(c, ctx->body, ctx->body_len);
    }
    ctx->request_sent = 1;
}

static void set_pending_error(struct mg_connection *c, struct http_ctx *ctx, const char *msg) {
    free(ctx->pending_error);
    ctx->pending_error = strdup(msg);
    c->is_closing = 1;
}

static void http_ev_connect_cb(struct mg_connection *c, struct http_ctx *ctx) {
    if (!c->is_tls) {
        send_request(c, ctx);
        return;
    }
    const char *ca_pem = ctx->external_ca_data;
    if (!ca_pem) {
        char err[160];
        err[0] = '\0';
        ctx->owned_ca_data = http_client_load_ca_bundle(ctx->ca_file, err, sizeof(err));
        if (!ctx->owned_ca_data) {
            set_pending_error(c, ctx, err[0] ? err : "failed to load TLS CA file");
            return;
        }
        ca_pem = ctx->owned_ca_data;
    }
    struct mg_tls_opts opts;
    memset(&opts, 0, sizeof(opts));
    opts.ca = mg_str(ca_pem);
    opts.name = mg_url_host(ctx->url);
    mg_tls_init(c, &opts);
}

static void http_ev_tls_hs_cb(struct mg_connection *c, struct http_ctx *ctx) {
    send_request(c, ctx);
}

static void http_ev_http_msg_cb(struct mg_connection *c, struct http_ctx *ctx, void *ev_data) {
    if (ctx->completed) return;
    struct mg_http_message *hm = (struct mg_http_message *)ev_data;
    size_t copy_len = hm->body.len;
    int truncated = 0;
    if (copy_len > ctx->max_response_bytes) {
        copy_len = ctx->max_response_bytes;
        truncated = 1;
    }
    char *body = (char *)malloc(copy_len + 1);
    if (!body) {
        complete_error(ctx, "out of memory reading response");
        c->is_closing = 1;
        return;
    }
    if (copy_len > 0) memcpy(body, hm->body.buf, copy_len);
    body[copy_len] = '\0';
    struct http_response resp;
    memset(&resp, 0, sizeof(resp));
    resp.status = mg_http_status(hm);
    resp.body = body;
    resp.body_len = copy_len;
    resp.truncated = truncated;
    deliver(ctx, &resp);
    free(body);
    c->is_closing = 1;
}

static void http_ev_error_cb(struct mg_connection *c, struct http_ctx *ctx, void *ev_data) {
    if (ctx->completed) return;
    const char *msg = (const char *)ev_data;
    set_pending_error(c, ctx, msg && msg[0] ? msg : "connection error");
}

static void http_ev_poll_cb(struct mg_connection *c, struct http_ctx *ctx) {
    if (!ctx->completed && !c->is_closing && mg_millis() >= ctx->deadline) {
        complete_error(ctx, "request timed out");
        c->is_closing = 1;
    }
}

static void http_ev_close_cb(struct mg_connection *c, struct http_ctx *ctx) {
    if (!ctx->completed) {
        complete_error(ctx, ctx->pending_error ? ctx->pending_error : "connection closed before response");
    }
    c->fn_data = NULL;
    ctx_free(ctx);
}

static void http_cb(struct mg_connection *c, int ev, void *ev_data) {
    struct http_ctx *ctx = (struct http_ctx *)c->fn_data;
    if (!ctx) return;

    switch (ev) {
        case MG_EV_CONNECT:
            http_ev_connect_cb(c, ctx);
            break;
        case MG_EV_TLS_HS:
            http_ev_tls_hs_cb(c, ctx);
            break;
        case MG_EV_HTTP_MSG:
            http_ev_http_msg_cb(c, ctx, ev_data);
            break;
        case MG_EV_ERROR:
            http_ev_error_cb(c, ctx, ev_data);
            break;
        case MG_EV_POLL:
            http_ev_poll_cb(c, ctx);
            break;
        case MG_EV_CLOSE:
            http_ev_close_cb(c, ctx);
            break;
        default:
            break;
    }
}

void http_client_init_tls_time(void) {
    if (mg_boot_timestamp_ms != 0) return;
    time_t now = time(NULL);
    if (now <= 0) return;
    uint64_t wall_ms = (uint64_t)now * 1000ULL;
    uint64_t uptime_ms = mg_millis();
    if (wall_ms > uptime_ms) mg_boot_timestamp_ms = wall_ms - uptime_ms;
}

static char *copy_str_or_empty(const char *s) {
    return strdup(s ? s : "");
}

static struct http_ctx *http_ctx_create(const struct http_request *req, http_done_fn done,
                                        void *userdata) {
    struct http_ctx *ctx = (struct http_ctx *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->method = strdup(req->method);
    ctx->url = strdup(req->url);
    ctx->headers = copy_str_or_empty(req->headers);
    ctx->ca_file = copy_str_or_empty(req->ca_file);
    ctx->external_ca_data = (req->ca_data && req->ca_data[0]) ? req->ca_data : NULL;
    ctx->body_len = req->body_len;
    if (req->body && req->body_len > 0) {
        ctx->body = (char *)malloc(req->body_len);
        if (ctx->body) memcpy(ctx->body, req->body, req->body_len);
    }
    ctx->timeout_sec = req->timeout_sec > 0 ? req->timeout_sec : HTTP_DEFAULT_TIMEOUT;
    ctx->max_response_bytes = req->max_response_bytes > 0 ? req->max_response_bytes : HTTP_DEFAULT_MAX_RESPONSE;
    ctx->done = done;
    ctx->userdata = userdata;
    ctx->deadline = mg_millis() + (uint64_t)ctx->timeout_sec * 1000;
    if (!ctx->method || !ctx->url || !ctx->headers || !ctx->ca_file ||
        (req->body && req->body_len > 0 && !ctx->body)) {
        ctx_free(ctx);
        return NULL;
    }
    return ctx;
}

int http_request_async(struct mg_mgr *mgr, const struct http_request *req,
                       http_done_fn done, void *userdata) {
    if (!mgr || !req || !req->method || !req->url || !done) return -1;
#if MG_TLS == MG_TLS_BUILTIN
    http_client_init_tls_time();
#endif
    struct http_ctx *ctx = http_ctx_create(req, done, userdata);
    if (!ctx) return -1;
    if (!mg_http_connect(mgr, ctx->url, http_cb, ctx)) {
        ctx_free(ctx);
        return -1;
    }
    return 0;
}
