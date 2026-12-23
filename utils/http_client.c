#include "utils/http_client.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define HTTP_DEFAULT_TIMEOUT 30
#define HTTP_DEFAULT_MAX_RESPONSE (4 * 1024 * 1024)
#define HTTP_STREAM_HARD_TIMEOUT_MULT 10
#define HTTP_MAX_CHUNK_LINE_BYTES 256
#define HTTP_NONSTREAM_OVERFLOW_SLACK (64 * 1024)
#define HTTP_MAX_CA_BUNDLE_BYTES (4 * 1024 * 1024)

struct http_ctx {
    char *method;
    char *url;
    char *headers;
    char *body;
    size_t body_len;
    int timeout_sec;
    size_t max_response_bytes;
    http_chunk_fn on_chunk;
    http_done_fn done;
    void *userdata;
    uint64_t deadline;
    uint64_t hard_deadline;
    int request_sent;
    int streaming;
    int stream_status;
    int is_chunked;
    int chunk_done;
    size_t chunk_remaining;
    int chunk_expect_crlf;
    size_t stream_bytes;
    size_t stream_expected_len;
    size_t hdr_len;
    int stream_has_length;
    int completed;
    char *pending_error;
};

static void ctx_free(struct http_ctx *ctx) {
    if (!ctx) return;
    free(ctx->method);
    free(ctx->url);
    free(ctx->headers);
    free(ctx->body);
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
    resp.streamed = ctx->streaming;
    resp.error = err;
    deliver(ctx, &resp);
    free(err);
}

static void complete_stream_ok(struct http_ctx *ctx) {
    if (ctx->completed) return;
    if (ctx->pending_error) {
        complete_error(ctx, ctx->pending_error);
        return;
    }
    struct http_response resp;
    memset(&resp, 0, sizeof(resp));
    resp.status = ctx->stream_status;
    resp.body = "";
    resp.body_len = 0;
    resp.streamed = 1;
    deliver(ctx, &resp);
}

static int str_contains_ci(struct mg_str hay, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || hay.len < nlen) return 0;
    for (size_t i = 0; i + nlen <= hay.len; i++) {
        size_t j = 0;
        while (j < nlen && tolower((unsigned char)hay.buf[i + j]) == tolower((unsigned char)needle[j])) {
            j++;
        }
        if (j == nlen) return 1;
    }
    return 0;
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
    if (!ctx->pending_error) {
        ctx->pending_error = strdup(msg);
    }
    c->is_closing = 1;
}

static int emit_stream_bytes(struct mg_connection *c, struct http_ctx *ctx,
                             const char *data, size_t len) {
    if (len == 0 || ctx->completed) return 0;
    if (ctx->pending_error) return -1;
    if (len > ctx->max_response_bytes || ctx->stream_bytes > ctx->max_response_bytes - len) {
        set_pending_error(c, ctx, "stream response exceeded max size");
        return -1;
    }
    ctx->stream_bytes += len;
    if (ctx->on_chunk) ctx->on_chunk(ctx->userdata, data, len);
    if (!ctx->completed && !ctx->pending_error && ctx->stream_has_length &&
        ctx->stream_bytes >= ctx->stream_expected_len) {
        complete_stream_ok(ctx);
        c->is_closing = 1;
    }
    return ctx->pending_error ? -1 : 0;
}

