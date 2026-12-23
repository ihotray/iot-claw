#ifndef CLAW_HTTP_CLIENT_H
#define CLAW_HTTP_CLIENT_H

#include <stddef.h>

#include "utils/mongoose.h"

typedef void (*http_chunk_fn)(void *userdata, const char *data, size_t len);

struct http_request {
    const char *method;
    const char *url;
    const char *headers;
    const char *body;
    size_t body_len;
    int timeout_sec;
    size_t max_response_bytes;
    http_chunk_fn on_chunk; /* optional: enables incremental delivery for text/event-stream */
};

struct http_response {
    int status;
    char *body;
    size_t body_len;
    int truncated;
    int streamed;
    char *error;
};

typedef void (*http_done_fn)(void *userdata, const struct http_response *response);

int http_request_async(struct mg_mgr *mgr, const struct http_request *req,
                       http_done_fn done, void *userdata);
int http_request_async_conn(struct mg_mgr *mgr, const struct http_request *req,
                            http_done_fn done, void *userdata,
                            struct mg_connection **out_conn);

/* Detach callbacks and close an in-flight HTTP connection without invoking done/on_chunk. */
void http_client_abort(struct mg_connection *c);

/* Reset the streaming idle deadline only after real parsed output activity. */
void http_client_extend_timeout(struct mg_connection *c, int timeout_sec);

/* Set optional PEM CA bundle path from config (overridden by IOT_CLAW_TLS_CA_FILE). */
void http_client_set_ca_file(const char *path);

/* Initialize client TLS on a connected socket, setting SNI only for DNS hostnames (RFC 6066). */
void http_client_tls_init(struct mg_connection *c, const char *url);

/* Initialize client TLS with optional CA / client cert / client key PEM buffers (mTLS). */
void http_client_tls_init_mtls(struct mg_connection *c, const char *url,
                               const char *ca_pem, size_t ca_len,
                               const char *cert_pem, size_t cert_len,
                               const char *key_pem, size_t key_len);

/* Seed mongoose built-in TLS time from the host clock so HTTPS does not depend on SNTP. */
void http_client_init_tls_time(void);

/* Configure mongoose's IPv4 DNS resolver from /etc/resolv.conf (fallback 223.5.5.5). */
#define HTTP_DNS_MAX_SERVERS 4

struct http_dns_state {
    char active_url[64];
    char servers[HTTP_DNS_MAX_SERVERS][64];
    size_t count;
    size_t ns_index;
    uint64_t last_refresh_ms;
};

void http_client_init_dns(struct mg_mgr *mgr, struct http_dns_state *st);
void http_client_notify_dns_timeout(void);
void http_client_poll_dns(struct mg_mgr *mgr, struct http_dns_state *st);

#endif
