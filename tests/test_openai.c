#include "config.h"
#include "provider/openai.h"
#include "tests/test_util.h"
#include "utils/http_client.h"
#include "utils/mongoose.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>

static double now_ms(void) {
    struct timespec ts;
    TEST_ASSERT(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

struct mock_server {
    int listen_fd;
    int port;
    pthread_t thread;
    char response[8192];
    size_t response_len;
    int delay_ms;
    char request[16384];
    size_t request_len;
};

static void *mock_server_main(void *arg) {
    struct mock_server *s = (struct mock_server *)arg;
    int client = accept(s->listen_fd, NULL, NULL);
    if (client >= 0) {
        struct timeval tv = {2, 0};
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        size_t used = 0;
        while (used < sizeof(s->request) - 1) {
            ssize_t n = recv(client, s->request + used, sizeof(s->request) - 1 - used, 0);
            if (n <= 0) break;
            used += (size_t)n;
            s->request[used] = '\0';
            if (strstr(s->request, "\r\n\r\n")) break;
        }
        s->request_len = used;
        if (s->delay_ms > 0) usleep((useconds_t)s->delay_ms * 1000);
        if (s->response_len > 0) {
            ssize_t ignored = write(client, s->response, s->response_len);
            (void)ignored;
        }
        close(client);
    }
    return NULL;
}

static void mock_start(struct mock_server *s, int status, const char *status_text,
                       const char *body, int delay_ms) {
    memset(s, 0, sizeof(*s));
    s->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    TEST_ASSERT(s->listen_fd >= 0);
    int one = 1;
    setsockopt(s->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    TEST_ASSERT(bind(s->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t alen = sizeof(addr);
    TEST_ASSERT(getsockname(s->listen_fd, (struct sockaddr *)&addr, &alen) == 0);
    s->port = ntohs(addr.sin_port);
    TEST_ASSERT(listen(s->listen_fd, 1) == 0);

    char header[512];
    int hlen = snprintf(header, sizeof(header),
        "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
        status, status_text, strlen(body));
    TEST_ASSERT(hlen > 0 && (size_t)hlen < sizeof(header));
    size_t blen = strlen(body);
    TEST_ASSERT((size_t)hlen + blen < sizeof(s->response));
    memcpy(s->response, header, (size_t)hlen);
    memcpy(s->response + hlen, body, blen);
    s->response_len = (size_t)hlen + blen;
    s->delay_ms = delay_ms;
    TEST_ASSERT(pthread_create(&s->thread, NULL, mock_server_main, s) == 0);
}

static void mock_finish(struct mock_server *s) {
    TEST_ASSERT(pthread_join(s->thread, NULL) == 0);
    close(s->listen_fd);
}

struct done_state {
    int done;
    struct provider_result result;
};

static void on_done(void *ud, struct provider_result result) {
    struct done_state *s = (struct done_state *)ud;
    s->done = 1;
    s->result = result;
}

static int wait_done(struct mg_mgr *mgr, struct done_state *s, double timeout_ms) {
    double end = now_ms() + timeout_ms;
    while (!s->done && now_ms() < end) {
        mg_mgr_poll(mgr, 10);
    }
    return s->done;
}

static cJSON *make_messages(void) {
    cJSON *arr = cJSON_CreateArray();
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "role", "user");
    cJSON_AddStringToObject(msg, "content", "hi");
    cJSON_AddItemToArray(arr, msg);
    return arr;
}

static void test_url_and_build_request(void) {
    char *u = openai_chat_url("https://api.openai.com/v1");
    TEST_ASSERT(strcmp(u, "https://api.openai.com/v1/chat/completions") == 0);
    free(u);
    u = openai_chat_url("https://api.openai.com/v1/");
    TEST_ASSERT(strcmp(u, "https://api.openai.com/v1/chat/completions") == 0);
    free(u);
    u = openai_chat_url("http://127.0.0.1:1234/v1/chat/completions");
    TEST_ASSERT(strcmp(u, "http://127.0.0.1:1234/v1/chat/completions") == 0);
    free(u);

    cJSON *messages = make_messages();
    cJSON *req = openai_build_request("mock-model", messages, NULL);
    TEST_ASSERT(req != NULL);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(req, "model")), "mock-model") == 0);
    cJSON *msgs = cJSON_GetObjectItemCaseSensitive(req, "messages");
    TEST_ASSERT(cJSON_IsArray(msgs) && cJSON_GetArraySize(msgs) == 1);
    TEST_ASSERT(cJSON_GetObjectItemCaseSensitive(req, "tools") == NULL);
    TEST_ASSERT(cJSON_GetObjectItemCaseSensitive(req, "tool_choice") == NULL);
    cJSON_Delete(req);

    cJSON *tools = cJSON_CreateArray();
    cJSON *tool = cJSON_CreateObject();
    cJSON_AddStringToObject(tool, "type", "function");
    cJSON_AddItemToArray(tools, tool);
    req = openai_build_request("mock-model", messages, tools);
    TEST_ASSERT(req != NULL);
    cJSON *rtools = cJSON_GetObjectItemCaseSensitive(req, "tools");
    TEST_ASSERT(cJSON_IsArray(rtools) && cJSON_GetArraySize(rtools) == 1);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(req, "tool_choice")), "auto") == 0);
    cJSON_Delete(req);

    cJSON *empty_tools = cJSON_CreateArray();
    req = openai_build_request("mock-model", messages, empty_tools);
    TEST_ASSERT(cJSON_GetObjectItemCaseSensitive(req, "tools") == NULL);
    TEST_ASSERT(cJSON_GetObjectItemCaseSensitive(req, "tool_choice") == NULL);
    cJSON_Delete(req);
    cJSON_Delete(empty_tools);
    cJSON_Delete(tools);
    cJSON_Delete(messages);
}

