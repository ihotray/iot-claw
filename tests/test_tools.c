#include "extension/cron.h"
#include "extension/tools.h"
#include "tests/test_util.h"
#include "utils/fs_util.h"

#include <sys/stat.h>
#include <time.h>

#ifndef CLAW_ENABLE_LUA
#define CLAW_ENABLE_LUA 1
#endif

#if CLAW_ENABLE_LUA
static double now_sec(void) {
    struct timespec ts;
    TEST_ASSERT(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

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

static void write_tool_file(const char *ws, const char *filename, const char *content) {
    char dir[700], path[800];
    snprintf(dir, sizeof(dir), "%s/tools", ws);
    TEST_ASSERT(fs_mkdir_p(dir) == 0);
    snprintf(path, sizeof(path), "%s/%s", dir, filename);
    test_write_file(path, content);
}
#endif

static void setup_cfg(struct claw_config *cfg, const char *ws) {
    config_defaults(cfg);
    snprintf(cfg->workspace, sizeof(cfg->workspace), "%s", ws);
    snprintf(cfg->shell.cwd, sizeof(cfg->shell.cwd), "%s", ws);
}

static cJSON *find_function(cJSON *schema, const char *name) {
    int n = cJSON_GetArraySize(schema);
    for (int i = 0; i < n; i++) {
        cJSON *item = cJSON_GetArrayItem(schema, i);
        cJSON *fn = cJSON_GetObjectItemCaseSensitive(item, "function");
        cJSON *fname = cJSON_GetObjectItemCaseSensitive(fn, "name");
        if (cJSON_IsString(fname) && strcmp(fname->valuestring, name) == 0) return fn;
    }
    return NULL;
}

static void test_list_text(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    struct tool_registry *empty = tools_registry_create();
    TEST_ASSERT(empty != NULL);
    char *text = tools_format_list(empty);
    TEST_ASSERT(text != NULL);
    TEST_ASSERT(strcmp(text, "Tools (0): none") == 0);
    free(text);
    tools_destroy(empty);

#if CLAW_ENABLE_LUA
    install_repo_tool(ws, "text_stats");
#endif
    struct claw_config cfg;
    setup_cfg(&cfg, ws);
    struct tool_registry *reg = tools_load(&cfg);
    TEST_ASSERT(reg != NULL);
    text = tools_format_list(reg);
    TEST_ASSERT(text != NULL);
#if CLAW_ENABLE_LUA
    TEST_ASSERT(strstr(text, "Tools (4):\n") != NULL);
    TEST_ASSERT(strstr(text, "- text_stats: Count words and characters") != NULL);
#else
    TEST_ASSERT(strstr(text, "Tools (3):\n") != NULL);
#endif
    TEST_ASSERT(strstr(text, "- shell:") != NULL);
    TEST_ASSERT(strstr(text, "- read_file:") != NULL);
    TEST_ASSERT(strstr(text, "- write_file:") != NULL);

    cfg.shell.enabled = 0;
    struct tool_registry *reg2 = tools_load(&cfg);
    TEST_ASSERT(reg2 != NULL);
    char *text2 = tools_format_list(reg2);
    TEST_ASSERT(text2 != NULL);
#if CLAW_ENABLE_LUA
    TEST_ASSERT(strstr(text2, "Tools (3):\n") != NULL);
    TEST_ASSERT(strstr(text2, "text_stats") != NULL);
#else
    TEST_ASSERT(strstr(text2, "Tools (2):\n") != NULL);
#endif
    TEST_ASSERT(strstr(text2, "- shell:") == NULL);
    free(text2);
    free(text);
    tools_destroy(reg);
    tools_destroy(reg2);
    test_remove_tree(ws);
}

static void test_registry_and_schema(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
#if CLAW_ENABLE_LUA
    install_repo_tool(ws, "text_stats");
#endif
    struct claw_config cfg;
    setup_cfg(&cfg, ws);
    struct tool_registry *reg = tools_load(&cfg);
    TEST_ASSERT(reg != NULL);
#if CLAW_ENABLE_LUA
    TEST_ASSERT(tools_count(reg) == 4);
    TEST_ASSERT(tools_has(reg, "text_stats") == 1);
#else
    TEST_ASSERT(tools_count(reg) == 3);
    TEST_ASSERT(tools_has(reg, "text_stats") == 0);
#endif
    TEST_ASSERT(tools_has(reg, "shell") == 1);
    TEST_ASSERT(tools_has(reg, "read_file") == 1);
    TEST_ASSERT(tools_has(reg, "write_file") == 1);
    TEST_ASSERT(tools_has(reg, "missing") == 0);

    cJSON *schema = tools_openai_schema(reg);
    TEST_ASSERT(cJSON_IsArray(schema));
#if CLAW_ENABLE_LUA
    TEST_ASSERT(cJSON_GetArraySize(schema) == 4);
#else
    TEST_ASSERT(cJSON_GetArraySize(schema) == 3);
#endif
    cJSON *shell = find_function(schema, "shell");
    TEST_ASSERT(shell != NULL);
    cJSON *sh_params = cJSON_GetObjectItemCaseSensitive(shell, "parameters");
    cJSON *sh_props = cJSON_GetObjectItemCaseSensitive(sh_params, "properties");
    cJSON *cmd = cJSON_GetObjectItemCaseSensitive(sh_props, "command");
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cmd, "type")), "string") == 0);
    cJSON *addl = cJSON_GetObjectItemCaseSensitive(sh_params, "additionalProperties");
    TEST_ASSERT(cJSON_IsFalse(addl));
