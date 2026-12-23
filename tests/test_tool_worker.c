#include "extension/tool_worker.h"
#include "extension/tools.h"
#include "tests/test_util.h"
#include "utils/fs_util.h"
#include "utils/mongoose.h"

#include <pthread.h>
#include <time.h>

static double now_ms(void) {
    struct timespec ts;
    TEST_ASSERT(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

#ifndef CLAW_ENABLE_LUA
#define CLAW_ENABLE_LUA 1
#endif

#if CLAW_ENABLE_LUA
static void install_repo_tool(const char *ws, const char *name) {
    char dir[700], src[700], dst[800];
    snprintf(dir, sizeof(dir), "%s/tools", ws);
    TEST_ASSERT(fs_mkdir_p(dir) == 0);
    snprintf(src, sizeof(src), "workspace/tools/%s.lua", name);
    FILE *in = fopen(src, "rb");
    TEST_ASSERT(in != NULL);
    snprintf(dst, sizeof(dst), "%s/%s.lua", dir, name);
    FILE *out = fopen(dst, "wb");
    TEST_ASSERT(out != NULL);
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        TEST_ASSERT(fwrite(buf, 1, n, out) == n);
    }
    fclose(in);
    fclose(out);
}
#endif

static void setup_cfg(struct claw_config *cfg, const char *ws) {
    config_defaults(cfg);
    snprintf(cfg->workspace, sizeof(cfg->workspace), "%s", ws);
    snprintf(cfg->shell.cwd, sizeof(cfg->shell.cwd), "%s", ws);
    cfg->shell.timeout_sec = 5;
    cfg->shell.max_output_bytes = 65536;
}

struct cb_state {
    int calls;
    int is_error;
    int on_main_thread;
    char *result;
    pthread_t main_tid;
};

static void init_state(struct cb_state *st) {
    memset(st, 0, sizeof(*st));
    st->main_tid = pthread_self();
}

static void free_state(struct cb_state *st) {
    free(st->result);
    st->result = NULL;
}

static void on_done(void *ud, int is_error, const char *result) {
    struct cb_state *st = (struct cb_state *)ud;
    st->calls++;
    st->is_error = is_error;
    st->on_main_thread = pthread_equal(pthread_self(), st->main_tid) ? 1 : 0;
    free(st->result);
    st->result = strdup(result ? result : "");
}

static int run_until(struct mg_mgr *mgr, struct cb_state *st, int target, double timeout_ms) {
    double deadline = now_ms() + timeout_ms;
    while (st->calls < target && now_ms() < deadline) {
        mg_mgr_poll(mgr, 10);
    }
    return st->calls;
}

static void test_text_stats_and_shell(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
#if CLAW_ENABLE_LUA
    install_repo_tool(ws, "text_stats");
#endif
    struct claw_config cfg;
    setup_cfg(&cfg, ws);
    struct tool_registry *reg = tools_load(&cfg);
    TEST_ASSERT(reg != NULL);

    struct mg_mgr mgr;
    mg_mgr_init(&mgr);
    struct tool_executor *ex = tool_executor_create(&mgr, reg);
    TEST_ASSERT(ex != NULL);

    struct cb_state st;
    cJSON *parsed = NULL;
#if CLAW_ENABLE_LUA
    init_state(&st);
    TEST_ASSERT(tool_executor_run(ex, "text_stats", "{\"text\":\"hello\"}", on_done, &st) == 0);
    TEST_ASSERT(run_until(&mgr, &st, 1, 3000) == 1);
    TEST_ASSERT(st.calls == 1);
    TEST_ASSERT(st.on_main_thread == 1);
    TEST_ASSERT(st.is_error == 0);
    parsed = cJSON_Parse(st.result);
    TEST_ASSERT(parsed != NULL);
    TEST_ASSERT(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(parsed, "words")) == 1);
    TEST_ASSERT(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(parsed, "chars")) == 5);
    cJSON_Delete(parsed);
    mg_mgr_poll(&mgr, 20);
    TEST_ASSERT(st.calls == 1);
    free_state(&st);
#endif

    init_state(&st);
    TEST_ASSERT(tool_executor_run(ex, "shell", "{\"command\":\"printf ok\"}", on_done, &st) == 0);
    TEST_ASSERT(run_until(&mgr, &st, 1, 3000) == 1);
    TEST_ASSERT(st.is_error == 0);
    TEST_ASSERT(st.on_main_thread == 1);
    parsed = cJSON_Parse(st.result);
    TEST_ASSERT(parsed != NULL);
    TEST_ASSERT(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(parsed, "exit_code")) == 0);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(parsed, "stdout")), "ok") == 0);
    cJSON_Delete(parsed);
    free_state(&st);

    struct security_config *sec = &cfg.security;
    strcpy(sec->channels_role[0], "mqtt=admin");
    sec->channels_role_count = 1;
    strcpy(sec->commands_allow[0], "printf");
    sec->commands_allow_count = 1;
    strcpy(sec->commands_user_allow[0], "echo status");
    sec->commands_user_allow_count = 1;
    tools_update_security(reg, NULL, sec);
    struct cb_state admin, user;
    init_state(&admin);
    init_state(&user);
    const char *args = "{\"command\":\"printf ok\",\"channel\":\"mqtt\"}";
    TEST_ASSERT(tool_executor_run_channel(ex, "mqtt", "shell", args, on_done, &admin, NULL) == 0);
    TEST_ASSERT(tool_executor_run_channel(ex, "wechat", "shell", args, on_done, &user, NULL) == 0);
    TEST_ASSERT(run_until(&mgr, &admin, 1, 3000) && !admin.is_error);
    TEST_ASSERT(run_until(&mgr, &user, 1, 3000) && user.is_error);
    free_state(&admin);
    free_state(&user);

    tool_executor_destroy(ex);
    tools_destroy(reg);
    mg_mgr_free(&mgr);
    test_remove_tree(ws);
}