static void test_parse_response(void) {
    const char *body = "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"pong\"}}]}";
    struct provider_result r = openai_parse_response(200, body, strlen(body));
    TEST_ASSERT(r.error == NULL);
    TEST_ASSERT(r.message != NULL);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(r.message, "role")), "assistant") == 0);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(r.message, "content")), "pong") == 0);
    cJSON_Delete(r.message);

    const char *tool_body =
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":null,\"tool_calls\":["
        "{\"id\":\"call_1\",\"type\":\"function\",\"function\":{\"name\":\"shell\",\"arguments\":\"{}\"}}]}}]}";
    r = openai_parse_response(200, tool_body, strlen(tool_body));
    TEST_ASSERT(r.error == NULL);
    TEST_ASSERT(r.message != NULL);
    cJSON *calls = cJSON_GetObjectItemCaseSensitive(r.message, "tool_calls");
    TEST_ASSERT(cJSON_IsArray(calls) && cJSON_GetArraySize(calls) == 1);
    cJSON *call = cJSON_GetArrayItem(calls, 0);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(call, "id")), "call_1") == 0);
    cJSON *fn = cJSON_GetObjectItemCaseSensitive(call, "function");
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(fn, "name")), "shell") == 0);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(fn, "arguments")), "{}") == 0);
    cJSON_Delete(r.message);

    const char *err_body = "{\"error\":{\"message\":\"server exploded\"}}";
    r = openai_parse_response(500, err_body, strlen(err_body));
    TEST_ASSERT(r.message == NULL);
    TEST_ASSERT(r.error != NULL && strstr(r.error, "HTTP 500") != NULL);
    free(r.error);

    const char *bad = "not json";
    r = openai_parse_response(200, bad, strlen(bad));
    TEST_ASSERT(r.message == NULL);
    TEST_ASSERT(r.error != NULL && strstr(r.error, "invalid JSON") != NULL);
    free(r.error);

    const char *empty = "{\"choices\":[]}";
    r = openai_parse_response(200, empty, strlen(empty));
    TEST_ASSERT(r.message == NULL);
    TEST_ASSERT(r.error != NULL && strstr(r.error, "missing assistant message") != NULL);
    free(r.error);
}

static void test_async_http_roundtrip(void) {
    struct mock_server srv;
    const char *body = "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"pong\"}}]}";
    mock_start(&srv, 200, "OK", body, 0);

    struct claw_config cfg;
    config_defaults(&cfg);
    snprintf(cfg.api_base, sizeof(cfg.api_base), "http://127.0.0.1:%d/v1", srv.port);
    snprintf(cfg.api_key, sizeof(cfg.api_key), "test-key");
    snprintf(cfg.model, sizeof(cfg.model), "mock");
    cfg.request_timeout_sec = 5;

    mg_log_set(MG_LL_ERROR);
    struct mg_mgr mgr;
    mg_mgr_init(&mgr);
    struct provider *p = provider_create_openai(&mgr, &cfg);
    TEST_ASSERT(p != NULL);

    cJSON *messages = make_messages();
    struct done_state st;
    memset(&st, 0, sizeof(st));
    TEST_ASSERT(provider_chat_async(p, messages, NULL, on_done, &st) == 0);
    TEST_ASSERT(wait_done(&mgr, &st, 3000) == 1);
    TEST_ASSERT(st.result.error == NULL);
    TEST_ASSERT(st.result.message != NULL);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(st.result.message, "content")), "pong") == 0);
    cJSON_Delete(st.result.message);
    cJSON_Delete(messages);
    mock_finish(&srv);
    TEST_ASSERT(strstr(srv.request, "POST /v1/chat/completions HTTP/1.1") == srv.request);
    TEST_ASSERT(strstr(srv.request, "Authorization: Bearer test-key") != NULL);

    provider_destroy(p);
    mg_mgr_free(&mgr);
}