#if CLAW_ENABLE_LUA
    cJSON *ts = find_function(schema, "text_stats");
    TEST_ASSERT(ts != NULL);
    cJSON *ts_props = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(ts, "parameters"), "properties");
    cJSON *text_param = cJSON_GetObjectItemCaseSensitive(ts_props, "text");
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(text_param, "type")), "string") == 0);
#endif
    cJSON_Delete(schema);

    /* Shell disabled: hidden from schema and execution. */
    cfg.shell.enabled = 0;
    struct tool_registry *reg2 = tools_load(&cfg);
    TEST_ASSERT(reg2 != NULL);
    TEST_ASSERT(tools_has(reg2, "shell") == 0);
#if CLAW_ENABLE_LUA
    TEST_ASSERT(tools_count(reg2) == 3);
#else
    TEST_ASSERT(tools_count(reg2) == 2);
#endif
    cJSON *schema2 = tools_openai_schema(reg2);
    TEST_ASSERT(find_function(schema2, "shell") == NULL);
#if CLAW_ENABLE_LUA
    TEST_ASSERT(find_function(schema2, "text_stats") != NULL);
#else
    TEST_ASSERT(find_function(schema2, "text_stats") == NULL);
#endif
    cJSON_Delete(schema2);
    int is_error = 0;
    char *res = tools_execute_blocking(reg2, "shell", "{\"command\":\"printf ok\"}", &is_error);
    TEST_ASSERT(res != NULL);
    TEST_ASSERT(is_error == 1);
    TEST_ASSERT(strstr(res, "error") != NULL);
    free(res);

    tools_destroy(reg);
    tools_destroy(reg2);
    test_remove_tree(ws);
}

#if CLAW_ENABLE_LUA
static void test_invalid_and_duplicate_lua_skipped(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    install_repo_tool(ws, "text_stats");
    write_tool_file(ws, "bad.lua", "return { name = \"broken\"");
    write_tool_file(ws, "dup.lua",
        "return { name = \"text_stats\", description = \"dup\", "
        "parameters = { type = \"object\", properties = {} }, "
        "handler = function(args) return \"x\" end }\n");
    write_tool_file(ws, "nohandler.lua",
        "return { name = \"nohandler\", description = \"no handler\", "
        "parameters = { type = \"object\", properties = {} } }\n");
    struct claw_config cfg;
    setup_cfg(&cfg, ws);
    struct tool_registry *reg = tools_load(&cfg);
    TEST_ASSERT(reg != NULL);
    TEST_ASSERT(tools_count(reg) == 4);
    TEST_ASSERT(tools_has(reg, "text_stats") == 1);
    TEST_ASSERT(tools_has(reg, "broken") == 0);
    TEST_ASSERT(tools_has(reg, "nohandler") == 0);
    tools_destroy(reg);
    test_remove_tree(ws);
}

