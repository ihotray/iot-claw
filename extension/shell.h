#ifndef CLAW_SHELL_H
#define CLAW_SHELL_H

#include <stdatomic.h>
#include <stddef.h>

struct shell_options {
    const char *cwd;
    int timeout_sec;
    size_t max_output_bytes;
    const _Atomic int *cancel;
    const char *const *deny_patterns;
    size_t deny_pattern_count;
    const char *const *allow_patterns;
    size_t allow_pattern_count;
};

struct shell_result {
    int exit_code;
    int timed_out;
    int truncated;
    char *stdout_buf;
    size_t stdout_len;
    char *stderr_buf;
    size_t stderr_len;
    char *error;
};

int shell_exec(const char *command, const struct shell_options *opts, struct shell_result *res);
void shell_result_free(struct shell_result *res);

#endif
