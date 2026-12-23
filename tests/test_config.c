#include "config.h"
#include "tests/test_util.h"
#include <sys/stat.h>
static void test_defaults_then_overrides(void) {
    struct claw_config cfg;
    config_defaults(&cfg);
    TEST_ASSERT(strcmp(cfg.model, "gpt-4o-mini") == 0);
    TEST_ASSERT(strcmp(cfg.api_base, "https://api.openai.com/v1") == 0);
    TEST_ASSERT(strcmp(cfg.workspace, "./workspace") == 0);
    TEST_ASSERT(cfg.sessions_dir[0] == '\0');
    TEST_ASSERT(strcmp(cfg.tui.session, "tui") == 0);
    TEST_ASSERT(cfg.tui.enabled == 1);
    TEST_ASSERT(cfg.api_key[0] == '\0');
    TEST_ASSERT(cfg.max_tool_iterations == 128 && cfg.max_history_messages == 128 &&
                cfg.max_history_bytes == 65536 && cfg.request_timeout_sec == 60);
    TEST_ASSERT(cfg.shell.enabled == 1 && cfg.shell.timeout_sec == 600 &&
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
        "  \"sessions_dir\": \"/data/ws-sessions\",\n"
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
    TEST_ASSERT(strcmp(cfg.sessions_dir, "/data/ws-sessions") == 0);
    TEST_ASSERT(strcmp(cfg.tui.session, "s1") == 0);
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

    test_write_file(path, "{\"security\":{\"commands_allow\":[null,\"\",\"echo\",42],"
                          "\"prompt_guard\":[\" \",\"guard\"]}}");
    config_defaults(&cfg);
    TEST_ASSERT(config_load_file(&cfg, path, err, sizeof(err)) == 0);
    TEST_ASSERT(!config_roles_enabled(&cfg.security));
    TEST_ASSERT(cfg.security.commands_allow_count == 1 && cfg.security.prompt_guard_count == 1);
    TEST_ASSERT(config_save_security(path, &cfg.security, err, sizeof(err)) == 0);
    config_defaults(&cfg);
    TEST_ASSERT(config_load_file(&cfg, path, err, sizeof(err)) == 0);
    TEST_ASSERT(!config_roles_enabled(&cfg.security));

    test_write_file(path, "{\"security\":{\"channels_role\":[],\"commands_user_allow\":[]}}");
    config_defaults(&cfg);
    TEST_ASSERT(config_load_file(&cfg, path, err, sizeof(err)) == 0);
    TEST_ASSERT(config_roles_enabled(&cfg.security));
    TEST_ASSERT(!config_shell_is_admin(&cfg.security, "wechat"));
    TEST_ASSERT(!config_tool_allowed(&cfg.security, "mqtt", "shell"));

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

    test_write_file(path, "{\"api_key\": \"abc\\r\\nInjected: 1\"}");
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
    cfg.max_history_bytes = 1024;
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);
    cfg.max_history_bytes = 2 * 1024 * 1024;
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);
    cfg.max_history_bytes = 32768;
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == 0);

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
    cfg.shell.max_output_bytes = 512 * 1024 + 1;
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);
    cfg.shell.max_output_bytes = 512 * 1024;
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == 0);

    config_defaults(&cfg);
    snprintf(cfg.sessions_dir, sizeof(cfg.sessions_dir), "bad\npath");
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);
    cfg.sessions_dir[0] = '\0';

    config_defaults(&cfg);
    cfg.security.commands_user_allow_count = 1;
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);
    cfg.security.commands_user_allow_count = 0;
    cfg.security.channels_role_count = 1;
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);
    strcpy(cfg.security.channels_role[0], "weixin=user");
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == 0);
    strcpy(cfg.security.channels_role[1], "wechat=admin");
    cfg.security.channels_role_count = 2;
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);
    strcpy(cfg.security.channels_role[1], "mqttt=admin");
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);
    TEST_ASSERT(strstr(err, "channels_role[1]") != NULL);
    strcpy(cfg.security.channels_role[1], "mqtt=invalid");
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);
    cfg.security.channels_role_count = 0;

    config_defaults(&cfg);
    cfg.max_tool_iterations = 256;
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == 0);
    cfg.max_tool_iterations = 257;
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);

    config_defaults(&cfg);
    cfg.shell.timeout_sec = 1800;
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == 0);
    cfg.shell.timeout_sec = 1801;
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);

    config_defaults(&cfg);
    snprintf(cfg.api_base, sizeof(cfg.api_base), "ftp://example.com");
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);

    config_defaults(&cfg);
    snprintf(cfg.api_key, sizeof(cfg.api_key), "abc\r\nInjected: 1");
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

    /* At least one channel must be enabled */
    config_defaults(&cfg);
    cfg.tui.enabled = 0;
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);

    /* MQTT enabled requires url */
    config_defaults(&cfg);
    cfg.mqtt.enabled = 1;
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);
    snprintf(cfg.mqtt.url, sizeof(cfg.mqtt.url), "mqtt://127.0.0.1:1883");
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == 0);

    /* Empty MQTT client_id is accepted; channel generates a random id. */
    config_defaults(&cfg);
    cfg.mqtt.enabled = 1;
    snprintf(cfg.mqtt.url, sizeof(cfg.mqtt.url), "mqtt://127.0.0.1:1883");
    cfg.mqtt.client_id[0] = '\0';
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == 0);

    /* MQTT resp_topic must not equal req_topic or use wildcards / $SYS. */
    config_defaults(&cfg);
    cfg.mqtt.enabled = 1;
    snprintf(cfg.mqtt.url, sizeof(cfg.mqtt.url), "mqtt://127.0.0.1:1883");
    snprintf(cfg.mqtt.resp_topic, sizeof(cfg.mqtt.resp_topic), "%s", cfg.mqtt.req_topic);
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);
    snprintf(cfg.mqtt.resp_topic, sizeof(cfg.mqtt.resp_topic), "$SYS/broker");
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);
    snprintf(cfg.mqtt.resp_topic, sizeof(cfg.mqtt.resp_topic), "iot-claw/+/out");
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);
    snprintf(cfg.mqtt.req_topic, sizeof(cfg.mqtt.req_topic), "iot-claw/#");
    snprintf(cfg.mqtt.resp_topic, sizeof(cfg.mqtt.resp_topic), "iot-claw");
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);
    snprintf(cfg.mqtt.req_topic, sizeof(cfg.mqtt.req_topic), "iot-claw/+/req");
    snprintf(cfg.mqtt.resp_topic, sizeof(cfg.mqtt.resp_topic), "iot-claw/dev1/req");
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);

    /* WeChat enabled validation */
    config_defaults(&cfg);
    cfg.tui.enabled = 0;
    cfg.wechat.enabled = 1;
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == 0);
    cfg.wechat.base_url[0] = '\0';
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);

    /* WeCom enabled validation */
    config_defaults(&cfg);
    cfg.tui.enabled = 0;
    cfg.wecom.enabled = 1;
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1); /* missing bot_id */
    snprintf(cfg.wecom.bot_id, sizeof(cfg.wecom.bot_id), "bot-123");
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == 0);
    snprintf(cfg.wecom.url, sizeof(cfg.wecom.url), "https://invalid-scheme.example.com");
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == -1);
    snprintf(cfg.wecom.url, sizeof(cfg.wecom.url), "ws://127.0.0.1:9000");
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == 0);
}