static void test_text_stats_and_errors(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    install_repo_tool(ws, "text_stats");
    write_tool_file(ws, "err.lua",
        "return { name = \"lua_err\", description = \"err\", "
        "parameters = { type = \"object\", properties = {} }, "
        "handler = function(args) error(\"boom\") end }\n");
    write_tool_file(ws, "os.lua",
        "return { name = \"lua_os\", description = \"os\", "
        "parameters = { type = \"object\", properties = {} }, "
        "handler = function(args) return os.execute(\"echo pwned > /tmp/iot-claw-lua-pwned\") end }\n");
    write_tool_file(ws, "loop.lua",
        "return { name = \"lua_loop\", description = \"loop\", "
        "parameters = { type = \"object\", properties = {} }, "
        "handler = function(args) while true do end end }\n");

    unlink("/tmp/iot-claw-lua-pwned");
    struct claw_config cfg;
    setup_cfg(&cfg, ws);
    struct tool_registry *reg = tools_load(&cfg);
    TEST_ASSERT(reg != NULL);

    int is_error = 0;
    char *res = tools_execute_blocking(reg, "text_stats", "{\"text\":\"hello world\"}", &is_error);
    TEST_ASSERT(res != NULL);
    TEST_ASSERT(is_error == 0);
    cJSON *parsed = cJSON_Parse(res);
    TEST_ASSERT(parsed != NULL);
    TEST_ASSERT(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(parsed, "words")) == 2);
    TEST_ASSERT(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(parsed, "chars")) == 11);
    cJSON_Delete(parsed);
    free(res);

    is_error = 1;
    res = tools_execute_blocking(reg, "lua_err", "{}", &is_error);
    TEST_ASSERT(res != NULL);
    TEST_ASSERT(is_error == 1);
    TEST_ASSERT(strstr(res, "error") != NULL);
    TEST_ASSERT(strstr(res, "boom") != NULL);
    free(res);

    is_error = 0;
    res = tools_execute_blocking(reg, "lua_os", "{}", &is_error);
    TEST_ASSERT(res != NULL);
    TEST_ASSERT(is_error == 1);
    TEST_ASSERT(strstr(res, "error") != NULL);
    TEST_ASSERT(access("/tmp/iot-claw-lua-pwned", F_OK) != 0);
    free(res);

    is_error = 0;
    double start = now_sec();
    res = tools_execute_blocking(reg, "lua_loop", "{}", &is_error);
    double elapsed = now_sec() - start;
    TEST_ASSERT(res != NULL);
    TEST_ASSERT(is_error == 1);
    TEST_ASSERT(strstr(res, "instruction limit") != NULL);
    TEST_ASSERT(elapsed < 2.0);
    free(res);

    /* Cancellation is observed by Lua tools before they start. */
    _Atomic int cancel_flag = 1;
    is_error = 0;
    res = tools_execute_blocking_cancel(reg, "lua_loop", "{}", &is_error, &cancel_flag);
    TEST_ASSERT(res != NULL);
    TEST_ASSERT(is_error == 1);
    TEST_ASSERT(strstr(res, "cancelled") != NULL);
    free(res);

    /* Unknown tool and bad args. */
    is_error = 0;
    res = tools_execute_blocking(reg, "nope", "{}", &is_error);
    TEST_ASSERT(is_error == 1 && strstr(res, "error") != NULL);
    free(res);

    is_error = 0;
    res = tools_execute_blocking(reg, "text_stats", "{bad json", &is_error);
    TEST_ASSERT(is_error == 1 && strstr(res, "error") != NULL);
    free(res);

    tools_destroy(reg);
    test_remove_tree(ws);
}
#endif