static void test_disable_before_retry(void) {
    struct mock_server srv;
    mock_start(&srv, 503, "Unavailable", "{}", 0);
    struct claw_config cfg;
    config_defaults(&cfg);
    snprintf(cfg.api_base, sizeof(cfg.api_base), "http://127.0.0.1:%d/v1", srv.port);
    snprintf(cfg.api_key, sizeof(cfg.api_key), "test-key");
    config_sync_active_model(&cfg);

    struct mg_mgr mgr;
    mg_mgr_init(&mgr);
    struct provider *p = provider_create_openai(&mgr, &cfg);
    TEST_ASSERT(p != NULL);
    cJSON *messages = make_messages();
    struct done_state st = {0};
    TEST_ASSERT(provider_chat_async(p, messages, NULL, on_done, &st) == 0);
    /* Only the already queued request should reach the single-shot server. */
    cfg.models[0].enabled = 0;
    TEST_ASSERT(provider_openai_update(p, &cfg) == 0);
    TEST_ASSERT(wait_done(&mgr, &st, 3000));
    TEST_ASSERT(st.result.error && strstr(st.result.error, "failed to start HTTP retry"));
    free(st.result.error);
    cJSON_Delete(messages);
    mock_finish(&srv);
    TEST_ASSERT(srv.request_len > 0);
    provider_destroy(p);
    mg_mgr_free(&mgr);
}

static void test_async_http_500_and_timeout(void) {
    struct mock_server srv;
    mock_start(&srv, 500, "Internal Server Error", "{\"error\":\"server exploded\"}", 0);

    struct claw_config cfg;
    config_defaults(&cfg);
    snprintf(cfg.api_base, sizeof(cfg.api_base), "http://127.0.0.1:%d/v1", srv.port);
    snprintf(cfg.api_key, sizeof(cfg.api_key), "test-key");
    snprintf(cfg.model, sizeof(cfg.model), "mock");

    mg_log_set(MG_LL_ERROR);
    struct mg_mgr mgr;
    mg_mgr_init(&mgr);
    struct provider *p = provider_create_openai(&mgr, &cfg);
    TEST_ASSERT(p != NULL);
    cJSON *messages = make_messages();
    struct done_state st;
    memset(&st, 0, sizeof(st));
    TEST_ASSERT(provider_chat_async(p, messages, NULL, on_done, &st) == 0);
    TEST_ASSERT(wait_done(&mgr, &st, 3000) == 1);
    TEST_ASSERT(st.result.message == NULL);
    TEST_ASSERT(st.result.error != NULL && strstr(st.result.error, "HTTP 500") != NULL);
    free(st.result.error);
    mock_finish(&srv);
    cJSON_Delete(messages);
    provider_destroy(p);
    mg_mgr_free(&mgr);

    /* Timeout: 1s timeout against a 2s delayed response. */
    mock_start(&srv, 200, "OK", "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"late\"}}]}", 2000);
    config_defaults(&cfg);
    snprintf(cfg.api_base, sizeof(cfg.api_base), "http://127.0.0.1:%d/v1", srv.port);
    snprintf(cfg.api_key, sizeof(cfg.api_key), "test-key");
    snprintf(cfg.model, sizeof(cfg.model), "mock");
    cfg.request_timeout_sec = 1;
    mg_mgr_init(&mgr);
    p = provider_create_openai(&mgr, &cfg);
    TEST_ASSERT(p != NULL);
    messages = make_messages();
    memset(&st, 0, sizeof(st));
    double start = now_ms();
    TEST_ASSERT(provider_chat_async(p, messages, NULL, on_done, &st) == 0);
    TEST_ASSERT(wait_done(&mgr, &st, 3500) == 1);
    double elapsed = now_ms() - start;
    TEST_ASSERT(elapsed < 3000.0);
    TEST_ASSERT(st.result.message == NULL);
    TEST_ASSERT(st.result.error != NULL);
    TEST_ASSERT(strstr(st.result.error, "timed out") != NULL);
    free(st.result.error);
    mock_finish(&srv);
    cJSON_Delete(messages);
    provider_destroy(p);
    mg_mgr_free(&mgr);
}

struct raw_http_state {
    int done;
    int status;
    size_t len;
    int truncated;
    char *body;
    char *error;
};