static void drain_chunked_stream(struct mg_connection *c, struct http_ctx *ctx) {
    while (c->recv.len > 0 && !ctx->completed && !ctx->chunk_done && !ctx->pending_error) {
        if (ctx->chunk_expect_crlf) {
            if (c->recv.len < 2) return;
            if (c->recv.buf[0] != '\r' || c->recv.buf[1] != '\n') {
                set_pending_error(c, ctx, "invalid chunked encoding");
                return;
            }
            mg_iobuf_del(&c->recv, 0, 2);
            ctx->chunk_expect_crlf = 0;
            continue;
        }
        if (ctx->chunk_remaining > 0) {
            size_t take = c->recv.len < ctx->chunk_remaining ? c->recv.len : ctx->chunk_remaining;
            int rc = emit_stream_bytes(c, ctx, (const char *)c->recv.buf, take);
            mg_iobuf_del(&c->recv, 0, take);
            if (rc != 0) return;
            ctx->chunk_remaining -= take;
            if (ctx->chunk_remaining == 0) ctx->chunk_expect_crlf = 1;
            continue;
        }
        const char *buf = (const char *)c->recv.buf;
        const char *crlf = NULL;
        size_t scan_max = c->recv.len;
        if (scan_max > HTTP_MAX_CHUNK_LINE_BYTES + 2) scan_max = HTTP_MAX_CHUNK_LINE_BYTES + 2;
        for (size_t i = 0; i + 1 < scan_max; i++) {
            if (buf[i] == '\r' && buf[i + 1] == '\n') {
                crlf = buf + i;
                break;
            }
        }
        if (!crlf) {
            if (c->recv.len > HTTP_MAX_CHUNK_LINE_BYTES) {
                set_pending_error(c, ctx, "invalid chunked encoding");
            }
            return;
        }
        size_t line_len = (size_t)(crlf - buf);
        if (line_len == 0 || line_len > HTTP_MAX_CHUNK_LINE_BYTES) {
            set_pending_error(c, ctx, "invalid chunked encoding");
            return;
        }
        const char *semi = (const char *)memchr(buf, ';', line_len);
        size_t hex_len = semi ? (size_t)(semi - buf) : line_len;
        while (hex_len > 0 && (buf[hex_len - 1] == ' ' || buf[hex_len - 1] == '\t')) hex_len--;
        if (hex_len == 0 || hex_len >= 17) {
            set_pending_error(c, ctx, "invalid chunked encoding");
            return;
        }
        char hex[32];
        for (size_t i = 0; i < hex_len; i++) {
            if (!isxdigit((unsigned char)buf[i])) {
                set_pending_error(c, ctx, "invalid chunked encoding");
                return;
            }
            hex[i] = buf[i];
        }
        hex[hex_len] = '\0';
        errno = 0;
        char *endp = NULL;
        unsigned long chunk_size = strtoul(hex, &endp, 16);
        if (errno == ERANGE || endp == hex || !endp || *endp != '\0') {
            set_pending_error(c, ctx, "invalid chunked encoding");
            return;
        }
        mg_iobuf_del(&c->recv, 0, line_len + 2);
        if (chunk_size == 0) {
            ctx->chunk_done = 1;
            complete_stream_ok(ctx);
            c->is_closing = 1;
            return;
        }
        ctx->chunk_remaining = (size_t)chunk_size;
    }
}

static void drain_stream(struct mg_connection *c, struct http_ctx *ctx) {
    if (!ctx->streaming || ctx->completed || ctx->pending_error) return;
    if (ctx->is_chunked) {
        drain_chunked_stream(c, ctx);
    } else if (c->recv.len > 0) {
        size_t take = c->recv.len;
        if (ctx->stream_has_length) {
            size_t rem = (ctx->stream_expected_len > ctx->stream_bytes)
                             ? (ctx->stream_expected_len - ctx->stream_bytes)
                             : 0;
            if (take > rem) take = rem;
        }
        if (take > 0) {
            (void)emit_stream_bytes(c, ctx, (const char *)c->recv.buf, take);
            mg_iobuf_del(&c->recv, 0, take);
        }
    }
}

static pthread_mutex_t s_ca_mu = PTHREAD_MUTEX_INITIALIZER;
static int s_ca_loaded = 0;
static char s_cfg_ca_path[512] = "";
static char *s_ca_pem = NULL;
static size_t s_ca_len = 0;

void http_client_set_ca_file(const char *path) {
    pthread_mutex_lock(&s_ca_mu);
    snprintf(s_cfg_ca_path, sizeof(s_cfg_ca_path), "%s", path ? path : "");
    free(s_ca_pem);
    s_ca_pem = NULL;
    s_ca_len = 0;
    s_ca_loaded = 0;
    pthread_mutex_unlock(&s_ca_mu);
}

static int read_ca_file(const char *path, char **out_pem, size_t *out_len) {
    if (!path || !path[0]) return -1;
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size <= 0 || st.st_size > HTTP_MAX_CA_BUNDLE_BYTES) {
        close(fd);
        return -1;
    }
    size_t sz = (size_t)st.st_size;
    char *buf = (char *)malloc(sz + 1);
    if (!buf) {
        close(fd);
        return -1;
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
    if (off != sz || memchr(buf, '\0', off) != NULL) {
        free(buf);
        return -1;
    }
    buf[off] = '\0';
    if (strstr(buf, "-----BEGIN CERTIFICATE-----") == NULL) {
        free(buf);
        return -1;
    }
    *out_pem = buf;
    *out_len = off;
    return 0;
}