static void test_shell_blocking(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    struct claw_config cfg;
    setup_cfg(&cfg, ws);
    struct tool_registry *reg = tools_load(&cfg);
    TEST_ASSERT(reg != NULL);

    int is_error = 1;
    char *res = tools_execute_blocking(reg, "shell", "{\"command\":\"printf ok\"}", &is_error);
    TEST_ASSERT(res != NULL);
    TEST_ASSERT(is_error == 0);
    cJSON *parsed = cJSON_Parse(res);
    TEST_ASSERT(parsed != NULL);
    TEST_ASSERT(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(parsed, "exit_code")) == 0);
    TEST_ASSERT(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(parsed, "stdout")), "ok") == 0);
    TEST_ASSERT(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(parsed, "timed_out")));
    TEST_ASSERT(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(parsed, "truncated")));
    cJSON_Delete(parsed);
    free(res);

    is_error = 0;
    res = tools_execute_blocking(reg, "shell", "{}", &is_error);
    TEST_ASSERT(res != NULL);
    TEST_ASSERT(is_error == 1);
    TEST_ASSERT(strstr(res, "error") != NULL);
    free(res);

    tools_destroy(reg);
    test_remove_tree(ws);
}

#if CLAW_ENABLE_LUA
static void test_hostile_lua_limits(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    write_tool_file(ws, "pcall_loop.lua",
        "return { name = \"pcall_loop\", description = \"pcall loop\", "
        "parameters = { type = \"object\", properties = {} }, "
        "handler = function(args) while true do pcall(function() while true do end end) end end }\n");
    write_tool_file(ws, "coro_loop.lua",
        "return { name = \"coro_loop\", description = \"coro loop\", "
        "parameters = { type = \"object\", properties = {} }, "
        "handler = function(args) while true do local co = coroutine.create(function() while true do end end); "
        "coroutine.resume(co) end end }\n");
    write_tool_file(ws, "big_string.lua",
        "return { name = \"big_string\", description = \"big string\", "
        "parameters = { type = \"object\", properties = {} }, "
        "handler = function(args) return string.rep(\"x\", 100000000) end }\n");
    write_tool_file(ws, "big_table.lua",
        "return { name = \"big_table\", description = \"big table\", "
        "parameters = { type = \"object\", properties = {} }, "
        "handler = function(args) local t = {}; for i = 1, 25 do t = { t, t } end; return t end }\n");
    write_tool_file(ws, "top_pcall.lua",
        "while true do pcall(function() while true do end end) end\n"
        "return { name = \"top_pcall\", description = \"top pcall\", "
        "parameters = { type = \"object\", properties = {} }, "
        "handler = function(args) return \"bad\" end }\n");

    struct claw_config cfg;
    setup_cfg(&cfg, ws);
    double start = now_sec();
    struct tool_registry *reg = tools_load(&cfg);
    TEST_ASSERT(reg != NULL);
    TEST_ASSERT(now_sec() - start < 2.0);
    TEST_ASSERT(tools_has(reg, "top_pcall") == 0);
    TEST_ASSERT(tools_has(reg, "pcall_loop") == 1);
    TEST_ASSERT(tools_has(reg, "coro_loop") == 1);
    TEST_ASSERT(tools_has(reg, "big_string") == 1);
    TEST_ASSERT(tools_has(reg, "big_table") == 1);

    const char *names[] = {"pcall_loop", "coro_loop", "big_string", "big_table"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        int is_error = 0;
        double t0 = now_sec();
        char *res = tools_execute_blocking(reg, names[i], "{}", &is_error);
        double elapsed = now_sec() - t0;
        TEST_ASSERT(res != NULL);
        TEST_ASSERT(is_error == 1);
        TEST_ASSERT(strstr(res, "error") != NULL);
        TEST_ASSERT(elapsed < 2.0);
        free(res);
    }
    tools_destroy(reg);
    test_remove_tree(ws);
}
#endif

static int s_custom_ctx_destroyed = 0;

static void custom_ctx_destroy(void *ctx) {
    free(ctx);
    s_custom_ctx_destroyed++;
}