static void test_mqtt_and_wechat_parsing(void) {
    char dir[512];
    test_make_tmpdir(dir, sizeof(dir));
    char path[600];
    snprintf(path, sizeof(path), "%s/channels.json", dir);
    test_write_file(path,
        "{\n"
        "  \"tui\": { \"enabled\": false, \"session\": \"tui-custom\" },\n"
        "  \"mqtt\": {\n"
        "    \"enabled\": true,\n"
        "    \"url\": \"mqtt://127.0.0.1:1883\",\n"
        "    \"client_id\": \"dev-1\",\n"
        "    \"req_topic\": \"dev/in\",\n"
        "    \"resp_topic\": \"dev/out\",\n"
        "    \"qos\": 0,\n"
        "    \"keepalive\": 15,\n"
        "    \"session\": \"mqtt-s1\"\n"
        "  },\n"
        "  \"wechat\": {\n"
        "    \"enabled\": true,\n"
        "    \"base_url\": \"http://127.0.0.1:8080\",\n"
        "    \"token\": \"wx-tok\",\n"
        "    \"poll_timeout_sec\": 10,\n"
        "    \"session\": \"wx-s1\"\n"
        "  },\n"
        "  \"wecom\": {\n"
        "    \"enabled\": true,\n"
        "    \"url\": \"ws://127.0.0.1:9001\",\n"
        "    \"bot_id\": \"wecom-bot-1\",\n"
        "    \"secret\": \"wecom-sec\",\n"
        "    \"session\": \"wecom-s1\"\n"
        "  }\n"
        "}\n");
    struct claw_config cfg;
    char err[256];
    config_defaults(&cfg);
    TEST_ASSERT(config_load_file(&cfg, path, err, sizeof(err)) == 0);
    TEST_ASSERT(cfg.tui.enabled == 0);
    TEST_ASSERT(strcmp(cfg.tui.session, "tui-custom") == 0);
    TEST_ASSERT(cfg.mqtt.enabled == 1);
    TEST_ASSERT(strcmp(cfg.mqtt.url, "mqtt://127.0.0.1:1883") == 0);
    TEST_ASSERT(strcmp(cfg.mqtt.client_id, "dev-1") == 0);
    TEST_ASSERT(strcmp(cfg.mqtt.req_topic, "dev/in") == 0);
    TEST_ASSERT(strcmp(cfg.mqtt.resp_topic, "dev/out") == 0);
    TEST_ASSERT(cfg.mqtt.qos == 0 && cfg.mqtt.keepalive == 15);
    TEST_ASSERT(strcmp(cfg.mqtt.session, "mqtt-s1") == 0);
    TEST_ASSERT(cfg.wechat.enabled == 1);
    TEST_ASSERT(strcmp(cfg.wechat.base_url, "http://127.0.0.1:8080") == 0);
    TEST_ASSERT(strcmp(cfg.wechat.token, "wx-tok") == 0);
    TEST_ASSERT(cfg.wechat.poll_timeout_sec == 10);
    TEST_ASSERT(strcmp(cfg.wechat.session, "wx-s1") == 0);
    TEST_ASSERT(cfg.wecom.enabled == 1);
    TEST_ASSERT(strcmp(cfg.wecom.url, "ws://127.0.0.1:9001") == 0);
    TEST_ASSERT(strcmp(cfg.wecom.bot_id, "wecom-bot-1") == 0);
    TEST_ASSERT(strcmp(cfg.wecom.secret, "wecom-sec") == 0);
    TEST_ASSERT(strcmp(cfg.wecom.session, "wecom-s1") == 0);
    TEST_ASSERT(config_validate(&cfg, err, sizeof(err)) == 0);
    test_remove_tree(dir);
}