/* Returns: 1 if an explicit CA was configured and loaded, 0 if no CA was configured,
 * -1 if an explicit CA was configured via env or config but failed to load. */
static int load_configured_ca_bundle(const char **out_pem, size_t *out_len) {
    *out_pem = NULL;
    *out_len = 0;
    pthread_mutex_lock(&s_ca_mu);
    const char *env_ca = getenv("IOT_CLAW_TLS_CA_FILE");
    const char *path = (env_ca && env_ca[0]) ? env_ca : (s_cfg_ca_path[0] ? s_cfg_ca_path : NULL);
    if (!path) {
        pthread_mutex_unlock(&s_ca_mu);
        return 0;
    }
    if (!s_ca_loaded) {
        (void)read_ca_file(path, &s_ca_pem, &s_ca_len);
        s_ca_loaded = 1;
    }
    int rc = -1;
    if (s_ca_pem && s_ca_len > 0) {
        *out_pem = s_ca_pem;
        *out_len = s_ca_len;
        rc = 1;
    }
    pthread_mutex_unlock(&s_ca_mu);
    return rc;
}

void http_client_tls_init_mtls(struct mg_connection *c, const char *url,
                               const char *ca_pem, size_t ca_len,
                               const char *cert_pem, size_t cert_len,
                               const char *key_pem, size_t key_len) {
    if (!c || !url) return;
    const char *eff_ca = ca_pem;
    size_t eff_ca_len = ca_len;
    if (!eff_ca || eff_ca_len == 0) {
        int crc = load_configured_ca_bundle(&eff_ca, &eff_ca_len);
        if (crc < 0) {
            MG_ERROR(("tls: configured CA bundle failed to load; refusing TLS connection"));
            mg_error(c, "failed to load configured TLS CA bundle");
            return;
        }
    }
    struct mg_tls_opts opts;
    char ipbuf[128];
    memset(&opts, 0, sizeof(opts));
    struct mg_str host = mg_url_host(url);
    /* Pass IP literals as name too: mongoose verifies IP SAN without sending SNI. */
    if (host.len >= 2 && host.buf[0] == '[' && host.buf[host.len - 1] == ']' &&
        host.len - 2 < sizeof(ipbuf)) {
        size_t n = host.len - 2;
        memcpy(ipbuf, host.buf + 1, n);
        ipbuf[n] = '\0';
        opts.name = mg_str_n(ipbuf, n);
    } else if (host.len > 0) {
        opts.name = host;
    }
    if (eff_ca && eff_ca_len > 0) opts.ca = mg_str_n(eff_ca, eff_ca_len);
    if (cert_pem && cert_len > 0) opts.cert = mg_str_n(cert_pem, cert_len);
    if (key_pem && key_len > 0) opts.key = mg_str_n(key_pem, key_len);
    mg_tls_init(c, &opts);
}

void http_client_tls_init(struct mg_connection *c, const char *url) {
    http_client_tls_init_mtls(c, url, NULL, 0, NULL, 0, NULL, 0);
}

static void http_ev_connect_cb(struct mg_connection *c, struct http_ctx *ctx) {
    if (!c->is_tls) {
        send_request(c, ctx);
        return;
    }
    http_client_tls_init(c, ctx->url);
}

static void http_ev_tls_hs_cb(struct mg_connection *c, struct http_ctx *ctx) {
    send_request(c, ctx);
}

static int parse_content_length(const struct mg_str *cl, unsigned long long *out, int *overflow) {
    *overflow = 0;
    if (!cl || cl->len == 0) return 0;
    if (cl->len >= 32) {
        for (size_t i = 0; i < cl->len; i++) {
            if (!isdigit((unsigned char)cl->buf[i])) return 0;
        }
        *overflow = 1;
        return 1;
    }
    char num[32];
    memcpy(num, cl->buf, cl->len);
    num[cl->len] = '\0';
    if (!isdigit((unsigned char)num[0])) return 0;
    errno = 0;
    char *endp = NULL;
    unsigned long long v = strtoull(num, &endp, 10);
    if (endp == num || !endp || *endp != '\0') return 0;
    if (errno == ERANGE) {
        *overflow = 1;
        return 1;
    }
    *out = v;
    return 1;
}

