#include "config.h"
#include "secret.h"
#include "tests/test_util.h"

static void test_env_override_and_fallback(void) {
    struct claw_config cfg;
    char err[256];
    config_defaults(&cfg);
    snprintf(cfg.api_key, sizeof(cfg.api_key), "config-key");

    TEST_ASSERT(setenv("IOT_CLAW_API_KEY", "env-key", 1) == 0);
    TEST_ASSERT(secret_resolve_all(&cfg, err, sizeof(err)) == 0);
    TEST_ASSERT(strcmp(cfg.api_key, "env-key") == 0);

    TEST_ASSERT(unsetenv("IOT_CLAW_API_KEY") == 0);
    snprintf(cfg.api_key, sizeof(cfg.api_key), "config-key");
    TEST_ASSERT(secret_resolve_all(&cfg, err, sizeof(err)) == 0);
    TEST_ASSERT(strcmp(cfg.api_key, "config-key") == 0);

    TEST_ASSERT(setenv("IOT_CLAW_API_KEY", "", 1) == 0);
    snprintf(cfg.api_key, sizeof(cfg.api_key), "config-key");
    TEST_ASSERT(secret_resolve_all(&cfg, err, sizeof(err)) == 0);
    TEST_ASSERT(strcmp(cfg.api_key, "config-key") == 0);

    TEST_ASSERT(unsetenv("IOT_CLAW_API_KEY") == 0);
    cfg.api_key[0] = '\0';
    snprintf(err, sizeof(err), "old");
    TEST_ASSERT(secret_resolve_all(&cfg, err, sizeof(err)) == -1);
    TEST_ASSERT(err[0] != '\0');
    TEST_ASSERT(cfg.api_key[0] == '\0');

    /* WeChat token and MQTT password resolution */
    snprintf(cfg.api_key, sizeof(cfg.api_key), "k");
    cfg.wechat.enabled = 1;
    TEST_ASSERT(unsetenv("IOT_CLAW_WECHAT_TOKEN") == 0);
    TEST_ASSERT(secret_resolve_all(&cfg, err, sizeof(err)) == -1);
    TEST_ASSERT(setenv("IOT_CLAW_WECHAT_TOKEN", "wx-env", 1) == 0);
    strcpy(cfg.wechat.token, "stored-token");
    strcpy(cfg.wechat.account_id, "stored-account");
    cfg.mqtt.enabled = 1;
    TEST_ASSERT(setenv("IOT_CLAW_MQTT_PASSWORD", "mqtt-env-pw", 1) == 0);
    TEST_ASSERT(secret_resolve_all(&cfg, err, sizeof(err)) == 0);
    TEST_ASSERT(strcmp(cfg.wechat.token, "wx-env") == 0);
    TEST_ASSERT(!cfg.wechat.account_id[0]);
    TEST_ASSERT(strcmp(cfg.mqtt.password, "mqtt-env-pw") == 0);
    TEST_ASSERT(unsetenv("IOT_CLAW_WECHAT_TOKEN") == 0);
    TEST_ASSERT(unsetenv("IOT_CLAW_MQTT_PASSWORD") == 0);
}