static void on_raw_http_done(void *ud, const struct http_response *resp) {
    struct raw_http_state *st = (struct raw_http_state *)ud;
    st->done = 1;
    st->status = resp->status;
    st->len = resp->body_len;
    st->truncated = resp->truncated;
    if (resp->body) {
        st->body = (char *)malloc(resp->body_len + 1);
        if (st->body) {
            memcpy(st->body, resp->body, resp->body_len);
            st->body[resp->body_len] = '\0';
        }
    }
    if (resp->error) st->error = strdup(resp->error);
}

static void test_tls_time_init(void) {
    mg_boot_timestamp_ms = 0;
    http_client_init_tls_time();
    TEST_ASSERT(mg_boot_timestamp_ms != 0);
    uint64_t now_ms = mg_now();
    uint64_t wall_ms = (uint64_t)time(NULL) * 1000ULL;
    uint64_t diff = now_ms > wall_ms ? now_ms - wall_ms : wall_ms - now_ms;
    TEST_ASSERT(diff < 5000);
}

static void test_max_recv_cap_and_truncation(void) {
    TEST_ASSERT(MG_MAX_RECV_SIZE > 4UL * 1024UL * 1024UL);

    struct mock_server srv;
    const char *body = "{\"long\":\"abcdefghijklmnopqrstuvwxyz0123456789\"}";
    mock_start(&srv, 200, "OK", body, 0);

    struct mg_mgr mgr;
    mg_log_set(MG_LL_ERROR);
    mg_mgr_init(&mgr);
    char url[256];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/v1/data", srv.port);
    struct http_request req;
    memset(&req, 0, sizeof(req));
    req.method = "GET";
    req.url = url;
    req.headers = "";
    req.timeout_sec = 5;
    req.max_response_bytes = 16;

    struct raw_http_state st;
    memset(&st, 0, sizeof(st));
    TEST_ASSERT(http_request_async(&mgr, &req, on_raw_http_done, &st) == 0);
    double deadline = now_ms() + 3000;
    while (!st.done && now_ms() < deadline) mg_mgr_poll(&mgr, 10);
    TEST_ASSERT(st.done == 1);
    TEST_ASSERT(st.error == NULL);
    TEST_ASSERT(st.status == 200);
    TEST_ASSERT(st.truncated == 1);
    TEST_ASSERT(st.len == 16);
    TEST_ASSERT(st.body != NULL && strncmp(st.body, "{\"long\":\"abcdefg", 16) == 0);
    free(st.body);
    free(st.error);
    mock_finish(&srv);
    mg_mgr_free(&mgr);
}

struct provider_done_state {
    int done;
    struct provider_result result;
};

static void on_provider_done(void *ud, struct provider_result result) {
    struct provider_done_state *s = (struct provider_done_state *)ud;
    s->done = 1;
    s->result = result;
}

static void test_generic_provider_vtable(void) {
    struct mock_server srv;
    const char *body = "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"via-vtable\"}}]}";
    mock_start(&srv, 200, "OK", body, 0);

    struct claw_config cfg;
    config_defaults(&cfg);
    snprintf(cfg.api_base, sizeof(cfg.api_base), "http://127.0.0.1:%d/v1", srv.port);
    snprintf(cfg.api_key, sizeof(cfg.api_key), "vtable-key");
    snprintf(cfg.model, sizeof(cfg.model), "mock");

    mg_log_set(MG_LL_ERROR);
    struct mg_mgr mgr;
    mg_mgr_init(&mgr);
    struct provider *p = provider_create_openai(&mgr, &cfg);
    TEST_ASSERT(p != NULL);
    TEST_ASSERT(p->ops != NULL && strcmp(p->ops->name, "openai") == 0);

    cJSON *messages = make_messages();
    struct provider_done_state st;
    memset(&st, 0, sizeof(st));
    TEST_ASSERT(provider_chat_async(p, messages, NULL, on_provider_done, &st) == 0);
    double deadline = now_ms() + 3000;
    while (!st.done && now_ms() < deadline) mg_mgr_poll(&mgr, 10);
    TEST_ASSERT(st.done == 1);
    TEST_ASSERT(st.result.error == NULL);
    TEST_ASSERT(st.result.message != NULL);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(st.result.message, "content")),
                       "via-vtable") == 0);
    cJSON_Delete(st.result.message);
    cJSON_Delete(messages);
    mock_finish(&srv);
    provider_destroy(p);
    mg_mgr_free(&mgr);
}

struct stream_state {
    int done;
    int delta_calls;
    char acc[1024];
    struct provider_result result;
};

