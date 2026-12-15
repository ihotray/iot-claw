#include "config.h"
#include "secret.h"
#include "tests/test_util.h"

static void test_env_override_and_fallback(void) {
    struct claw_config cfg;
    char err[256];
    config_defaults(&cfg);
    snprintf(cfg.api_key, sizeof(cfg.api_key), "config-key");

    TEST_ASSERT(setenv("IOT_CLAW_API_KEY", "env-key", 1) == 0);
    TEST_ASSERT(secret_resolve_api_key(&cfg, err, sizeof(err)) == 0);
    TEST_ASSERT(strcmp(cfg.api_key, "env-key") == 0);

    TEST_ASSERT(unsetenv("IOT_CLAW_API_KEY") == 0);
    snprintf(cfg.api_key, sizeof(cfg.api_key), "config-key");
    TEST_ASSERT(secret_resolve_api_key(&cfg, err, sizeof(err)) == 0);
    TEST_ASSERT(strcmp(cfg.api_key, "config-key") == 0);

    TEST_ASSERT(setenv("IOT_CLAW_API_KEY", "", 1) == 0);
    snprintf(cfg.api_key, sizeof(cfg.api_key), "config-key");
    TEST_ASSERT(secret_resolve_api_key(&cfg, err, sizeof(err)) == 0);
    TEST_ASSERT(strcmp(cfg.api_key, "config-key") == 0);

    TEST_ASSERT(unsetenv("IOT_CLAW_API_KEY") == 0);
    cfg.api_key[0] = '\0';
    snprintf(err, sizeof(err), "old");
    TEST_ASSERT(secret_resolve_api_key(&cfg, err, sizeof(err)) == -1);
    TEST_ASSERT(err[0] != '\0');
    TEST_ASSERT(cfg.api_key[0] == '\0');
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

int main(void) {
    test_env_override_and_fallback();
    test_redaction();
    printf("test_secret: OK\n");
    return 0;
}
