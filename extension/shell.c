#include "extension/shell.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void set_error(struct shell_result *res, const char *msg) {
    res->error = strdup(msg);
}

static double now_sec(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void kill_process_group(pid_t pid) {
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL);
}

static char **build_env(void) {
    static const char *allowed[] = {
        "PATH", "HOME", "LANG", "LC_ALL", "TERM", "TMPDIR", "USER",
        "SSL_CERT_FILE", "SSL_CERT_DIR",
        "http_proxy", "https_proxy", "HTTP_PROXY", "HTTPS_PROXY",
        "no_proxy", "NO_PROXY", NULL
    };
    size_t count = 0;
    while (allowed[count]) count++;
    char **envp = (char **)calloc(count + 1, sizeof(char *));
    if (!envp) return NULL;
    size_t out = 0;
    for (size_t i = 0; i < count; i++) {
        const char *val = getenv(allowed[i]);
        if (!val) continue;
        size_t nlen = strlen(allowed[i]);
        size_t vlen = strlen(val);
        char *entry = (char *)malloc(nlen + vlen + 2);
        if (!entry) continue;
        memcpy(entry, allowed[i], nlen);
        entry[nlen] = '=';
        memcpy(entry + nlen + 1, val, vlen + 1);
        envp[out++] = entry;
    }
    envp[out] = NULL;
    return envp;
}

static void free_env(char **envp) {
    if (!envp) return;
    for (char **p = envp; *p; p++) free(*p);
    free(envp);
}

static int append_output(char **buf, size_t *len, const char *data, size_t n) {
    char *grown = (char *)realloc(*buf, *len + n + 1);
    if (!grown) return -1;
    *buf = grown;
    memcpy(grown + *len, data, n);
    *len += n;
    grown[*len] = '\0';
    return 0;
}

void shell_result_free(struct shell_result *res) {
    if (!res) return;
    free(res->stdout_buf);
    free(res->stderr_buf);
    free(res->error);
    memset(res, 0, sizeof(*res));
}

static int contains_substr_ci(const char *s, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) return 0;
    for (const char *p = s; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return 1;
    }
    return 0;
}

static int contains_substr_norm_ci(const char *s, const char *needle) {
    if (contains_substr_ci(s, needle)) return 1;
    size_t slen = strlen(s);
    char *norm = (char *)malloc(slen + 1);
    if (!norm) return 0;
    size_t out = 0;
    int prev_ws = 0;
    for (size_t i = 0; i < slen; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (isspace(ch)) {
            if (!prev_ws && out > 0) norm[out++] = ' ';
            prev_ws = 1;
        } else {
            norm[out++] = (char)ch;
            prev_ws = 0;
        }
    }
    while (out > 0 && norm[out - 1] == ' ') out--;
    norm[out] = '\0';
    int matched = contains_substr_ci(norm, needle);
    free(norm);
    return matched;
}

static int shell_cmd_allowed(const char *command, const char *const *allow_patterns, size_t count) {
    if (!allow_patterns || count == 0) return 1;
    /* When allowlist is active, forbid shell metacharacters, quoting, escapes and globs
     * so /bin/sh -c cannot split or obfuscate tokens past deny_patterns. */
    for (const char *p = command; *p; p++) {
        unsigned char ch = (unsigned char)*p;
        if (ch == ';' || ch == '|' || ch == '&' || ch == '`' || ch == '>' || ch == '<' ||
            ch == '\'' || ch == '"' || ch == '\\' || ch == '*' || ch == '?' ||
            ch == '[' || ch == ']' || ch == '\n' || ch == '\r' ||
            (ch == '$' && (p[1] == '(' || p[1] == '{'))) {
            return 0;
        }
    }
    const char *s = command;
    while (*s && isspace((unsigned char)*s)) s++;
    const char *e = s;
    while (*e && !isspace((unsigned char)*e)) e++;
    size_t tlen = (size_t)(e - s);
    if (tlen == 0) return 0;

    /* Match complete words so a rule like "uci get" never grants all of "uci". */
    for (size_t i = 0; i < count; i++) {
        const char *pat = allow_patterns[i];
        size_t n = pat ? strlen(pat) : 0;
        if (n >= tlen && !strncmp(s, pat, n) && (!s[n] || isspace((unsigned char)s[n]))) {
            return 1;
        }
    }

    /* 2) If token contains '/', only allow standard system bin prefixes with a plain basename. */
    const char *has_slash = (const char *)memchr(s, '/', tlen);
    if (!has_slash) return 0;

    static const char *const SYS_PREFIXES[] = {
        "/bin/", "/sbin/", "/usr/bin/", "/usr/sbin/"
    };
    const char *base = NULL;
    size_t base_len = 0;
    for (size_t i = 0; i < sizeof(SYS_PREFIXES) / sizeof(SYS_PREFIXES[0]); i++) {
        size_t plen = strlen(SYS_PREFIXES[i]);
        if (tlen > plen && memcmp(s, SYS_PREFIXES[i], plen) == 0) {
            const char *rem = s + plen;
            size_t rlen = tlen - plen;
            if (!memchr(rem, '/', rlen) &&
                !(rlen == 1 && rem[0] == '.') &&
                !(rlen == 2 && rem[0] == '.' && rem[1] == '.')) {
                base = rem;
                base_len = rlen;
            }
            break;
        }
    }
    if (!base || base_len == 0) return 0;
    for (size_t i = 0; i < count; i++) {
        const char *pat = allow_patterns[i];
        if (pat && !strchr(pat, '/') && strlen(pat) == base_len &&
            memcmp(base, pat, base_len) == 0) {
            return 1;
        }
    }
    return 0;
}