static void on_stream_delta(void *ud, const char *delta, size_t len) {
    struct stream_state *s = (struct stream_state *)ud;
    s->delta_calls++;
    size_t cur = strlen(s->acc);
    if (cur + len < sizeof(s->acc)) {
        memcpy(s->acc + cur, delta, len);
        s->acc[cur + len] = '\0';
    }
}

static void on_stream_done(void *ud, struct provider_result result) {
    struct stream_state *s = (struct stream_state *)ud;
    s->done = 1;
    s->result = result;
}

static void mock_start_raw(struct mock_server *s, const char *raw_response) {
    memset(s, 0, sizeof(*s));
    s->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    TEST_ASSERT(s->listen_fd >= 0);
    int one = 1;
    setsockopt(s->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    TEST_ASSERT(bind(s->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t alen = sizeof(addr);
    TEST_ASSERT(getsockname(s->listen_fd, (struct sockaddr *)&addr, &alen) == 0);
    s->port = ntohs(addr.sin_port);
    TEST_ASSERT(listen(s->listen_fd, 1) == 0);

    size_t len = strlen(raw_response);
    TEST_ASSERT(len < sizeof(s->response));
    memcpy(s->response, raw_response, len);
    s->response_len = len;
    TEST_ASSERT(pthread_create(&s->thread, NULL, mock_server_main, s) == 0);
}

static void test_sse_streaming_text_and_tool_calls(void) {
    /* 1. Chunked SSE text streaming */
    const char *c1 = "data: {\"choices\":[{\"delta\":{\"role\":\"assistant\",\"content\":\"Hel\"}}]}\n\n";
    const char *c2 = "data: {\"choices\":[{\"delta\":{\"content\":\"lo!\"}}]}\n\ndata: [DONE]\n\n";
    char raw[4096];
    snprintf(raw, sizeof(raw),
             "HTTP/1.1 200 OK\r\n"
             "Content-Type: text/event-stream\r\n"
             "Transfer-Encoding: chunked\r\n"
             "Connection: close\r\n\r\n"
             "%zx\r\n%s\r\n"
             "%zx\r\n%s\r\n"
             "0\r\n\r\n",
             strlen(c1), c1, strlen(c2), c2);

    struct mock_server srv;
    mock_start_raw(&srv, raw);

    struct claw_config cfg;
    config_defaults(&cfg);
    snprintf(cfg.api_base, sizeof(cfg.api_base), "http://127.0.0.1:%d/v1", srv.port);
    snprintf(cfg.api_key, sizeof(cfg.api_key), "stream-key");
    snprintf(cfg.model, sizeof(cfg.model), "mock");

    mg_log_set(MG_LL_ERROR);
    struct mg_mgr mgr;
    mg_mgr_init(&mgr);
    struct provider *p = provider_create_openai(&mgr, &cfg);
    TEST_ASSERT(p != NULL);

    cJSON *messages = make_messages();
    struct stream_state st;
    memset(&st, 0, sizeof(st));
    TEST_ASSERT(provider_chat_stream_async(p, messages, NULL, on_stream_delta, on_stream_done, &st) == 0);
    double deadline = now_ms() + 3000;
    while (!st.done && now_ms() < deadline) mg_mgr_poll(&mgr, 10);
    TEST_ASSERT(st.done == 1);
    TEST_ASSERT(st.result.error == NULL);
    TEST_ASSERT(st.delta_calls == 2);
    TEST_ASSERT(strcmp(st.acc, "Hello!") == 0);
    TEST_ASSERT(st.result.message != NULL);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(st.result.message, "content")),
                       "Hello!") == 0);
    cJSON_Delete(st.result.message);
    mock_finish(&srv);
    provider_destroy(p);
    mg_mgr_free(&mgr);

    /* 2. SSE streaming tool_calls accumulation */
    const char *t1 = "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_s1\",\"type\":\"function\",\"function\":{\"name\":\"text_stats\",\"arguments\":\"{\\\"text\\\":\"}}]}}]}\n\n";
    const char *t2 = "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"\\\"hi\\\"}\"}}]}}]}\n\ndata: [DONE]\n\n";
    snprintf(raw, sizeof(raw),
             "HTTP/1.1 200 OK\r\n"
             "Content-Type: text/event-stream\r\n"
             "Transfer-Encoding: chunked\r\n"
             "Connection: close\r\n\r\n"
             "%zx\r\n%s\r\n"
             "%zx\r\n%s\r\n"
             "0\r\n\r\n",
             strlen(t1), t1, strlen(t2), t2);
    mock_start_raw(&srv, raw);
    snprintf(cfg.api_base, sizeof(cfg.api_base), "http://127.0.0.1:%d/v1", srv.port);
    mg_mgr_init(&mgr);
    p = provider_create_openai(&mgr, &cfg);
    memset(&st, 0, sizeof(st));
    TEST_ASSERT(provider_chat_stream_async(p, messages, NULL, on_stream_delta, on_stream_done, &st) == 0);
    deadline = now_ms() + 3000;
    while (!st.done && now_ms() < deadline) mg_mgr_poll(&mgr, 10);
    TEST_ASSERT(st.done == 1);
    TEST_ASSERT(st.result.error == NULL);
    TEST_ASSERT(st.delta_calls == 0);
    cJSON *tcs = cJSON_GetObjectItemCaseSensitive(st.result.message, "tool_calls");
    TEST_ASSERT(cJSON_IsArray(tcs) && cJSON_GetArraySize(tcs) == 1);
    cJSON *tc0 = cJSON_GetArrayItem(tcs, 0);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(tc0, "id")), "call_s1") == 0);
    cJSON *fn = cJSON_GetObjectItemCaseSensitive(tc0, "function");
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(fn, "name")), "text_stats") == 0);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(fn, "arguments")), "{\"text\":\"hi\"}") == 0);
    cJSON_Delete(st.result.message);
    cJSON_Delete(messages);
    mock_finish(&srv);
    provider_destroy(p);
    mg_mgr_free(&mgr);
}