static void http_ev_http_hdrs_cb(struct mg_connection *c, struct http_ctx *ctx, void *ev_data) {
    if (ctx->streaming || ctx->completed) return;
    struct mg_http_message *hm = (struct mg_http_message *)ev_data;
    ctx->hdr_len = hm->head.len;

    int status = mg_http_status(hm);
    struct mg_str *ct = mg_http_get_header(hm, "Content-Type");
    if (!ctx->on_chunk || status < 200 || status >= 300 ||
        !ct || !str_contains_ci(*ct, "text/event-stream")) {
        /* Reject grossly oversized non-streaming responses early instead of buffering up to 8 MiB. */
        unsigned long long v = 0;
        int overflow = 0;
        if (parse_content_length(mg_http_get_header(hm, "Content-Length"), &v, &overflow) &&
            (overflow || v > (unsigned long long)ctx->max_response_bytes + HTTP_NONSTREAM_OVERFLOW_SLACK)) {
            mg_iobuf_del(&c->recv, 0, c->recv.len);
            set_pending_error(c, ctx, "response exceeded max size");
            return;
        }
        return;
    }

    struct mg_str *te = mg_http_get_header(hm, "Transfer-Encoding");
    ctx->streaming = 1;
    ctx->stream_status = status;
    ctx->is_chunked = (te && str_contains_ci(*te, "chunked")) ? 1 : 0;
    ctx->deadline = mg_millis() + (uint64_t)ctx->timeout_sec * 1000;
    if (ctx->deadline > ctx->hard_deadline) ctx->deadline = ctx->hard_deadline;
    /* RFC 9112 §6.3: ignore Content-Length when Transfer-Encoding is present. */
    if (!ctx->is_chunked) {
        unsigned long long v = 0;
        int overflow = 0;
        if (parse_content_length(mg_http_get_header(hm, "Content-Length"), &v, &overflow)) {
            if (overflow || v > (unsigned long long)ctx->max_response_bytes) {
                mg_iobuf_del(&c->recv, 0, hm->head.len);
                set_pending_error(c, ctx, "stream response exceeded max size");
                return;
            }
            ctx->stream_expected_len = (size_t)v;
            ctx->stream_has_length = 1;
        }
    }

    /* Removing the HTTP headers from c->recv detaches mongoose's buffered HTTP handler. */
    mg_iobuf_del(&c->recv, 0, hm->head.len);
    if (ctx->stream_has_length && ctx->stream_expected_len == 0) {
        complete_stream_ok(ctx);
        c->is_closing = 1;
        return;
    }
    drain_stream(c, ctx);
}

static void http_ev_read_cb(struct mg_connection *c, struct http_ctx *ctx) {
    if (ctx->streaming) {
        drain_stream(c, ctx);
    } else if (!ctx->completed && !ctx->pending_error) {
        size_t body_limit = ctx->hdr_len + ctx->max_response_bytes + HTTP_NONSTREAM_OVERFLOW_SLACK;
        if (c->recv.len > body_limit) {
            set_pending_error(c, ctx, "response exceeded max size");
        }
    }
}

static void http_ev_http_msg_cb(struct mg_connection *c, struct http_ctx *ctx, void *ev_data) {
    if (ctx->completed || ctx->streaming) return;
    if (ctx->pending_error) {
        complete_error(ctx, ctx->pending_error);
        c->is_closing = 1;
        return;
    }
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
    if (msg && strstr(msg, "DNS timeout") != NULL) {
        http_client_notify_dns_timeout();
    }
    set_pending_error(c, ctx, msg && msg[0] ? msg : "connection error");
}

static void http_ev_poll_cb(struct mg_connection *c, struct http_ctx *ctx) {
    uint64_t now = mg_millis();
    if (!ctx->completed && !c->is_closing &&
        (now >= ctx->deadline || now >= ctx->hard_deadline)) {
        complete_error(ctx, "request timed out");
        c->is_closing = 1;
    }
}