static void test_save_wechat_credentials(void) {
    char dir[512];
    test_make_tmpdir(dir, sizeof(dir));
    char path[600];
    snprintf(path, sizeof(path), "%s/config.json", dir);
    test_write_file(path,
        "{\n"
        "  \"model\": \"custom-model\",\n"
        "  \"api_key\": \"sk-keep\",\n"
        "  \"wechat\": {\n"
        "    \"enabled\": true,\n"
        "    \"base_url\": \"http://127.0.0.1:9999\",\n"
        "    \"token\": \"old-tok\",\n"
        "    \"session\": \"wx-keep\"\n"
        "  }\n"
        "}\n");

    char err[256];
    TEST_ASSERT(config_save_wechat_credentials(
                    path, "new-tok-123", "https://ilinkai.weixin.qq.com", "bot-acct", err, sizeof(err)) == 0);

    struct claw_config cfg;
    config_defaults(&cfg);
    TEST_ASSERT(config_load_file(&cfg, path, err, sizeof(err)) == 0);
    TEST_ASSERT(strcmp(cfg.model, "custom-model") == 0);
    TEST_ASSERT(strcmp(cfg.api_key, "sk-keep") == 0);
    TEST_ASSERT(cfg.wechat.enabled == 1);
    TEST_ASSERT(strcmp(cfg.wechat.token, "new-tok-123") == 0);
    TEST_ASSERT(strcmp(cfg.wechat.base_url, "https://ilinkai.weixin.qq.com") == 0);
    TEST_ASSERT(strcmp(cfg.wechat.account_id, "bot-acct") == 0);
    TEST_ASSERT(strcmp(cfg.wechat.session, "wx-keep") == 0);

    /* Creating a new file when path does not exist */
    char fresh[600];
    snprintf(fresh, sizeof(fresh), "%s/fresh.json", dir);
    TEST_ASSERT(config_save_wechat_credentials(
                    fresh, "fresh-tok", "https://ilinkai.weixin.qq.com", "bot-acct", err, sizeof(err)) == 0);
    config_defaults(&cfg);
    TEST_ASSERT(config_load_file(&cfg, fresh, err, sizeof(err)) == 0);
    TEST_ASSERT(strcmp(cfg.wechat.token, "fresh-tok") == 0);
    TEST_ASSERT(strcmp(cfg.wechat.base_url, "https://ilinkai.weixin.qq.com") == 0);

    /* Invalid JSON must fail without clobbering */
    char bad[600];
    snprintf(bad, sizeof(bad), "%s/bad.json", dir);
    test_write_file(bad, "{ not json");
    TEST_ASSERT(config_save_wechat_credentials(
                    bad, "tok", "https://ilinkai.weixin.qq.com", "bot-acct", err, sizeof(err)) == -1);

    /* Invalid base_url scheme and overlong token/base_url rejected */
    TEST_ASSERT(config_save_wechat_credentials(
                    path, "tok", "ftp://bad.example.com", "bot-acct", err, sizeof(err)) == -1);
    char big_tok[600];
    memset(big_tok, 'x', sizeof(big_tok) - 1);
    big_tok[sizeof(big_tok) - 1] = '\0';
    TEST_ASSERT(config_save_wechat_credentials(
                    path, big_tok, "https://ilinkai.weixin.qq.com", "bot-acct", err, sizeof(err)) == -1);
    char big_url[300];
    memcpy(big_url, "https://", 8);
    memset(big_url + 8, 'a', sizeof(big_url) - 9);
    big_url[sizeof(big_url) - 1] = '\0';
    TEST_ASSERT(config_save_wechat_credentials(
                    path, "tok", big_url, "bot-acct", err, sizeof(err)) == -1);
    char big_acct[200];
    memset(big_acct, 'a', sizeof(big_acct) - 1);
    big_acct[sizeof(big_acct) - 1] = '\0';
    TEST_ASSERT(config_save_wechat_credentials(
                    path, "tok", "https://ilinkai.weixin.qq.com", big_acct, err, sizeof(err)) == -1);

    test_remove_tree(dir);
}