int shell_exec(const char *command, const struct shell_options *opts, struct shell_result *res) {
    if (!res) return -1;
    memset(res, 0, sizeof(*res));
    if (!command || command[0] == '\0') {
        set_error(res, "empty command");
        return -1;
    }

    if (opts && opts->deny_patterns && opts->deny_pattern_count > 0) {
        for (size_t i = 0; i < opts->deny_pattern_count; i++) {
            const char *pat = opts->deny_patterns[i];
            if (pat && pat[0] && contains_substr_norm_ci(command, pat)) {
                res->exit_code = -1;
                set_error(res, "command blocked by safety policy");
                return -1;
            }
        }
    }

    if (opts && opts->allow_patterns && opts->allow_pattern_count > 0 &&
        !shell_cmd_allowed(command, opts->allow_patterns, opts->allow_pattern_count)) {
        res->exit_code = -1;
        set_error(res, "command not in allowlist");
        return -1;
    }

    if (opts && opts->cancel && atomic_load_explicit(opts->cancel, memory_order_relaxed)) {
        res->exit_code = -1;
        set_error(res, "command cancelled");
        return -1;
    }

    const char *cwd = (opts && opts->cwd && opts->cwd[0]) ? opts->cwd : ".";
    int timeout_sec = (opts && opts->timeout_sec > 0) ? opts->timeout_sec : 600;
    size_t max_output = (opts && opts->max_output_bytes > 0) ? opts->max_output_bytes : 65536;

    struct stat st;
    if (stat(cwd, &st) != 0 || !S_ISDIR(st.st_mode)) {
        set_error(res, "invalid working directory");
        return -1;
    }

    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (pipe(out_pipe) != 0) {
        set_error(res, "pipe failed");
        return -1;
    }
    if (pipe(err_pipe) != 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        set_error(res, "pipe failed");
        return -1;
    }

    char **envp = build_env();
    if (!envp) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        set_error(res, "out of memory");
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        free_env(envp);
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        set_error(res, "fork failed");
        return -1;
    }
    if (pid == 0) {
        (void)setsid();
        if (chdir(cwd) != 0) _exit(127);
        int out_w = out_pipe[1];
        int err_w = err_pipe[1];
        if (out_w <= STDERR_FILENO) {
            out_w = fcntl(out_w, F_DUPFD, STDERR_FILENO + 1);
            if (out_w < 0) _exit(127);
        }
        if (err_w <= STDERR_FILENO) {
            err_w = fcntl(err_w, F_DUPFD, STDERR_FILENO + 1);
            if (err_w < 0) _exit(127);
        }
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull < 0) _exit(127);
        if (devnull <= STDERR_FILENO) {
            int moved = fcntl(devnull, F_DUPFD, STDERR_FILENO + 1);
            if (moved < 0) _exit(127);
            devnull = moved;
        }
        if (dup2(devnull, STDIN_FILENO) < 0 ||
            dup2(out_w, STDOUT_FILENO) < 0 ||
            dup2(err_w, STDERR_FILENO) < 0) {
            _exit(127);
        }
        long maxfd = sysconf(_SC_OPEN_MAX);
        if (maxfd < 0 || maxfd > 4096) maxfd = 4096;
        for (int fd = 3; fd < maxfd; fd++) close(fd);
        char *argv[] = {"/bin/sh", "-c", (char *)command, NULL};
        execve("/bin/sh", argv, envp);
        _exit(127);
    }

    free_env(envp);
    close(out_pipe[1]);
    close(err_pipe[1]);

    fcntl(out_pipe[0], F_SETFL, fcntl(out_pipe[0], F_GETFL, 0) | O_NONBLOCK);
    fcntl(err_pipe[0], F_SETFL, fcntl(err_pipe[0], F_GETFL, 0) | O_NONBLOCK);

    double deadline = now_sec() + (double)timeout_sec;
    int status = 0;
    int child_done = 0;
    int out_open = 1;
    int err_open = 1;
    int poll_failed = 0;
    int canceled = 0;
    size_t total = 0;
    char chunk[4096];
    const _Atomic int *cancel = opts ? opts->cancel : NULL;

    while (!child_done || out_open || err_open) {
        if (!child_done) {
            pid_t wr = waitpid(pid, &status, WNOHANG);
            if (wr == pid) {
                child_done = 1;
            } else if (wr < 0 && errno == ECHILD) {
                child_done = 1;
            }
        }
        if (child_done && !out_open && !err_open) break;

        double now = now_sec();
        if (cancel && atomic_load_explicit(cancel, memory_order_relaxed)) {
            canceled = 1;
            break;
        }
        if (now >= deadline) {
            res->timed_out = 1;
            break;
        }

        struct pollfd pfds[2];
        int nfds = 0;
        if (out_open) {
            pfds[nfds].fd = out_pipe[0];
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        if (err_open) {
            pfds[nfds].fd = err_pipe[0];
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int wait_ms = (int)((deadline - now) * 1000.0);
        if (wait_ms > 200) wait_ms = 200;
        if (wait_ms < 0) wait_ms = 0;
        if (nfds == 0) {
            struct timespec ts = {0, 10 * 1000 * 1000};
            nanosleep(&ts, NULL);
            continue;
        }
        int pr = poll(pfds, (nfds_t)nfds, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            poll_failed = 1;
            break;
        }
        if (pr == 0) continue;

        for (int i = 0; i < nfds && !res->timed_out && !canceled && !poll_failed; i++) {
            if (pfds[i].revents == 0) continue;
            int is_out = (out_open && pfds[i].fd == out_pipe[0]);
            int *is_open = is_out ? &out_open : &err_open;
            char **buf = is_out ? &res->stdout_buf : &res->stderr_buf;
            size_t *blen = is_out ? &res->stdout_len : &res->stderr_len;
            for (;;) {
                if (now_sec() >= deadline) {
                    res->timed_out = 1;
                    break;
                }
                if (cancel && atomic_load_explicit(cancel, memory_order_relaxed)) {
                    canceled = 1;
                    break;
                }
                ssize_t n = read(pfds[i].fd, chunk, sizeof(chunk));
                if (n > 0) {
                    size_t remaining = max_output > total ? max_output - total : 0;
                    size_t take = (size_t)n;
                    if (take > remaining) {
                        take = remaining;
                        res->truncated = 1;
                    }
                    if (take > 0) {
                        if (append_output(buf, blen, chunk, take) != 0) {
                            res->truncated = 1;
                        } else {
                            total += take;
                        }
                    }
                    continue;
                }
                if (n == 0) {
                    close(pfds[i].fd);
                    *is_open = 0;
                    break;
                }
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                close(pfds[i].fd);
                *is_open = 0;
                break;
            }
        }
    }

    if (res->timed_out || canceled || poll_failed) {
        int st = 0;
        if (!child_done) {
            kill_process_group(pid);
            while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
            }
        } else {
            /* Child already reaped; only kill remaining members of its process group, never pid directly. */
            (void)kill(-pid, SIGKILL);
        }
        if (out_open) close(out_pipe[0]);
        if (err_open) close(err_pipe[0]);
        res->exit_code = -1;
        if (canceled) {
            set_error(res, "command cancelled");
            return -1;
        }
        if (poll_failed) {
            set_error(res, "poll failed");
            return -1;
        }
    } else {
        if (!child_done) {
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
        }
        if (out_open) close(out_pipe[0]);
        if (err_open) close(err_pipe[0]);
        if (WIFEXITED(status)) {
            res->exit_code = WEXITSTATUS(status);
        } else {
            res->exit_code = -1;
        }
    }

    if (!res->stdout_buf) res->stdout_buf = strdup("");
    if (!res->stderr_buf) res->stderr_buf = strdup("");
    if (!res->stdout_buf || !res->stderr_buf) {
        if (!res->error) set_error(res, "out of memory");
        return -1;
    }
    return 0;
}