static char *custom_echo_execute(void *ctx, const char *args_json, int *is_error,
                                 const _Atomic int *cancel) {
    (void)cancel;
    const char *prefix = (const char *)ctx;
    if (is_error) *is_error = 0;
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "prefix", prefix);
    cJSON_AddStringToObject(obj, "raw", args_json ? args_json : "");
    char *out = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    return out;
}

static void test_custom_c_tool_registration(void) {
    s_custom_ctx_destroyed = 0;
    struct tool_registry *reg = tools_registry_create();
    TEST_ASSERT(reg != NULL);

    cJSON *params = cJSON_CreateObject();
    cJSON_AddStringToObject(params, "type", "object");
    struct tool_def def;
    def.name = "custom_echo";
    def.description = "Custom native C tool";
    def.parameters = params;
    def.execute = custom_echo_execute;
    def.ctx = strdup("iot:");
    def.destroy_ctx = custom_ctx_destroy;

    TEST_ASSERT(tools_register(reg, &def) == 0);
    TEST_ASSERT(tools_count(reg) == 1);
    TEST_ASSERT(tools_has(reg, "custom_echo") == 1);

    /* Duplicate registration must be rejected. */
    cJSON *dup_params = cJSON_CreateObject();
    struct tool_def dup = def;
    dup.parameters = dup_params;
    dup.ctx = NULL;
    dup.destroy_ctx = NULL;
    TEST_ASSERT(tools_register(reg, &dup) == -1);
    cJSON_Delete(dup_params);

    int is_error = 1;
    char *res = tools_execute_blocking(reg, "custom_echo", "{\"k\":1}", &is_error);
    TEST_ASSERT(res != NULL && is_error == 0);
    TEST_ASSERT(strstr(res, "\"prefix\":\"iot:\"") != NULL);
    free(res);

    cJSON *schema = tools_openai_schema(reg);
    TEST_ASSERT(cJSON_IsArray(schema) && cJSON_GetArraySize(schema) == 1);
    cJSON_Delete(schema);

    tools_destroy(reg);
    TEST_ASSERT(s_custom_ctx_destroyed == 1);
}

#if CLAW_ENABLE_LUA
static void test_deep_nested_args_and_bytecode_rejected(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    install_repo_tool(ws, "text_stats");
    /* Write a fake Lua binary bytecode header (\x1bLua) to ensure binary chunks are rejected. */
    char bin_path[640];
    snprintf(bin_path, sizeof(bin_path), "%s/tools/bin.lua", ws);
    FILE *bf = fopen(bin_path, "wb");
    TEST_ASSERT(bf != NULL);
    static const unsigned char fake_bc[] = {0x1b, 'L', 'u', 'a', 0x54, 0x00};
    TEST_ASSERT(fwrite(fake_bc, 1, sizeof(fake_bc), bf) == sizeof(fake_bc));
    fclose(bf);
    /* Write a Lua tool with an __index metamethod that throws; load must not panic. */
    write_tool_file(ws, "meta.lua",
        "return setmetatable({}, { __index = function() error(\"index boom\") end })\n");
    /* Non-string top-level error object must be skipped without NULL %s UB. */
    write_tool_file(ws, "panic_err.lua", "error({})\n");

    struct claw_config cfg;
    setup_cfg(&cfg, ws);
    struct tool_registry *reg = tools_load(&cfg);
    TEST_ASSERT(reg != NULL);
    TEST_ASSERT(tools_has(reg, "text_stats") == 1);

    /* 64-level nested JSON array exceeds LUA_CONVERT_MAX_DEPTH and default LUA_MINSTACK (20). */
    char deep[256];
    size_t pos = 0;
    for (int i = 0; i < 64; i++) deep[pos++] = '[';
    deep[pos++] = '1';
    for (int i = 0; i < 64; i++) deep[pos++] = ']';
    deep[pos] = '\0';

    int is_error = 0;
    char *res = tools_execute_blocking(reg, "text_stats", deep, &is_error);
    TEST_ASSERT(res != NULL);
    TEST_ASSERT(is_error == 1);
    TEST_ASSERT(strstr(res, "too deeply nested") != NULL);
    free(res);

    tools_destroy(reg);
    test_remove_tree(ws);
}
#endif