static void http_ev_close_cb(struct mg_connection *c, struct http_ctx *ctx) {
    if (ctx->streaming && !ctx->completed) {
        drain_stream(c, ctx);
        if (!ctx->completed) {
            if (ctx->pending_error) {
                complete_error(ctx, ctx->pending_error);
            } else if (ctx->is_chunked) {
                complete_error(ctx, "stream ended before final chunk");
            } else if (ctx->stream_has_length &&
                       ctx->stream_bytes < ctx->stream_expected_len) {
                complete_error(ctx, "stream ended before content-length complete");
            } else {
                /* Close-delimited body: provider still verifies [DONE]/finish_reason. */
                complete_stream_ok(ctx);
            }
        }
    } else if (!ctx->completed) {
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
        case MG_EV_HTTP_HDRS:
            http_ev_http_hdrs_cb(c, ctx, ev_data);
            break;
        case MG_EV_READ:
            http_ev_read_cb(c, ctx);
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

#define HTTP_DNS_REFRESH_COOLDOWN_MS 10000ULL

static _Atomic int s_dns_timeout_pending = 0;

void http_client_notify_dns_timeout(void) {
    atomic_store_explicit(&s_dns_timeout_pending, 1, memory_order_relaxed);
}

static size_t read_resolv_servers(char servers[][64], size_t max_servers) {
    size_t count = 0;
    int has_fallback = 0;
    FILE *f = fopen("/etc/resolv.conf", "r");
    if (f) {
        char line[256];
        size_t resolv_cap = max_servers > 1 ? max_servers - 1 : max_servers;
        while (count < resolv_cap && fgets(line, sizeof(line), f)) {
            char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (strncmp(p, "nameserver", 10) != 0) continue;
            p += 10;
            if (*p != ' ' && *p != '\t') continue;
            while (*p == ' ' || *p == '\t') p++;
            char *end = p;
            while (*end && !isspace((unsigned char)*end) && *end != '#' && *end != ';') end++;
            *end = '\0';
            struct in_addr addr;
            if (p[0] && inet_pton(AF_INET, p, &addr) == 1) {
                char candidate[64];
                snprintf(candidate, sizeof(candidate), "udp://%s:53", p);
                int dup = 0;
                for (size_t i = 0; i < count; i++) {
                    if (strcmp(servers[i], candidate) == 0) {
                        dup = 1;
                        break;
                    }
                }
                if (!dup) {
                    snprintf(servers[count++], 64, "%s", candidate);
                    if (strcmp(candidate, "udp://223.5.5.5:53") == 0) has_fallback = 1;
                }
            }
        }
        fclose(f);
    }
    if (!has_fallback && count < max_servers) {
        snprintf(servers[count++], 64, "%s", "udp://223.5.5.5:53");
    }
    return count;
}

static void apply_dns_index(struct mg_mgr *mgr, struct http_dns_state *st) {
    if (st->count == 0 || st->ns_index >= st->count) return;
    const char *next_url = st->servers[st->ns_index];
    if (strcmp(st->active_url, next_url) == 0 && mgr->dns4.url == st->active_url) return;
    memcpy(st->active_url, next_url, sizeof(st->active_url));
    st->active_url[sizeof(st->active_url) - 1] = '\0';
    mgr->dns4.url = st->active_url;
    if (mgr->dns4.c) {
        mgr->dns4.c->is_closing = 1;
        mgr->dns4.c = NULL;
    }
    MG_INFO(("dns4 resolver: %s", st->active_url));
}

void http_client_init_dns(struct mg_mgr *mgr, struct http_dns_state *st) {
    if (!mgr || !st) return;
    memset(st, 0, sizeof(*st));
    atomic_store_explicit(&s_dns_timeout_pending, 0, memory_order_relaxed);
    st->count = read_resolv_servers(st->servers, HTTP_DNS_MAX_SERVERS);
    st->ns_index = 0;
    apply_dns_index(mgr, st);
}

void http_client_poll_dns(struct mg_mgr *mgr, struct http_dns_state *st) {
    if (!mgr || !st || mgr->active_dns_requests != NULL) return;
    if (!atomic_exchange_explicit(&s_dns_timeout_pending, 0, memory_order_relaxed)) return;

    uint64_t now = mg_millis();
    if (st->last_refresh_ms != 0 && now - st->last_refresh_ms < HTTP_DNS_REFRESH_COOLDOWN_MS) {
        return;
    }
    st->last_refresh_ms = now;

    if (st->ns_index + 1 < st->count) {
        st->ns_index++;
    } else {
        /* Completed a full round: reload /etc/resolv.conf and start from primary. */
        st->count = read_resolv_servers(st->servers, HTTP_DNS_MAX_SERVERS);
        st->ns_index = 0;
    }
    apply_dns_index(mgr, st);
}

static char *copy_str_or_empty(const char *s) {
    return strdup(s ? s : "");
}

static int valid_http_token_str(const char *s) {
    if (!s || !s[0]) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p <= 0x20 || *p == 0x7F) return 0;
    }
    return 1;
}

