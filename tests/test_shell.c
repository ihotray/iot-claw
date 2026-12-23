#include "extension/shell.h"
#include "tests/test_util.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>

static double now_sec(void) {
    struct timespec ts;
    TEST_ASSERT(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int contains_len(const char *buf, size_t len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) return 1;
    if (len < nlen) return 0;
    for (size_t i = 0; i + nlen <= len; i++) {
        if (memcmp(buf + i, needle, nlen) == 0) return 1;
    }
    return 0;
}

static void test_basic_and_failure(void) {
    struct shell_result res = {0};
    struct shell_options opts = {"/tmp", 5, 65536, NULL, NULL, 0, NULL, 0};
    TEST_ASSERT(shell_exec("printf hello", &opts, &res) == 0);
    TEST_ASSERT(res.exit_code == 0);
    TEST_ASSERT(res.stdout_len == 5);
    TEST_ASSERT(strcmp(res.stdout_buf, "hello") == 0);
    TEST_ASSERT(res.stderr_len == 0);
    TEST_ASSERT(!res.timed_out && !res.truncated);
    TEST_ASSERT(res.error == NULL);
    shell_result_free(&res);

    char dir[512];
    test_make_tmpdir(dir, sizeof(dir));
    char *cwd_res = NULL;
    (void)cwd_res;
    opts.cwd = dir;
    TEST_ASSERT(shell_exec("pwd", &opts, &res) == 0);
    TEST_ASSERT(res.exit_code == 0);
    TEST_ASSERT(strstr(res.stdout_buf, dir) != NULL);
    shell_result_free(&res);

    opts.cwd = "/tmp";
    TEST_ASSERT(shell_exec("echo oops >&2; exit 7", &opts, &res) == 0);
    TEST_ASSERT(res.exit_code == 7);
    TEST_ASSERT(strstr(res.stderr_buf, "oops") != NULL);
    TEST_ASSERT(!res.timed_out);
    shell_result_free(&res);
    test_remove_tree(dir);
}

static void test_timeout_kills_group(void) {
    struct shell_options opts = {"/tmp", 1, 65536, NULL, NULL, 0, NULL, 0};
    struct shell_result res = {0};
    double start = now_sec();
    TEST_ASSERT(shell_exec("echo $$; sleep 5", &opts, &res) == 0);
    double elapsed = now_sec() - start;
    TEST_ASSERT(res.timed_out == 1);
    TEST_ASSERT(elapsed < 3.0);
    TEST_ASSERT(res.stdout_len > 0);
    long pid = strtol(res.stdout_buf, NULL, 10);
    TEST_ASSERT(pid > 0);
    int gone = 0;
    for (int i = 0; i < 100; i++) {
        if (kill((pid_t)pid, 0) == -1 && errno == ESRCH) {
            gone = 1;
            break;
        }
        usleep(10000);
    }
    TEST_ASSERT(gone);
    shell_result_free(&res);
}

static void test_timeout_kills_descendants(void) {
    struct shell_options opts = {"/tmp", 1, 65536, NULL, NULL, 0, NULL, 0};
    struct shell_result res = {0};
    double start = now_sec();
    TEST_ASSERT(shell_exec("sleep 30 & echo $!; wait", &opts, &res) == 0);
    double elapsed = now_sec() - start;
    TEST_ASSERT(res.timed_out == 1);
    TEST_ASSERT(elapsed < 3.0);
    TEST_ASSERT(res.stdout_len > 0);
    long child_pid = strtol(res.stdout_buf, NULL, 10);
    TEST_ASSERT(child_pid > 0);
    int gone = 0;
    for (int i = 0; i < 150; i++) {
        if (kill((pid_t)child_pid, 0) == -1 && errno == ESRCH) {
            gone = 1;
            break;
        }
        usleep(10000);
    }
    TEST_ASSERT(gone);
    shell_result_free(&res);
}

static void test_continuous_output_timeout(void) {
    struct shell_options opts = {"/tmp", 1, 65536, NULL, NULL, 0, NULL, 0};
    struct shell_result res = {0};
    double start = now_sec();
    TEST_ASSERT(shell_exec("yes & yes & yes & wait", &opts, &res) == 0);
    double elapsed = now_sec() - start;
    TEST_ASSERT(res.timed_out == 1);
    TEST_ASSERT(elapsed < 2.0);
    shell_result_free(&res);
}

static _Atomic int s_cancel_flag;
static void *cancel_after_delay(void *arg) {
    (void)arg;
    usleep(100 * 1000);
    atomic_store_explicit(&s_cancel_flag, 1, memory_order_relaxed);
    return NULL;
}

static void test_cancellation(void) {
    atomic_store_explicit(&s_cancel_flag, 0, memory_order_relaxed);
    pthread_t tid;
    TEST_ASSERT(pthread_create(&tid, NULL, cancel_after_delay, NULL) == 0);
    struct shell_options opts = {"/tmp", 5, 65536, &s_cancel_flag, NULL, 0, NULL, 0};
    struct shell_result res = {0};
    double start = now_sec();
    TEST_ASSERT(shell_exec("sleep 5", &opts, &res) == -1);
    double elapsed = now_sec() - start;
    TEST_ASSERT(elapsed < 2.0);
    TEST_ASSERT(res.error != NULL && strstr(res.error, "cancelled") != NULL);
    shell_result_free(&res);
    pthread_join(tid, NULL);
}

static void test_truncation(void) {
    struct shell_options opts = {"/tmp", 2, 16, NULL, NULL, 0, NULL, 0};
    struct shell_result res = {0};
    TEST_ASSERT(shell_exec("printf 'abcdefghijklmnopqrstuvwxyz'", &opts, &res) == 0);
    TEST_ASSERT(res.exit_code == 0);
    TEST_ASSERT(res.truncated == 1);
    TEST_ASSERT(res.stdout_len + res.stderr_len <= 16);
    TEST_ASSERT(res.stdout_len > 0);
    shell_result_free(&res);
}

static void test_env_isolation(void) {
    TEST_ASSERT(setenv("IOT_CLAW_API_KEY", "sk-secret-value", 1) == 0);
    TEST_ASSERT(setenv("MY_TOKEN", "tok", 1) == 0);
    TEST_ASSERT(setenv("SOME_SECRET", "hidden", 1) == 0);
    struct shell_options opts = {"/tmp", 5, 65536, NULL, NULL, 0, NULL, 0};
    struct shell_result res = {0};
    TEST_ASSERT(shell_exec("env", &opts, &res) == 0);
    TEST_ASSERT(res.exit_code == 0);
    TEST_ASSERT(contains_len(res.stdout_buf, res.stdout_len, "PATH="));
    TEST_ASSERT(!contains_len(res.stdout_buf, res.stdout_len, "sk-secret-value"));
    TEST_ASSERT(!contains_len(res.stdout_buf, res.stdout_len, "MY_TOKEN"));
    TEST_ASSERT(!contains_len(res.stdout_buf, res.stdout_len, "SOME_SECRET"));
    shell_result_free(&res);
    unsetenv("IOT_CLAW_API_KEY");
    unsetenv("MY_TOKEN");
    unsetenv("SOME_SECRET");
}

static void test_setup_errors(void) {
    struct shell_options opts = {"/tmp", 5, 65536, NULL, NULL, 0, NULL, 0};
    struct shell_result res = {0};
    TEST_ASSERT(shell_exec("", &opts, &res) == -1);
    TEST_ASSERT(res.error != NULL && res.error[0] != '\0');
    shell_result_free(&res);

    memset(&res, 0, sizeof(res));
    opts.cwd = "/tmp/iot-claw-no-such-dir-xyz";
    TEST_ASSERT(shell_exec("printf hi", &opts, &res) == -1);
    TEST_ASSERT(res.error != NULL && res.error[0] != '\0');
    shell_result_free(&res);
}

static void test_deny_patterns(void) {
    const char *patterns[] = {"rm -rf", "iptables -F", "passwd"};
    struct shell_options opts = {"/tmp", 5, 65536, NULL, patterns, 3, NULL, 0};
    struct shell_result res = {0};

    TEST_ASSERT(shell_exec("rm -rf /tmp/nonexistent-test-dir", &opts, &res) == -1);
    TEST_ASSERT(res.error != NULL && strstr(res.error, "safety policy") != NULL);
    shell_result_free(&res);

    TEST_ASSERT(shell_exec("sudo IPTABLES -f", &opts, &res) == -1);
    TEST_ASSERT(res.error != NULL && strstr(res.error, "safety policy") != NULL);
    shell_result_free(&res);

    /* Extra whitespace/tabs cannot evade deny_patterns. */
    TEST_ASSERT(shell_exec("rm\t  -rf /tmp/nonexistent-test-dir", &opts, &res) == -1);
    TEST_ASSERT(res.error != NULL && strstr(res.error, "safety policy") != NULL);
    shell_result_free(&res);

    TEST_ASSERT(shell_exec("printf safe", &opts, &res) == 0);
    TEST_ASSERT(res.exit_code == 0 && strcmp(res.stdout_buf, "safe") == 0);
    shell_result_free(&res);
}

static void test_allow_patterns(void) {
    const char *allow[] = {"printf", "echo"};
    struct shell_options opts = {"/tmp", 5, 65536, NULL, NULL, 0, allow, 2};
    struct shell_result res = {0};

    TEST_ASSERT(shell_exec("printf ok", &opts, &res) == 0);
    TEST_ASSERT(res.exit_code == 0 && strcmp(res.stdout_buf, "ok") == 0);
    shell_result_free(&res);

    TEST_ASSERT(shell_exec("ls /tmp", &opts, &res) == -1);
    TEST_ASSERT(res.error != NULL && strstr(res.error, "allowlist") != NULL);
    shell_result_free(&res);

    TEST_ASSERT(shell_exec("printf ok; ls", &opts, &res) == -1);
    TEST_ASSERT(res.error != NULL && strstr(res.error, "allowlist") != NULL);
    shell_result_free(&res);

    /* Quotes, backslashes, globs, and ${...} are rejected in allowlist mode. */
    TEST_ASSERT(shell_exec("printf 'ok'", &opts, &res) == -1);
    shell_result_free(&res);
    TEST_ASSERT(shell_exec("printf \"ok\"", &opts, &res) == -1);
    shell_result_free(&res);
    TEST_ASSERT(shell_exec("printf o\\k", &opts, &res) == -1);
    shell_result_free(&res);
    TEST_ASSERT(shell_exec("printf ok*", &opts, &res) == -1);
    shell_result_free(&res);
    TEST_ASSERT(shell_exec("printf ${HOME}", &opts, &res) == -1);
    shell_result_free(&res);

    allow[1] = "echo status";
    TEST_ASSERT(shell_exec("echo status ok", &opts, &res) == 0);
    shell_result_free(&res);
    TEST_ASSERT(shell_exec("echo statusX", &opts, &res) == -1);
    shell_result_free(&res);
    TEST_ASSERT(shell_exec("echo unrelated", &opts, &res) == -1);
    shell_result_free(&res);
    allow[1] = "echo";

    /* Reject arbitrary path basename spoofing and traversal under system dirs. */
    TEST_ASSERT(shell_exec("/tmp/echo hi", &opts, &res) == -1);
    TEST_ASSERT(res.error != NULL && strstr(res.error, "allowlist") != NULL);
    shell_result_free(&res);

    TEST_ASSERT(shell_exec("./echo hi", &opts, &res) == -1);
    TEST_ASSERT(res.error != NULL && strstr(res.error, "allowlist") != NULL);
    shell_result_free(&res);

    TEST_ASSERT(shell_exec("/bin/../tmp/echo hi", &opts, &res) == -1);
    TEST_ASSERT(res.error != NULL && strstr(res.error, "allowlist") != NULL);
    shell_result_free(&res);

    /* Standard system prefix with plain basename is allowed. */
    TEST_ASSERT(shell_exec("/usr/bin/printf sysok", &opts, &res) == 0);
    TEST_ASSERT(res.exit_code == 0 && strcmp(res.stdout_buf, "sysok") == 0);
    shell_result_free(&res);
}

int main(void) {
    test_basic_and_failure();
    test_timeout_kills_group();
    test_timeout_kills_descendants();
    test_continuous_output_timeout();
    test_cancellation();
    test_truncation();
    test_env_isolation();
    test_setup_errors();
    test_deny_patterns();
    test_allow_patterns();
    printf("test_shell: OK\n");
    return 0;
}
