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
    struct openai_result result;
};

static void on_done(void *ud, struct openai_result result) {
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
    struct openai_result r = openai_parse_response(200, body, strlen(body));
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
    snprintf(cfg.tls_ca_file, sizeof(cfg.tls_ca_file), "/nonexistent/ca.pem");
    snprintf(cfg.model, sizeof(cfg.model), "mock");
    cfg.request_timeout_sec = 5;

    mg_log_set(MG_LL_ERROR);
    struct mg_mgr mgr;
    mg_mgr_init(&mgr);
    struct openai_provider *p = openai_create(&mgr, &cfg);
    TEST_ASSERT(p != NULL);

    cJSON *messages = make_messages();
    struct done_state st;
    memset(&st, 0, sizeof(st));
    TEST_ASSERT(openai_chat_async(p, messages, NULL, on_done, &st) == 0);
    TEST_ASSERT(wait_done(&mgr, &st, 3000) == 1);
    TEST_ASSERT(st.result.error == NULL);
    TEST_ASSERT(st.result.message != NULL);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(st.result.message, "content")), "pong") == 0);
    cJSON_Delete(st.result.message);
    cJSON_Delete(messages);
    mock_finish(&srv);
    TEST_ASSERT(strstr(srv.request, "POST /v1/chat/completions HTTP/1.1") == srv.request);
    TEST_ASSERT(strstr(srv.request, "Authorization: Bearer test-key") != NULL);

    openai_destroy(p);
    mg_mgr_free(&mgr);
}

static void test_async_http_500_and_timeout(void) {
    struct mock_server srv;
    mock_start(&srv, 500, "Internal Server Error", "{\"error\":\"server exploded\"}", 0);

    struct claw_config cfg;
    config_defaults(&cfg);
    snprintf(cfg.api_base, sizeof(cfg.api_base), "http://127.0.0.1:%d/v1", srv.port);
    snprintf(cfg.api_key, sizeof(cfg.api_key), "test-key");
    snprintf(cfg.tls_ca_file, sizeof(cfg.tls_ca_file), "/nonexistent/ca.pem");
    snprintf(cfg.model, sizeof(cfg.model), "mock");

    mg_log_set(MG_LL_ERROR);
    struct mg_mgr mgr;
    mg_mgr_init(&mgr);
    struct openai_provider *p = openai_create(&mgr, &cfg);
    TEST_ASSERT(p != NULL);
    cJSON *messages = make_messages();
    struct done_state st;
    memset(&st, 0, sizeof(st));
    TEST_ASSERT(openai_chat_async(p, messages, NULL, on_done, &st) == 0);
    TEST_ASSERT(wait_done(&mgr, &st, 3000) == 1);
    TEST_ASSERT(st.result.message == NULL);
    TEST_ASSERT(st.result.error != NULL && strstr(st.result.error, "HTTP 500") != NULL);
    free(st.result.error);
    mock_finish(&srv);
    cJSON_Delete(messages);
    openai_destroy(p);
    mg_mgr_free(&mgr);

    /* Timeout: 1s timeout against a 2s delayed response. */
    mock_start(&srv, 200, "OK", "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"late\"}}]}", 2000);
    config_defaults(&cfg);
    snprintf(cfg.api_base, sizeof(cfg.api_base), "http://127.0.0.1:%d/v1", srv.port);
    snprintf(cfg.api_key, sizeof(cfg.api_key), "test-key");
    snprintf(cfg.model, sizeof(cfg.model), "mock");
    cfg.request_timeout_sec = 1;
    mg_mgr_init(&mgr);
    p = openai_create(&mgr, &cfg);
    TEST_ASSERT(p != NULL);
    messages = make_messages();
    memset(&st, 0, sizeof(st));
    double start = now_ms();
    TEST_ASSERT(openai_chat_async(p, messages, NULL, on_done, &st) == 0);
    TEST_ASSERT(wait_done(&mgr, &st, 3500) == 1);
    double elapsed = now_ms() - start;
    TEST_ASSERT(elapsed < 3000.0);
    TEST_ASSERT(st.result.message == NULL);
    TEST_ASSERT(st.result.error != NULL);
    TEST_ASSERT(strstr(st.result.error, "timed out") != NULL);
    free(st.result.error);
    mock_finish(&srv);
    cJSON_Delete(messages);
    openai_destroy(p);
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

static void test_default_ca_resolution(void) {
    char dir[512];
    test_make_tmpdir(dir, sizeof(dir));
    char pem[700];
    snprintf(pem, sizeof(pem), "%s/test_ca.pem", dir);
    test_write_file(pem, "dummy");

    TEST_ASSERT(strcmp(http_client_resolve_ca_file("/explicit/ca.pem"), "/explicit/ca.pem") == 0);

    TEST_ASSERT(setenv("SSL_CERT_FILE", pem, 1) == 0);
    TEST_ASSERT(strcmp(http_client_resolve_ca_file(""), pem) == 0);
    TEST_ASSERT(strcmp(http_client_resolve_ca_file(NULL), pem) == 0);
    TEST_ASSERT(unsetenv("SSL_CERT_FILE") == 0);

    const char *sys = http_client_resolve_ca_file("");
    TEST_ASSERT(sys != NULL);
    TEST_ASSERT(access(sys, R_OK) == 0);
    test_remove_tree(dir);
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
    req.ca_file = "/nonexistent/ca.pem";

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

int main(void) {
    test_url_and_build_request();
    test_parse_response();
    test_async_http_roundtrip();
    test_async_http_500_and_timeout();
    test_tls_time_init();
    test_default_ca_resolution();
    test_max_recv_cap_and_truncation();
    test_generic_provider_vtable();
    printf("test_openai: OK\n");
    return 0;
}