struct keepalive_server {
    int listen_fd;
    int port;
    pthread_t thread;
    int send_tokens;
    int failed;
};

static void send_all_bytes(int fd, const char *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, data + off, len - off, MSG_NOSIGNAL);
        if (n <= 0) return;
        off += (size_t)n;
    }
}

static void *keepalive_server_main(void *arg) {
    struct keepalive_server *s = (struct keepalive_server *)arg;
    int client = accept(s->listen_fd, NULL, NULL);
    if (client < 0) {
        s->failed = 1;
        return NULL;
    }
    struct timeval tv = {2, 0};
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char req[4096];
    size_t used = 0;
    while (used < sizeof(req) - 1) {
        ssize_t n = recv(client, req + used, sizeof(req) - 1 - used, 0);
        if (n <= 0) break;
        used += (size_t)n;
        req[used] = '\0';
        if (strstr(req, "\r\n\r\n")) break;
    }
    const char *headers =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Connection: close\r\n\r\n";
    send_all_bytes(client, headers, strlen(headers));
    const char *comments = ": keepalive\n\n";
    const char *tokens[] = {
        "data: {\"choices\":[{\"delta\":{\"content\":\"A\"}}]}\n\n",
        "data: {\"choices\":[{\"delta\":{\"content\":\"B\"}}]}\n\n",
        "data: {\"choices\":[{\"delta\":{\"content\":\"C\"}}]}\n\n",
        "data: [DONE]\n\n",
    };
    for (int i = 0; i < 8; i++) {
        usleep(250 * 1000);
        const char *payload = s->send_tokens ? tokens[i < 4 ? i : 3] : comments;
        if (s->send_tokens && i >= 4) break;
        char chunk[512];
        int n = snprintf(chunk, sizeof(chunk), "%zx\r\n%s\r\n", strlen(payload), payload);
        if (n > 0 && (size_t)n < sizeof(chunk)) send_all_bytes(client, chunk, (size_t)n);
    }
    if (s->send_tokens) {
        const char *last = tokens[3];
        char chunk[512];
        int n = snprintf(chunk, sizeof(chunk), "%zx\r\n%s\r\n", strlen(last), last);
        if (n > 0 && (size_t)n < sizeof(chunk)) send_all_bytes(client, chunk, (size_t)n);
    }
    send_all_bytes(client, "0\r\n\r\n", 5);
    close(client);
    return NULL;
}

