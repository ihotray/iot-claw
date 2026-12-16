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

/* Reset the streaming idle deadline only after real parsed output activity. */
void http_client_extend_timeout(struct mg_connection *c, int timeout_sec);

/* Seed mongoose built-in TLS time from the host clock so HTTPS does not depend on SNTP. */
void http_client_init_tls_time(void);

/* Configure mongoose's IPv4 DNS resolver from /etc/resolv.conf instead of hardcoded 8.8.8.8. */
void http_client_init_dns(struct mg_mgr *mgr, char *buf, size_t buflen);

#endif
