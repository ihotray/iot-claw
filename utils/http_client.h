#ifndef CLAW_HTTP_CLIENT_H
#define CLAW_HTTP_CLIENT_H

#include <stddef.h>

#include "utils/mongoose.h"

struct http_request {
    const char *method;
    const char *url;
    const char *headers;
    const char *body;
    size_t body_len;
    int timeout_sec;
    size_t max_response_bytes;
    const char *ca_file;
    const char *ca_data; /* optional pre-loaded PEM bundle; avoids re-reading ca_file per request */
};

struct http_response {
    int status;
    char *body;
    size_t body_len;
    int truncated;
    char *error;
};

typedef void (*http_done_fn)(void *userdata, const struct http_response *response);

int http_request_async(struct mg_mgr *mgr, const struct http_request *req,
                       http_done_fn done, void *userdata);

/* Seed mongoose built-in TLS time from the host clock so HTTPS does not depend on SNTP. */
void http_client_init_tls_time(void);

/* Resolve CA file: explicit configured path, else SSL_CERT_FILE, else common system bundle paths. */
const char *http_client_resolve_ca_file(const char *configured);

/* Load resolved CA bundle PEM into a heap string owned by the caller. */
char *http_client_load_ca_bundle(const char *configured, char *err, size_t errlen);

#endif