static void keepalive_server_start(struct keepalive_server *s, int send_tokens) {
    memset(s, 0, sizeof(*s));
    s->send_tokens = send_tokens;
    s->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    TEST_ASSERT(s->listen_fd >= 0);
    int one = 1;
    setsockopt(s->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    TEST_ASSERT(bind(s->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t alen = sizeof(addr);
    TEST_ASSERT(getsockname(s->listen_fd, (struct sockaddr *)&addr, &alen) == 0);
    s->port = ntohs(addr.sin_port);
    TEST_ASSERT(listen(s->listen_fd, 1) == 0);
    TEST_ASSERT(pthread_create(&s->thread, NULL, keepalive_server_main, s) == 0);
}

static void keepalive_server_finish(struct keepalive_server *s) {
    TEST_ASSERT(pthread_join(s->thread, NULL) == 0);
    close(s->listen_fd);
}

static void test_sse_keepalive_timeout_and_activity_extension(void) {
    struct claw_config cfg;
    config_defaults(&cfg);
    snprintf(cfg.api_key, sizeof(cfg.api_key), "test-key");
    snprintf(cfg.model, sizeof(cfg.model), "mock");
    cfg.request_timeout_sec = 1;

    /* Keepalive comments alone must not keep a stalled stream alive forever. */
    struct keepalive_server srv;
    keepalive_server_start(&srv, 0);
    struct mg_mgr mgr;
    mg_log_set(MG_LL_ERROR);
    mg_mgr_init(&mgr);
    snprintf(cfg.api_base, sizeof(cfg.api_base), "http://127.0.0.1:%d/v1", srv.port);
    struct provider *p = provider_create_openai(&mgr, &cfg);
    TEST_ASSERT(p != NULL);
    cJSON *messages = make_messages();
    struct stream_state st;
    memset(&st, 0, sizeof(st));
    double start = now_ms();
    TEST_ASSERT(provider_chat_stream_async(p, messages, NULL, on_stream_delta, on_stream_done, &st) == 0);
    double end = now_ms() + 1800;
    while (!st.done && now_ms() < end) mg_mgr_poll(&mgr, 10);
    double elapsed = now_ms() - start;
    TEST_ASSERT(st.done == 1);
    TEST_ASSERT(st.result.error != NULL);
    TEST_ASSERT(strstr(st.result.error, "timed out") != NULL);
    TEST_ASSERT(elapsed < 1700.0);
    free(st.result.error);
    cJSON_Delete(st.result.message);
    keepalive_server_finish(&srv);
    provider_destroy(p);
    mg_mgr_free(&mgr);

    /* Real model delta tokens extend the idle timeout (up to the hard cap). */
    keepalive_server_start(&srv, 1);
    mg_mgr_init(&mgr);
    snprintf(cfg.api_base, sizeof(cfg.api_base), "http://127.0.0.1:%d/v1", srv.port);
    p = provider_create_openai(&mgr, &cfg);
    TEST_ASSERT(p != NULL);
    memset(&st, 0, sizeof(st));
    TEST_ASSERT(provider_chat_stream_async(p, messages, NULL, on_stream_delta, on_stream_done, &st) == 0);
    end = now_ms() + 4000;
    while (!st.done && now_ms() < end) mg_mgr_poll(&mgr, 10);
    TEST_ASSERT(st.done == 1);
    TEST_ASSERT(st.result.error == NULL);
    TEST_ASSERT(strcmp(st.acc, "ABC") == 0);
    cJSON_Delete(st.result.message);
    cJSON_Delete(messages);
    keepalive_server_finish(&srv);
    provider_destroy(p);
    mg_mgr_free(&mgr);
}

static void noop_chunk(void *ud, const char *data, size_t len) {
    (void)ud;
    (void)data;
    (void)len;
}

static void test_chunked_sse_overflow_same_read(void) {
    /* Chunked SSE exceeding max_response_bytes with 0\r\n\r\n in the same read must return error. */
    const char *chunk = "data: {\"choices\":[{\"delta\":{\"content\":\"0123456789abcdef0123456789abcdef0123456789abcdef\"}}]}\n\n";
    char raw[1024];
    snprintf(raw, sizeof(raw),
             "HTTP/1.1 200 OK\r\n"
             "Content-Type: text/event-stream\r\n"
             "Transfer-Encoding: chunked\r\n"
             "Connection: close\r\n\r\n"
             "%zx\r\n%s\r\n"
             "0\r\n\r\n",
             strlen(chunk), chunk);
    struct mock_server srv;
    mock_start_raw(&srv, raw);

    struct mg_mgr mgr;
    mg_log_set(MG_LL_ERROR);
    mg_mgr_init(&mgr);
    char url[256];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/v1/chat/completions", srv.port);
    struct http_request req;
    memset(&req, 0, sizeof(req));
    req.method = "POST";
    req.url = url;
    req.headers = "";
    req.timeout_sec = 5;
    req.max_response_bytes = 64;
    req.on_chunk = noop_chunk;

    struct raw_http_state st;
    memset(&st, 0, sizeof(st));
    TEST_ASSERT(http_request_async(&mgr, &req, on_raw_http_done, &st) == 0);
    double deadline = now_ms() + 3000;
    while (!st.done && now_ms() < deadline) mg_mgr_poll(&mgr, 10);
    TEST_ASSERT(st.done == 1);
    TEST_ASSERT(st.error != NULL);
    TEST_ASSERT(strstr(st.error, "exceeded max size") != NULL);
    free(st.body);
    free(st.error);
    mock_finish(&srv);
    mg_mgr_free(&mgr);
}

static void test_chunked_sse_malformed_and_conflicting_cl(void) {
    /* 1. Negative chunk size must be rejected as invalid chunked encoding. */
    const char *bad_neg =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Connection: close\r\n\r\n"
        "-1\r\nabc\r\n0\r\n\r\n";
    /* 2. Conflicting Content-Length with Transfer-Encoding: chunked must ignore Content-Length
     *    and still fail when final 0\r\n\r\n chunk is missing. */
    const char *bad_cl_te =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Content-Length: 5\r\n"
        "Connection: close\r\n\r\n"
        "5\r\nhello\r\n";

    const char *cases[] = {bad_neg, bad_cl_te};
    for (size_t i = 0; i < 2; i++) {
        struct mock_server srv;
        mock_start_raw(&srv, cases[i]);
        struct mg_mgr mgr;
        mg_log_set(MG_LL_ERROR);
        mg_mgr_init(&mgr);
        char url[256];
        snprintf(url, sizeof(url), "http://127.0.0.1:%d/v1/chat/completions", srv.port);
        struct http_request req;
        memset(&req, 0, sizeof(req));
        req.method = "POST";
        req.url = url;
        req.headers = "";
        req.timeout_sec = 5;
        req.max_response_bytes = 4096;
        req.on_chunk = noop_chunk;

        struct raw_http_state st;
        memset(&st, 0, sizeof(st));
        TEST_ASSERT(http_request_async(&mgr, &req, on_raw_http_done, &st) == 0);
        double deadline = now_ms() + 3000;
        while (!st.done && now_ms() < deadline) mg_mgr_poll(&mgr, 10);
        TEST_ASSERT(st.done == 1);
        TEST_ASSERT(st.error != NULL);
        free(st.body);
        free(st.error);
        mock_finish(&srv);
        mg_mgr_free(&mgr);
    }
    /* 3. Non-streaming response declaring a huge or overflowing Content-Length is rejected early. */
    {
        const char *huge_cases[] = {
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: application/json\r\n"
            "Content-Length: 1000000\r\n"
            "Connection: close\r\n\r\n"
            "{\"partial\":true}",
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: application/json\r\n"
            "Content-Length: 99999999999999999999999\r\n"
            "Connection: close\r\n\r\n"
            "{\"partial\":true}",
        };
        for (size_t i = 0; i < 2; i++) {
            struct mock_server srv;
            mock_start_raw(&srv, huge_cases[i]);
            struct mg_mgr mgr;
            mg_log_set(MG_LL_ERROR);
            mg_mgr_init(&mgr);
            char url[256];
            snprintf(url, sizeof(url), "http://127.0.0.1:%d/v1/chat/completions", srv.port);
            struct http_request req;
            memset(&req, 0, sizeof(req));
            req.method = "POST";
            req.url = url;
            req.headers = "";
            req.timeout_sec = 5;
            req.max_response_bytes = 64;

            struct raw_http_state st;
            memset(&st, 0, sizeof(st));
            TEST_ASSERT(http_request_async(&mgr, &req, on_raw_http_done, &st) == 0);
            double deadline = now_ms() + 3000;
            while (!st.done && now_ms() < deadline) mg_mgr_poll(&mgr, 10);
            TEST_ASSERT(st.done == 1);
            TEST_ASSERT(st.error != NULL);
            if (i == 0) TEST_ASSERT(strstr(st.error, "exceeded max size") != NULL);
            free(st.body);
            free(st.error);
            mock_finish(&srv);
            mg_mgr_free(&mgr);
        }
    }
}

static void test_ipv6_tls_init_scope(void) {
    struct mg_mgr mgr;
    mg_log_set(MG_LL_ERROR);
    mg_mgr_init(&mgr);
    struct mg_connection c;
    memset(&c, 0, sizeof(c));
    c.mgr = &mgr;
    c.is_tls = 1;
    http_client_tls_init_mtls(&c, "https://[::1]:8443/v1/chat/completions",
                              NULL, 0, NULL, 0, NULL, 0);
    mg_tls_free(&c);
    mg_mgr_free(&mgr);
}

int main(void) {
    test_url_and_build_request();
    test_parse_response();
    test_async_http_roundtrip();
    test_async_http_500_and_timeout();
    test_disable_before_retry();
    test_tls_time_init();
    test_ipv6_tls_init_scope();
    test_max_recv_cap_and_truncation();
    test_generic_provider_vtable();
    test_sse_streaming_text_and_tool_calls();
    test_sse_keepalive_timeout_and_activity_extension();
    test_chunked_sse_overflow_same_read();
    test_chunked_sse_malformed_and_conflicting_cl();
    printf("test_openai: OK\n");
    return 0;
}
