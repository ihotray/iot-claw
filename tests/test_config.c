#include "config.h"
#include "tests/test_util.h"
#include <sys/stat.h>

static void test_defaults_then_overrides(void) {
    struct claw_config cfg;
    config_defaults(&cfg);
    TEST_ASSERT(strcmp(cfg.model, "gpt-4o-mini") == 0);
    TEST_ASSERT(strcmp(cfg.api_base, "https://api.openai.com/v1") == 0);
    TEST_ASSERT(strcmp(cfg.workspace, "./workspace") == 0);
    TEST_ASSERT(strcmp(cfg.session, "tui") == 0);
    TEST_ASSERT(strcmp(cfg.tls_ca_file, "/etc/ssl/certs/ca-certificates.crt") == 0);
    TEST_ASSERT(cfg.api_key[0] == '\0');
    TEST_ASSERT(cfg.max_tool_iterations == 8 && cfg.max_history_messages == 40 &&
                cfg.request_timeout_sec == 60);
    TEST_ASSERT(cfg.shell.enabled == 1 && cfg.shell.timeout_sec == 15 &&
                cfg.shell.max_output_bytes == 65536);
    TEST_ASSERT(cfg.shell.cwd[0] == '\0');

    char dir[512];
    test_make_tmpdir(dir, sizeof(dir));
    char path[600];
    snprintf(path, sizeof(path), "%s/config.json", dir);
    test_write_file(path,
        "{\n"
        "  \"model\": \"test-model\",\n"
        "  \"api_base\": \"http://127.0.0.1:9999/v1\",\n"
        "  \"api_key\": \"cfg-key\",\n"
        "  \"workspace\": \"/data/ws\",\n"
        "  \"session\": \"s1\",\n"
        "  \"max_tool_iterations\": 3,\n"
        "  \"max_history_messages\": 12,\n"
        "  \"request_timeout_sec\": 7,\n"
        "  \"shell\": {\"enabled\": false, \"timeout_sec\": 4, \"max_output_bytes\": 2048, \"cwd\": \"/tmp\"},\n"
        "  \"unknown_field\": 123\n"
        "}\n");

    char err[256];
    TEST_ASSERT(config_load_file(&cfg, path, err, sizeof(err)) == 0);
    TEST_ASSERT(strcmp(cfg.model, "test-model") == 0);
    TEST_ASSERT(strcmp(cfg.api_base, "http://127.0.0.1:9999/v1") == 0);
    TEST_ASSERT(strcmp(cfg.api_key, "cfg-key") == 0);
    TEST_ASSERT(strcmp(cfg.workspace, "/data/ws") == 0);
    TEST_ASSERT(strcmp(cfg.session, "s1") == 0);
    TEST_ASSERT(cfg.max_tool_iterations == 3);
    TEST_ASSERT(cfg.max_history_messages == 12);
    TEST_ASSERT(cfg.request_timeout_sec == 7);
    TEST_ASSERT(cfg.shell.enabled == 0);
    TEST_ASSERT(cfg.shell.timeout_sec == 4);
    TEST_ASSERT(cfg.shell.max_output_bytes == 2048);
    TEST_ASSERT(strcmp(cfg.shell.cwd, "/tmp") == 0);

    test_remove_tree(dir);
}

static void test_missing_file_and_errors(void) {
    struct claw_config cfg;
    char err[256];
    config_defaults(&cfg);
    snprintf(err, sizeof(err), "old");
    TEST_ASSERT(config_load_file(&cfg, "/tmp/iot-claw-no-such-config-file.json", err, sizeof(err)) == 0);
    TEST_ASSERT(strcmp(cfg.model, "gpt-4o-mini") == 0);

    char dir[512];
    test_make_tmpdir(dir, sizeof(dir));
    char path[600];
    snprintf(path, sizeof(path), "%s/bad.json", dir);

    test_write_file(path, "{ not valid json");
    config_defaults(&cfg);
    TEST_ASSERT(config_load_file(&cfg, path, err, sizeof(err)) == -1);
    TEST_ASSERT(err[0] != '\0');

    test_write_file(path, "{\"max_tool_iterations\": \"abc\"}");
    config_defaults(&cfg);
    TEST_ASSERT(config_load_file(&cfg, path, err, sizeof(err)) == -1);
    TEST_ASSERT(err[0] != '\0');

    test_write_file(path, "{\"shell\": {\"enabled\": \"yes\"}}");
    config_defaults(&cfg);
    TEST_ASSERT(config_load_file(&cfg, path, err, sizeof(err)) == -1);
    TEST_ASSERT(err[0] != '\0');

    test_write_file(path, "[]");
    config_defaults(&cfg);
    TEST_ASSERT(config_load_file(&cfg, path, err, sizeof(err)) == -1);
    TEST_ASSERT(err[0] != '\0');

    test_remove_tree(dir);
}

static void test_validate(void) {
    struct claw_config cfg;
    char err[256];
    config_defaults(&cfg);
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == 0);

    config_defaults(&cfg);
    cfg.model[0] = '\0';
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);
    TEST_ASSERT(err[0] != '\0');

    config_defaults(&cfg);
    cfg.max_tool_iterations = 0;
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);

    config_defaults(&cfg);
    cfg.max_history_messages = -1;
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);

    config_defaults(&cfg);
    cfg.request_timeout_sec = 0;
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);

    config_defaults(&cfg);
    cfg.shell.timeout_sec = 0;
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);

    config_defaults(&cfg);
    cfg.shell.max_output_bytes = 0;
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);

    config_defaults(&cfg);
    snprintf(cfg.shell.cwd, sizeof(cfg.shell.cwd), "/tmp/iot-claw-no-such-dir");
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);

    char dir[512];
    test_make_tmpdir(dir, sizeof(dir));
    config_defaults(&cfg);
    snprintf(cfg.shell.cwd, sizeof(cfg.shell.cwd), "%s", dir);
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == 0);
    test_remove_tree(dir);
}

int main(void) {
    test_defaults_then_overrides();
    test_missing_file_and_errors();
    test_validate();
    printf("test_config: OK\n");
    return 0;
}