static void test_fs_tools_and_sandbox(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    struct claw_config cfg;
    setup_cfg(&cfg, ws);
    cfg.shell.enabled = 0;
    struct tool_registry *reg = tools_load(&cfg);
    TEST_ASSERT(reg != NULL);

    int err = 1;
    char *r = tools_execute_blocking(reg, "write_file",
        "{\"path\":\"memory/MEMORY.md\",\"content\":\"hello world\"}", &err);
    TEST_ASSERT(r != NULL && err == 0 && strstr(r, "\"bytes\":11") != NULL);
    free(r);

    r = tools_execute_blocking(reg, "write_file",
        "{\"path\":\"memory/MEMORY.md\",\"content\":\"!\",\"append\":true}", &err);
    TEST_ASSERT(r != NULL && err == 0);
    free(r);

    r = tools_execute_blocking(reg, "read_file", "{\"path\":\"memory/MEMORY.md\"}", &err);
    TEST_ASSERT(r != NULL && err == 0 && strstr(r, "hello world!") != NULL);
    free(r);

    r = tools_execute_blocking(reg, "read_file", "{\"path\":\"memory\"}", &err);
    TEST_ASSERT(r != NULL && err == 1);
    free(r);

    r = tools_execute_blocking(reg, "read_file", "{\"path\":\"../etc/passwd\"}", &err);
    TEST_ASSERT(r != NULL && err == 1);
    free(r);
    r = tools_execute_blocking(reg, "write_file", "{\"path\":\"/tmp/escape.txt\",\"content\":\"x\"}", &err);
    TEST_ASSERT(r != NULL && err == 1);
    free(r);

    tools_destroy(reg);
    test_remove_tree(ws);
}

static void test_fs_tools_configured_protection_and_fifo(void) {
    char ws[400];
    test_make_tmpdir(ws, sizeof(ws));
    struct claw_config cfg;
    setup_cfg(&cfg, ws);
    cfg.shell.enabled = 0;
    snprintf(cfg.sessions_dir, sizeof(cfg.sessions_dir), "%s/data", ws);
    snprintf(cfg.system_prompt_path, sizeof(cfg.system_prompt_path), "%s/custom.txt", ws);
    struct tool_registry *reg = tools_load(&cfg);
    TEST_ASSERT(reg != NULL);

    int err = 0;
    char *r = tools_execute_blocking(reg, "write_file",
        "{\"path\":\"data/tui.jsonl\",\"content\":\"x\"}", &err);
    TEST_ASSERT(r != NULL && err == 1);
    free(r);
    r = tools_execute_blocking(reg, "write_file",
        "{\"path\":\"custom.txt\",\"content\":\"x\"}", &err);
    TEST_ASSERT(r != NULL && err == 1);
    free(r);
    static const char *protected_paths[] = {
        "AGENT.md", "SOUL.md", "skills/demo/SKILL.md", ".gateway_versions.json", NULL
    };
    for (size_t i = 0; protected_paths[i]; i++) {
        char args[256];
        snprintf(args, sizeof(args), "{\"path\":\"%s\",\"content\":\"x\"}", protected_paths[i]);
        r = tools_execute_blocking(reg, "write_file", args, &err);
        TEST_ASSERT(r != NULL && err == 1);
        free(r);
    }
    /* USER.md and long-term memory remain editable by design. */
    r = tools_execute_blocking(reg, "write_file",
        "{\"path\":\"USER.md\",\"content\":\"pref\"}", &err);
    TEST_ASSERT(r != NULL && err == 0);
    free(r);
    r = tools_execute_blocking(reg, "write_file",
        "{\"path\":\"memory/MEMORY.md\",\"content\":\"mem\"}", &err);
    TEST_ASSERT(r != NULL && err == 0);
    free(r);

    char fifo_path[700];
    snprintf(fifo_path, sizeof(fifo_path), "%s/pipe", ws);
    TEST_ASSERT(mkfifo(fifo_path, 0644) == 0);
    r = tools_execute_blocking(reg, "write_file",
        "{\"path\":\"pipe\",\"content\":\"x\",\"append\":true}", &err);
    TEST_ASSERT(r != NULL && err == 1);
    free(r);
    r = tools_execute_blocking(reg, "write_file",
        "{\"path\":\"pipe\",\"content\":\"x\"}", &err);
    TEST_ASSERT(r != NULL && err == 1);
    free(r);

    tools_destroy(reg);
    test_remove_tree(ws);
}