static void test_env_overrides_active_model_and_gateway_token(void) {
    struct claw_config cfg;
    char err[256];
    config_defaults(&cfg);
    snprintf(cfg.model, sizeof(cfg.model), "m1");
    snprintf(cfg.api_base, sizeof(cfg.api_base), "http://127.0.0.1:1/v1");
    snprintf(cfg.api_key, sizeof(cfg.api_key), "config-key");
    snprintf(cfg.gateway.auth_token, sizeof(cfg.gateway.auth_token), "config-gw");
    cfg.gateway.enabled = 1;
    struct model_config *m = &cfg.models[0];
    snprintf(m->model_name, sizeof(m->model_name), "m1");
    snprintf(m->model, sizeof(m->model), "m1");
    snprintf(m->provider, sizeof(m->provider), "openai");
    snprintf(m->api_base, sizeof(m->api_base), "http://127.0.0.1:1/v1");
    snprintf(m->api_key, sizeof(m->api_key), "config-key");
    m->enabled = 1;
    cfg.model_count = 1;

    TEST_ASSERT(setenv("IOT_CLAW_API_KEY", "env-key", 1) == 0);
    TEST_ASSERT(setenv("IOT_CLAW_GATEWAY_TOKEN", "env-gw", 1) == 0);
    TEST_ASSERT(secret_resolve_all(&cfg, err, sizeof(err)) == 0);
    config_sync_active_model(&cfg);
    TEST_ASSERT(strcmp(cfg.api_key, "env-key") == 0);
    TEST_ASSERT(strcmp(cfg.models[0].api_key, "env-key") == 0);
    TEST_ASSERT(strcmp(cfg.gateway.auth_token, "env-gw") == 0);
    TEST_ASSERT(unsetenv("IOT_CLAW_API_KEY") == 0);
    TEST_ASSERT(unsetenv("IOT_CLAW_GATEWAY_TOKEN") == 0);
}

static void test_redaction(void) {
    char *r = secret_redact_dup("sk-123", "failed sk-123 key");
    TEST_ASSERT(r != NULL);
    TEST_ASSERT(strcmp(r, "failed *** key") == 0);
    free(r);

    r = secret_redact_dup("sk-123", "sk-123 twice sk-123");
    TEST_ASSERT(r != NULL);
    TEST_ASSERT(strcmp(r, "*** twice ***") == 0);
    free(r);

    r = secret_redact_dup("", "unchanged");
    TEST_ASSERT(r != NULL);
    TEST_ASSERT(strcmp(r, "unchanged") == 0);
    free(r);

    r = secret_redact_dup(NULL, "unchanged");
    TEST_ASSERT(r != NULL);
    TEST_ASSERT(strcmp(r, "unchanged") == 0);
    free(r);
}

static void test_env_scrub(void) {
    struct claw_config cfg;
    char err[256];
    config_defaults(&cfg);
    TEST_ASSERT(setenv("IOT_CLAW_API_KEY", "scrub-secret-xyz", 1) == 0);
    TEST_ASSERT(setenv("IOT_CLAW_UNRELATED_TEST_ENV", "banana", 1) == 0);
    TEST_ASSERT(secret_resolve_all(&cfg, err, sizeof(err)) == 0);
    secret_scrub_env(&cfg);
    TEST_ASSERT(getenv("IOT_CLAW_API_KEY") == NULL);
    const char *unrelated = getenv("IOT_CLAW_UNRELATED_TEST_ENV");
    TEST_ASSERT(unrelated != NULL && strcmp(unrelated, "banana") == 0);
    TEST_ASSERT(unsetenv("IOT_CLAW_UNRELATED_TEST_ENV") == 0);

    FILE *f = fopen("/proc/self/environ", "rb");
    TEST_ASSERT(f != NULL);
    char buf[65536];
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    TEST_ASSERT(n > 0 && n < sizeof(buf));
    TEST_ASSERT(memmem(buf, n, "scrub-secret-xyz", strlen("scrub-secret-xyz")) == NULL);

    /* A short secret must not wipe unrelated environment values. */
    config_defaults(&cfg);
    snprintf(cfg.api_key, sizeof(cfg.api_key), "a");
    TEST_ASSERT(setenv("IOT_CLAW_UNRELATED_TEST_ENV", "banana", 1) == 0);
    secret_scrub_env(&cfg);
    unrelated = getenv("IOT_CLAW_UNRELATED_TEST_ENV");
    TEST_ASSERT(unrelated != NULL && strcmp(unrelated, "banana") == 0);
    TEST_ASSERT(unsetenv("IOT_CLAW_UNRELATED_TEST_ENV") == 0);
}

int main(void) {
    test_env_override_and_fallback();
    test_env_overrides_active_model_and_gateway_token();
    test_redaction();
    test_env_scrub();
    printf("test_secret: OK\n");
    return 0;
}