static void test_config_fifo_rejected_without_blocking(void) {
    char dir[512];
    test_make_tmpdir(dir, sizeof(dir));
    char path[600];
    snprintf(path, sizeof(path), "%s/config.json", dir);
    TEST_ASSERT(mkfifo(path, 0644) == 0);
    struct claw_config cfg;
    config_defaults(&cfg);
    char err[256];
    TEST_ASSERT(config_load_file(&cfg, path, err, sizeof(err)) == -1);
    test_remove_tree(dir);
}

static void test_save_models_env_key_fallback(void) {
    char dir[512];
    test_make_tmpdir(dir, sizeof(dir));
    char path[600];
    snprintf(path, sizeof(path), "%s/config.json", dir);
    char err[256];
    struct claw_config cfg;

    /* No old model_list: fall back to the stored top-level api_key, never persist env key. */
    test_write_file(path,
        "{\n"
        "  \"model\": \"m1\",\n"
        "  \"api_base\": \"http://127.0.0.1:1/v1\",\n"
        "  \"api_key\": \"stored-key\"\n"
        "}\n");
    config_defaults(&cfg);
    TEST_ASSERT(config_load_file(&cfg, path, err, sizeof(err)) == 0);
    TEST_ASSERT(cfg.model_count >= 1);
    snprintf(cfg.api_key, sizeof(cfg.api_key), "env-key");
    snprintf(cfg.models[0].api_key, sizeof(cfg.models[0].api_key), "env-key");
    TEST_ASSERT(config_save_models(path, &cfg, "env-key", err, sizeof(err)) == 0);
    config_defaults(&cfg);
    TEST_ASSERT(config_load_file(&cfg, path, err, sizeof(err)) == 0);
    TEST_ASSERT(strcmp(cfg.api_key, "stored-key") == 0);
    TEST_ASSERT(cfg.model_count >= 1);
    TEST_ASSERT(strcmp(cfg.models[0].api_key, "stored-key") == 0);

    /* Existing model_list entry's non-env key wins over the top-level key. */
    test_write_file(path,
        "{\n"
        "  \"model\": \"m1\",\n"
        "  \"api_base\": \"http://127.0.0.1:1/v1\",\n"
        "  \"api_key\": \"top-key\",\n"
        "  \"model_list\": [{\"model_name\":\"m1\",\"model\":\"m1\",\"provider\":\"openai\","
        "\"api_base\":\"http://127.0.0.1:1/v1\",\"api_key\":\"old-model-key\",\"enabled\":true}]\n"
        "}\n");
    config_defaults(&cfg);
    TEST_ASSERT(config_load_file(&cfg, path, err, sizeof(err)) == 0);
    TEST_ASSERT(cfg.model_count >= 1);
    snprintf(cfg.api_key, sizeof(cfg.api_key), "env-key");
    snprintf(cfg.models[0].api_key, sizeof(cfg.models[0].api_key), "env-key");
    TEST_ASSERT(config_save_models(path, &cfg, "env-key", err, sizeof(err)) == 0);
    config_defaults(&cfg);
    TEST_ASSERT(config_load_file(&cfg, path, err, sizeof(err)) == 0);
    TEST_ASSERT(strcmp(cfg.api_key, "old-model-key") == 0);
    TEST_ASSERT(strcmp(cfg.models[0].api_key, "old-model-key") == 0);

    /* When no stored key exists, the environment key is not written to disk. */
    test_write_file(path,
        "{\n"
        "  \"model\": \"m1\",\n"
        "  \"api_base\": \"http://127.0.0.1:1/v1\",\n"
        "  \"api_key\": \"\"\n"
        "}\n");
    config_defaults(&cfg);
    TEST_ASSERT(config_load_file(&cfg, path, err, sizeof(err)) == 0);
    TEST_ASSERT(cfg.model_count >= 1);
    snprintf(cfg.api_key, sizeof(cfg.api_key), "env-key");
    snprintf(cfg.models[0].api_key, sizeof(cfg.models[0].api_key), "env-key");
    TEST_ASSERT(config_save_models(path, &cfg, "env-key", err, sizeof(err)) == 0);
    config_defaults(&cfg);
    TEST_ASSERT(config_load_file(&cfg, path, err, sizeof(err)) == 0);
    TEST_ASSERT(cfg.api_key[0] == '\0');
    TEST_ASSERT(cfg.models[0].api_key[0] == '\0');

    test_remove_tree(dir);
}