static void test_cron_store_and_tool(void) {
    char ws[512];
    test_make_tmpdir(ws, sizeof(ws));
    struct tool_registry *reg = tools_registry_create();
    struct cron_store *store = cron_store_create(ws);
    TEST_ASSERT(reg != NULL && store != NULL);
    TEST_ASSERT(cron_register_tool(reg, store) == 0);

    int err = 1;
    char *r = tools_execute_blocking(reg, "cron",
        "{\"action\":\"add\",\"name\":\"ping\",\"prompt\":\"check temp\",\"at_sec\":1,\"channel\":\"tui\"}",
        &err);
    TEST_ASSERT(r != NULL && err == 0 && strstr(r, "job_1") != NULL);
    free(r);

    r = tools_execute_blocking(reg, "cron", "{\"action\":\"list\"}", &err);
    TEST_ASSERT(r != NULL && err == 0 && strstr(r, "check temp") != NULL);
    free(r);

    struct cron_due_job due;
    size_t cursor = 0;
    TEST_ASSERT(cron_store_peek_due(store, time(NULL) + 5, &cursor, &due) == 1);
    TEST_ASSERT(strcmp(due.id, "job_1") == 0);
    TEST_ASSERT(cron_store_mark_dispatched(store, due.id, time(NULL) + 5) == 0);
    cursor = 0;
    TEST_ASSERT(cron_store_peek_due(store, time(NULL) + 10, &cursor, &due) == 0);

    /* 5-field cron_expr validation and next-run calculation */
    TEST_ASSERT(cron_expr_next("bad expr", time(NULL)) == (time_t)-1);
    TEST_ASSERT(cron_expr_next("60 * * * *", time(NULL)) == (time_t)-1);
    time_t now = time(NULL);
    time_t next = cron_expr_next("*/5 * * * *", now);
    TEST_ASSERT(next != (time_t)-1 && next > now && next <= now + 360);
    struct tm tm_v;
    TEST_ASSERT(localtime_r(&next, &tm_v) != NULL && (tm_v.tm_min % 5) == 0 && tm_v.tm_sec == 0);

    r = tools_execute_blocking(reg, "cron",
        "{\"action\":\"add\",\"name\":\"daily\",\"prompt\":\"morning report\",\"cron_expr\":\"0 9 * * *\",\"channel\":\"wecom\",\"peer\":\"alice\"}",
        &err);
    TEST_ASSERT(r != NULL && err == 0 && strstr(r, "job_2") != NULL);
    free(r);

    r = tools_execute_blocking(reg, "cron",
        "{\"action\":\"add\",\"name\":\"bob_job\",\"prompt\":\"bob report\",\"cron_expr\":\"0 10 * * *\",\"channel\":\"wecom\",\"peer\":\"bob\"}",
        &err);
    TEST_ASSERT(r != NULL && err == 0 && strstr(r, "job_3") != NULL);
    free(r);

    /* Session-scoped list & clear must only affect the caller's channel/peer. */
    char *alice_list = cron_store_format_list(store, "wecom", "alice");
    TEST_ASSERT(alice_list != NULL && strstr(alice_list, "morning report") != NULL);
    TEST_ASSERT(strstr(alice_list, "bob report") == NULL);
    free(alice_list);

    TEST_ASSERT(cron_store_clear(store, "wecom", "alice") == 0);
    alice_list = cron_store_format_list(store, "wecom", "alice");
    TEST_ASSERT(alice_list != NULL && strstr(alice_list, "Cron jobs (0): none") != NULL);
    free(alice_list);
    char *bob_list = cron_store_format_list(store, "wecom", "bob");
    TEST_ASSERT(bob_list != NULL && strstr(bob_list, "bob report") != NULL);
    free(bob_list);

    r = tools_execute_blocking(reg, "cron",
        "{\"action\":\"add\",\"name\":\"bad\",\"prompt\":\"x\",\"cron_expr\":\"99 9 * * *\"}",
        &err);
    TEST_ASSERT(r != NULL && err == 1);
    free(r);

    /* DOM/DOW with both restricted uses standard cron OR semantics (UTC). */
    TEST_ASSERT(setenv("TZ", "UTC", 1) == 0);
    tzset();
    struct tm base_tm;
    memset(&base_tm, 0, sizeof(base_tm));
    base_tm.tm_year = 2026 - 1900;
    base_tm.tm_mon = 0;
    base_tm.tm_mday = 1;
    base_tm.tm_hour = 0;
    time_t base = timegm(&base_tm);
    time_t next_or = cron_expr_next("0 9 1 * 1", base);
    TEST_ASSERT(next_or == base + 9 * 3600);

    /* Cron persistence failures must roll back in-memory state. */
    r = tools_execute_blocking(reg, "cron",
        "{\"action\":\"add\",\"name\":\"rollback\",\"prompt\":\"rollback prompt\",\"at_sec\":1,"
        "\"channel\":\"wecom\",\"peer\":\"carol\"}",
        &err);
    TEST_ASSERT(r != NULL && err == 0);
    cJSON *resp = cJSON_Parse(r);
    TEST_ASSERT(resp != NULL);
    const char *rid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(resp, "id"));
    TEST_ASSERT(rid != NULL && rid[0]);
    char rollback_id[64];
    snprintf(rollback_id, sizeof(rollback_id), "%s", rid);
    cJSON_Delete(resp);
    free(r);

    char cron_dir[700];
    snprintf(cron_dir, sizeof(cron_dir), "%s/cron", ws);
    TEST_ASSERT(chmod(cron_dir, 0555) == 0);
    TEST_ASSERT(cron_store_mark_dispatched(store, rollback_id, time(NULL) + 5) == -1);
    char *carol_list = cron_store_format_list(store, "wecom", "carol");
    TEST_ASSERT(carol_list != NULL && strstr(carol_list, "rollback prompt") != NULL);
    free(carol_list);
    char remove_args[256];
    snprintf(remove_args, sizeof(remove_args),
             "{\"action\":\"remove\",\"id\":\"%s\",\"channel\":\"wecom\",\"peer\":\"carol\"}",
             rollback_id);
    r = tools_execute_blocking(reg, "cron", remove_args, &err);
    TEST_ASSERT(r != NULL && err == 1 && strstr(r, "failed to save") != NULL);
    free(r);
    TEST_ASSERT(chmod(cron_dir, 0755) == 0);
    carol_list = cron_store_format_list(store, "wecom", "carol");
    TEST_ASSERT(carol_list != NULL && strstr(carol_list, "rollback prompt") != NULL);
    free(carol_list);
    TEST_ASSERT(cron_store_mark_dispatched(store, rollback_id, time(NULL) + 5) == 0);
    carol_list = cron_store_format_list(store, "wecom", "carol");
    TEST_ASSERT(carol_list != NULL && strstr(carol_list, "rollback prompt") == NULL);
    free(carol_list);

    tools_destroy(reg);
    cron_store_destroy(store);
    test_remove_tree(ws);
}

int main(void) {
    test_list_text();
    test_registry_and_schema();
#if CLAW_ENABLE_LUA
    test_invalid_and_duplicate_lua_skipped();
    test_text_stats_and_errors();
#endif
    test_shell_blocking();
#if CLAW_ENABLE_LUA
    test_hostile_lua_limits();
#endif
    test_custom_c_tool_registration();
#if CLAW_ENABLE_LUA
    test_deep_nested_args_and_bytecode_rejected();
#endif
    test_fs_tools_and_sandbox();
    test_fs_tools_configured_protection_and_fifo();
    test_cron_store_and_tool();
    printf("test_tools: OK\n");
    return 0;
}