static void test_large_result_and_concurrent_jobs(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    struct claw_config cfg;
    setup_cfg(&cfg, ws);
    struct tool_registry *reg = tools_load(&cfg);
    TEST_ASSERT(reg != NULL);

    struct mg_mgr mgr;
    mg_mgr_init(&mgr);
    struct tool_executor *ex = tool_executor_create(&mgr, reg);
    TEST_ASSERT(ex != NULL);

    struct cb_state st;
    init_state(&st);
    const char *large_args = "{\"command\":\"head -c 100000 /dev/zero | tr '\\\\0' a\"}";
    TEST_ASSERT(tool_executor_run(ex, "shell", large_args, on_done, &st) == 0);
    TEST_ASSERT(run_until(&mgr, &st, 1, 3000) == 1);
    TEST_ASSERT(st.calls == 1);
    TEST_ASSERT(strlen(st.result) > 60000);
    cJSON *parsed = cJSON_Parse(st.result);
    TEST_ASSERT(parsed != NULL);
    TEST_ASSERT(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(parsed, "truncated")));
    cJSON_Delete(parsed);
    free_state(&st);

    struct cb_state s1, s2;
    init_state(&s1);
    init_state(&s2);
    TEST_ASSERT(tool_executor_run(ex, "shell", "{\"command\":\"printf one\"}", on_done, &s1) == 0);
    TEST_ASSERT(tool_executor_run(ex, "shell", "{\"command\":\"printf two\"}", on_done, &s2) == 0);
    double deadline = now_ms() + 3000;
    while ((s1.calls < 1 || s2.calls < 1) && now_ms() < deadline) {
        mg_mgr_poll(&mgr, 10);
    }
    TEST_ASSERT(s1.calls == 1);
    TEST_ASSERT(s2.calls == 1);
    cJSON *p1 = cJSON_Parse(s1.result);
    cJSON *p2 = cJSON_Parse(s2.result);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(p1, "stdout")), "one") == 0);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(p2, "stdout")), "two") == 0);
    cJSON_Delete(p1);
    cJSON_Delete(p2);
    free_state(&s1);
    free_state(&s2);

    tool_executor_destroy(ex);
    tools_destroy(reg);
    mg_mgr_free(&mgr);
    test_remove_tree(ws);
}

static void test_unknown_tool_and_destroy_waits(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    struct claw_config cfg;
    setup_cfg(&cfg, ws);
    struct tool_registry *reg = tools_load(&cfg);
    TEST_ASSERT(reg != NULL);

    struct mg_mgr mgr;
    mg_mgr_init(&mgr);
    struct tool_executor *ex = tool_executor_create(&mgr, reg);
    TEST_ASSERT(ex != NULL);

    struct cb_state st;
    init_state(&st);
    TEST_ASSERT(tool_executor_run(ex, "nope", "{}", on_done, &st) == -1);
    mg_mgr_poll(&mgr, 30);
    TEST_ASSERT(st.calls == 0);
    free_state(&st);

    init_state(&st);
    TEST_ASSERT(tool_executor_run(ex, "shell", "{\"command\":\"sleep 1\"}", on_done, &st) == 0);
    double start = now_ms();
    tool_executor_destroy(ex);
    double elapsed = now_ms() - start;
    TEST_ASSERT(elapsed < 500.0);
    TEST_ASSERT(st.calls == 1);
    TEST_ASSERT(st.is_error == 1);
    free_state(&st);

    tools_destroy(reg);
    mg_mgr_free(&mgr);
    test_remove_tree(ws);
}

static void test_bounded_pool_queuing(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    struct claw_config cfg;
    setup_cfg(&cfg, ws);
    struct tool_registry *reg = tools_load(&cfg);
    TEST_ASSERT(reg != NULL);

    struct mg_mgr mgr;
    mg_mgr_init(&mgr);
    struct tool_executor *ex = tool_executor_create_with_threads(&mgr, reg, 1);
    TEST_ASSERT(ex != NULL);

    struct cb_state s1, s2;
    init_state(&s1);
    init_state(&s2);
    TEST_ASSERT(tool_executor_run(ex, "shell", "{\"command\":\"printf first\"}", on_done, &s1) == 0);
    TEST_ASSERT(tool_executor_run(ex, "shell", "{\"command\":\"printf second\"}", on_done, &s2) == 0);
    double deadline = now_ms() + 3000;
    while ((s1.calls < 1 || s2.calls < 1) && now_ms() < deadline) {
        mg_mgr_poll(&mgr, 10);
    }
    TEST_ASSERT(s1.calls == 1 && s2.calls == 1);
    TEST_ASSERT(strstr(s1.result, "first") != NULL);
    TEST_ASSERT(strstr(s2.result, "second") != NULL);
    free_state(&s1);
    free_state(&s2);

    tool_executor_destroy(ex);
    tools_destroy(reg);
    mg_mgr_free(&mgr);
    test_remove_tree(ws);
}

int main(void) {
    test_text_stats_and_shell();
    test_large_result_and_concurrent_jobs();
    test_unknown_tool_and_destroy_waits();
    test_bounded_pool_queuing();
    printf("test_tool_worker: OK\n");
    return 0;
}