static void test_model_list_sync_consistency(void) {
    struct claw_config cfg;
    config_defaults(&cfg);
    cfg.model_count = 2;
    snprintf(cfg.models[0].model_name, sizeof(cfg.models[0].model_name), "placeholder");
    snprintf(cfg.models[0].model, sizeof(cfg.models[0].model), "gpt-4o-mini");
    snprintf(cfg.models[0].api_base, sizeof(cfg.models[0].api_base), "https://api.openai.com/v1");
    cfg.models[0].api_key[0] = '\0';
    cfg.models[0].enabled = 1;

    snprintf(cfg.models[1].model_name, sizeof(cfg.models[1].model_name), "deepseek");
    snprintf(cfg.models[1].model, sizeof(cfg.models[1].model), "deepseek-chat");
    snprintf(cfg.models[1].api_base, sizeof(cfg.models[1].api_base), "https://api.deepseek.com/v1");
    snprintf(cfg.models[1].api_key, sizeof(cfg.models[1].api_key), "sk-valid-key-123456");
    cfg.models[1].enabled = 1;

    config_sync_active_model(&cfg);
    TEST_ASSERT(config_has_enabled_model(&cfg) == 1);
    TEST_ASSERT(strcmp(cfg.model, "deepseek-chat") == 0);
    TEST_ASSERT(strcmp(cfg.api_base, "https://api.deepseek.com/v1") == 0);
    TEST_ASSERT(strcmp(cfg.api_key, "sk-valid-key-123456") == 0);
    TEST_ASSERT(config_active_model_index(&cfg) == 1);
    cfg.models[1].enabled = 0;
    TEST_ASSERT(config_active_model_index(&cfg) == cfg.model_count);
    TEST_ASSERT(config_model_target_index(&cfg) == 0);
    cfg.models[0].enabled = 0;
    TEST_ASSERT(!config_has_enabled_model(&cfg));
}

int main(void) {
    test_defaults_then_overrides();
    test_missing_file_and_errors();
    test_validate();
    test_mqtt_and_wechat_parsing();
    test_save_wechat_credentials();
    test_config_fifo_rejected_without_blocking();
    test_save_models_env_key_fallback();
    test_model_list_sync_consistency();
    printf("test_config: OK\n");
    return 0;
}