static struct http_ctx *http_ctx_create(const struct http_request *req, http_done_fn done,
                                        void *userdata) {
    if (!valid_http_token_str(req->method) || !valid_http_token_str(req->url)) return NULL;
    struct http_ctx *ctx = (struct http_ctx *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->method = strdup(req->method);
    ctx->url = strdup(req->url);
    ctx->headers = copy_str_or_empty(req->headers);
    ctx->body_len = req->body_len;
    if (req->body && req->body_len > 0) {
        ctx->body = (char *)malloc(req->body_len);
        if (ctx->body) memcpy(ctx->body, req->body, req->body_len);
    }
    ctx->timeout_sec = req->timeout_sec > 0 ? req->timeout_sec : HTTP_DEFAULT_TIMEOUT;
    ctx->max_response_bytes = req->max_response_bytes > 0 ? req->max_response_bytes : HTTP_DEFAULT_MAX_RESPONSE;
    ctx->on_chunk = req->on_chunk;
    ctx->done = done;
    ctx->userdata = userdata;
    uint64_t now = mg_millis();
    uint64_t timeout_ms = (uint64_t)ctx->timeout_sec * 1000ULL;
    ctx->deadline = now + timeout_ms;
    ctx->hard_deadline = now + timeout_ms * HTTP_STREAM_HARD_TIMEOUT_MULT;
    if (!ctx->method || !ctx->url || !ctx->headers ||
        (req->body && req->body_len > 0 && !ctx->body)) {
        ctx_free(ctx);
        return NULL;
    }
    return ctx;
}

int http_request_async_conn(struct mg_mgr *mgr, const struct http_request *req,
                            http_done_fn done, void *userdata,
                            struct mg_connection **out_conn) {
    if (out_conn) *out_conn = NULL;
    if (!mgr || !req || !req->method || !req->url || !done) return -1;
#if MG_TLS == MG_TLS_BUILTIN
    http_client_init_tls_time();
#endif
    struct http_ctx *ctx = http_ctx_create(req, done, userdata);
    if (!ctx) return -1;
    struct mg_connection *c = mg_http_connect(mgr, ctx->url, http_cb, ctx);
    if (!c) {
        ctx_free(ctx);
        return -1;
    }
    if (out_conn) *out_conn = c;
    return 0;
}

int http_request_async(struct mg_mgr *mgr, const struct http_request *req,
                       http_done_fn done, void *userdata) {
    return http_request_async_conn(mgr, req, done, userdata, NULL);
}

void http_client_abort(struct mg_connection *c) {
    if (!c) return;
    struct http_ctx *ctx = (struct http_ctx *)c->fn_data;
    if (ctx) {
        ctx->on_chunk = NULL;
        ctx->done = NULL;
        ctx->userdata = NULL;
        ctx->completed = 1;
    }
    c->is_closing = 1;
}

void http_client_extend_timeout(struct mg_connection *c, int timeout_sec) {
    if (!c || !c->fn_data) return;
    struct http_ctx *ctx = (struct http_ctx *)c->fn_data;
    if (!ctx->streaming || ctx->completed) return;
    int sec = timeout_sec > 0 ? timeout_sec : ctx->timeout_sec;
    uint64_t next = mg_millis() + (uint64_t)sec * 1000ULL;
    if (next > ctx->hard_deadline) next = ctx->hard_deadline;
    if (next > ctx->deadline) ctx->deadline = next;
}
