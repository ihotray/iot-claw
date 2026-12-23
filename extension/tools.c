#include "extension/tools.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef CLAW_ENABLE_LUA
#define CLAW_ENABLE_LUA 1
#endif

#if CLAW_ENABLE_LUA
#include "extension/lua_tool.h"
#endif
#include "extension/shell.h"
#include "utils/fs_util.h"

#define FS_TOOL_MAX_READ_BYTES 16384
#define FS_TOOL_MAX_WRITE_BYTES 65536

struct tool_entry {
    char *name;
    char *description;
    cJSON *parameters;
    tool_execute_fn execute;
    void *ctx;
    tool_ctx_destroy_fn destroy_ctx;
};

struct tool_registry {
    struct tool_entry *entries;
    size_t count;
};

struct shell_tool_ctx {
    pthread_mutex_t mu;
    struct shell_config cfg;
    struct security_config sec;
};

struct fs_tool_ctx;
static int fs_tool_ctx_add_canonical(struct fs_tool_ctx *fctx, const char *canon);
static int fs_tool_ctx_add_protected(struct fs_tool_ctx *fctx, const char *path);

static void shell_tool_ctx_destroy(void *ctx) {
    struct shell_tool_ctx *sctx = (struct shell_tool_ctx *)ctx;
    if (!sctx) return;
    pthread_mutex_destroy(&sctx->mu);
    free(sctx);
}

static int entry_enabled(const struct tool_entry *e) {
    if (!e) return 0;
    if (strcmp(e->name, "shell") == 0 && e->destroy_ctx == shell_tool_ctx_destroy && e->ctx) {
        struct shell_tool_ctx *sctx = (struct shell_tool_ctx *)e->ctx;
        pthread_mutex_lock(&sctx->mu);
        int enabled = sctx->cfg.enabled;
        pthread_mutex_unlock(&sctx->mu);
        return enabled;
    }
    return 1;
}

static void set_error_flag(int *is_error, int value) {
    if (is_error) *is_error = value;
}

char *tools_make_error_json(const char *fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    cJSON *obj = cJSON_CreateObject();
    if (!obj) return strdup("{\"error\":\"out of memory\"}");
    cJSON_AddStringToObject(obj, "error", msg);
    char *out = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    return out ? out : strdup("{\"error\":\"out of memory\"}");
}

int tools_valid_name(const char *name) {
    if (!name) return 0;
    size_t len = strlen(name);
    if (len < 1 || len > 64) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!(isalnum(c) || c == '_' || c == '-')) return 0;
    }
    return 1;
}

static const struct tool_entry *find_entry(const struct tool_registry *reg, const char *name) {
    if (!reg || !name) return NULL;
    for (size_t i = 0; i < reg->count; i++) {
        if (strcmp(reg->entries[i].name, name) == 0) return &reg->entries[i];
    }
    return NULL;
}

struct tool_registry *tools_registry_create(void) {
    return (struct tool_registry *)calloc(1, sizeof(struct tool_registry));
}

int tools_register(struct tool_registry *reg, struct tool_def *def) {
    if (!reg || !def || !tools_valid_name(def->name) || !def->description || !def->description[0] ||
        !def->execute || !def->parameters || !cJSON_IsObject(def->parameters)) {
        return -1;
    }
    if (find_entry(reg, def->name) != NULL) return -1;

    char *name_copy = strdup(def->name);
    char *desc_copy = strdup(def->description);
    if (!name_copy || !desc_copy) {
        free(name_copy);
        free(desc_copy);
        return -1;
    }
    struct tool_entry *grown = (struct tool_entry *)realloc(
        reg->entries, (reg->count + 1) * sizeof(*reg->entries));
    if (!grown) {
        free(name_copy);
        free(desc_copy);
        return -1;
    }
    reg->entries = grown;
    struct tool_entry *e = &reg->entries[reg->count++];
    e->name = name_copy;
    e->description = desc_copy;
    e->parameters = def->parameters;
    e->execute = def->execute;
    e->ctx = def->ctx;
    e->destroy_ctx = def->destroy_ctx;
    return 0;
}

static cJSON *build_shell_parameters(void) {
    cJSON *params = cJSON_CreateObject();
    if (!params) return NULL;
    cJSON_AddStringToObject(params, "type", "object");
    cJSON *props = cJSON_AddObjectToObject(params, "properties");
    cJSON *cmd = cJSON_AddObjectToObject(props, "command");
    cJSON_AddStringToObject(cmd, "type", "string");
    cJSON_AddStringToObject(cmd, "description", "Shell command to execute");
    cJSON *req = cJSON_AddArrayToObject(params, "required");
    if (req) cJSON_AddItemToArray(req, cJSON_CreateString("command"));
    cJSON_AddFalseToObject(params, "additionalProperties");
    return params;
}

static char *execute_shell_for_channel(void *ctx, const char *channel, const char *args_json, int *is_error,
                                const _Atomic int *cancel) {
    struct shell_tool_ctx *sctx = (struct shell_tool_ctx *)ctx;
    cJSON *args = NULL;
    if (!args_json || args_json[0] == '\0') {
        args = cJSON_CreateObject();
    } else {
        args = cJSON_Parse(args_json);
    }
    if (!args) {
        set_error_flag(is_error, 1);
        return tools_make_error_json("invalid tool arguments JSON");
    }
    cJSON *cmd = cJSON_GetObjectItemCaseSensitive(args, "command");
    if (!cJSON_IsString(cmd) || !cmd->valuestring || cmd->valuestring[0] == '\0') {
        cJSON_Delete(args);
        set_error_flag(is_error, 1);
        return tools_make_error_json("shell tool requires a non-empty string 'command'");
    }
    struct shell_exec_snapshot {
        struct shell_config cfg;
        char commands_allow[SECURITY_MAX_RULES][SHELL_DENY_PATTERN_MAX];
        size_t commands_allow_count;
        char commands_deny[SECURITY_MAX_RULES][SHELL_DENY_PATTERN_MAX];
        size_t commands_deny_count;
    };
    struct shell_exec_snapshot *snap = (struct shell_exec_snapshot *)malloc(sizeof(*snap));
    if (!snap) {
        cJSON_Delete(args);
        set_error_flag(is_error, 1);
        return tools_make_error_json("out of memory");
    }
    pthread_mutex_lock(&sctx->mu);
    snap->cfg = sctx->cfg;
    /* Resolve the trusted transport and copy its current policy under the same lock. */
    const struct security_config *sec = &sctx->sec;
    int admin = config_shell_is_admin(sec, channel);
    snap->commands_allow_count = admin ? sec->commands_allow_count : sec->commands_user_allow_count;
    int allowed = config_tool_allowed(sec, channel, "shell");
    if (snap->commands_allow_count > SECURITY_MAX_RULES) snap->commands_allow_count = SECURITY_MAX_RULES;
    memcpy(snap->commands_allow, admin ? sec->commands_allow : sec->commands_user_allow,
           snap->commands_allow_count * sizeof(snap->commands_allow[0]));
    snap->commands_deny_count = sctx->sec.commands_deny_count;
    if (snap->commands_deny_count > SECURITY_MAX_RULES) snap->commands_deny_count = SECURITY_MAX_RULES;
    memcpy(snap->commands_deny, sctx->sec.commands_deny,
           snap->commands_deny_count * sizeof(snap->commands_deny[0]));
    pthread_mutex_unlock(&sctx->mu);
    if (!allowed) {
        free(snap);
        cJSON_Delete(args);
        set_error_flag(is_error, 1);
        return tools_make_error_json("shell denied for channel role");
    }
    if (!snap->cfg.enabled) {
        free(snap);
        cJSON_Delete(args);
        set_error_flag(is_error, 1);
        return tools_make_error_json("shell tool is disabled");
    }

    const char *deny_ptrs[SHELL_MAX_DENY_PATTERNS + SECURITY_MAX_RULES];
    size_t deny_count = 0;
    size_t base_deny = snap->cfg.deny_pattern_count;
    if (base_deny > SHELL_MAX_DENY_PATTERNS) base_deny = SHELL_MAX_DENY_PATTERNS;
    for (size_t i = 0; i < base_deny; i++) {
        deny_ptrs[deny_count++] = snap->cfg.deny_patterns[i];
    }
    for (size_t i = 0; i < snap->commands_deny_count; i++) {
        deny_ptrs[deny_count++] = snap->commands_deny[i];
    }

    const char *allow_ptrs[SECURITY_MAX_RULES];
    size_t allow_count = snap->commands_allow_count;
    for (size_t i = 0; i < allow_count; i++) {
        allow_ptrs[i] = snap->commands_allow[i];
    }

    struct shell_options opts;
    opts.cwd = snap->cfg.cwd;
    opts.timeout_sec = snap->cfg.timeout_sec;
    opts.max_output_bytes = snap->cfg.max_output_bytes;
    opts.cancel = cancel;
    opts.deny_patterns = deny_count > 0 ? deny_ptrs : NULL;
    opts.deny_pattern_count = deny_count;
    opts.allow_patterns = allow_count > 0 ? allow_ptrs : NULL;
    opts.allow_pattern_count = allow_count;
    struct shell_result sr;
    memset(&sr, 0, sizeof(sr));
    int rc = shell_exec(cmd->valuestring, &opts, &sr);
    free(snap);
    cJSON_Delete(args);
    if (rc != 0) {
        char *out = tools_make_error_json("%s", sr.error ? sr.error : "shell execution failed");
        shell_result_free(&sr);
        set_error_flag(is_error, 1);
        return out;
    }
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddNumberToObject(obj, "exit_code", sr.exit_code);
    cJSON_AddStringToObject(obj, "stdout", sr.stdout_buf ? sr.stdout_buf : "");
    cJSON_AddStringToObject(obj, "stderr", sr.stderr_buf ? sr.stderr_buf : "");
    cJSON_AddBoolToObject(obj, "timed_out", sr.timed_out != 0);
    cJSON_AddBoolToObject(obj, "truncated", sr.truncated != 0);
    char *out = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    shell_result_free(&sr);
    set_error_flag(is_error, 0);
    return out ? out : tools_make_error_json("out of memory");
}

static char *execute_shell_tool(void *ctx, const char *args_json, int *is_error,
                                const _Atomic int *cancel) {
    return execute_shell_for_channel(ctx, NULL, args_json, is_error, cancel);
}

static int register_builtin_shell(struct tool_registry *reg, const struct claw_config *cfg) {
    struct shell_tool_ctx *sctx = (struct shell_tool_ctx *)calloc(1, sizeof(*sctx));
    if (!sctx) return -1;
    if (pthread_mutex_init(&sctx->mu, NULL) != 0) {
        free(sctx);
        return -1;
    }
    sctx->cfg = cfg->shell;
    sctx->sec = cfg->security;
    if (sctx->cfg.cwd[0] == '\0') {
        snprintf(sctx->cfg.cwd, sizeof(sctx->cfg.cwd), "%s", cfg->workspace);
    }
    cJSON *params = build_shell_parameters();
    if (!params) {
        shell_tool_ctx_destroy(sctx);
        return -1;
    }
    struct tool_def def;
    def.name = "shell";
    def.description =
        "Run a shell command via /bin/sh -c in the workspace. Returns JSON with exit_code, stdout, stderr, timed_out, truncated.";
    def.parameters = params;
    def.execute = execute_shell_tool;
    def.ctx = sctx;
    def.destroy_ctx = shell_tool_ctx_destroy;
    if (tools_register(reg, &def) != 0) {
        cJSON_Delete(params);
        shell_tool_ctx_destroy(sctx);
        return -1;
    }
    return 0;
}

void tools_update_security(struct tool_registry *reg, const struct shell_config *shell,
                           const struct security_config *sec) {
    if (!reg || (!sec && !shell)) return;
    for (size_t i = 0; i < reg->count; i++) {
        if (strcmp(reg->entries[i].name, "shell") == 0 && reg->entries[i].ctx) {
            struct shell_tool_ctx *sctx = (struct shell_tool_ctx *)reg->entries[i].ctx;
            pthread_mutex_lock(&sctx->mu);
            if (shell) sctx->cfg = *shell;
            if (sec) sctx->sec = *sec;
            pthread_mutex_unlock(&sctx->mu);
            return;
        }
    }
}

static int path_has_dotdot(const char *rel) {
    const char *p = rel;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        if (len == 2 && start[0] == '.' && start[1] == '.') return 1;
    }
    return 0;
}

static int path_within_root(const char *root, const char *cand) {
    size_t rlen = strlen(root);
    if (strncmp(cand, root, rlen) != 0) return 0;
    return cand[rlen] == '\0' || cand[rlen] == '/';
}

struct fs_tool_ctx {
    pthread_mutex_t mu;
    char *workspace;
    char **protected_paths;
    size_t protected_count;
};

static int canonicalize_maybe_missing(const char *path, char *out, size_t out_cap) {
    if (!path || !path[0] || out_cap == 0) return -1;
    char real[PATH_MAX];
    if (realpath(path, real)) {
        if (strlen(real) >= out_cap) return -1;
        snprintf(out, out_cap, "%s", real);
        return 0;
    }
    char abs[PATH_MAX];
    if (path[0] == '/') {
        int n = snprintf(abs, sizeof(abs), "%s", path);
        if (n < 0 || (size_t)n >= sizeof(abs)) return -1;
    } else {
        char cwd[PATH_MAX];
        if (!getcwd(cwd, sizeof(cwd))) return -1;
        int n = snprintf(abs, sizeof(abs), "%s/%s", cwd, path);
        if (n < 0 || (size_t)n >= sizeof(abs)) return -1;
    }
    char copy[PATH_MAX];
    snprintf(copy, sizeof(copy), "%s", abs);
    char *parts[512];
    size_t part_count = 0;
    char *save = NULL;
    for (char *tok = strtok_r(copy, "/", &save); tok; tok = strtok_r(NULL, "/", &save)) {
        if (strcmp(tok, ".") == 0) continue;
        if (strcmp(tok, "..") == 0) {
            if (part_count > 0) part_count--;
            continue;
        }
        if (part_count >= sizeof(parts) / sizeof(parts[0])) return -1;
        parts[part_count++] = tok;
    }
    char norm[PATH_MAX];
    size_t pos = 0;
    norm[pos++] = '/';
    for (size_t i = 0; i < part_count; i++) {
        size_t len = strlen(parts[i]);
        if (pos + len + (pos > 1 ? 1 : 0) + 1 >= sizeof(norm)) return -1;
        if (pos > 1) norm[pos++] = '/';
        memcpy(norm + pos, parts[i], len);
        pos += len;
    }
    norm[pos] = '\0';
    char cur[PATH_MAX];
    snprintf(cur, sizeof(cur), "%s", norm);
    char suffix[PATH_MAX];
    suffix[0] = '\0';
    while (!realpath(cur, real)) {
        char *slash = strrchr(cur, '/');
        if (!slash) return -1;
        const char *part = slash + 1;
        if (part[0]) {
            char next_suffix[PATH_MAX];
            int n = snprintf(next_suffix, sizeof(next_suffix), "/%s%s", part, suffix);
            if (n < 0 || (size_t)n >= sizeof(next_suffix)) return -1;
            memcpy(suffix, next_suffix, (size_t)n + 1);
        }
        if (slash == cur) {
            if (strcmp(cur, "/") == 0) return -1;
            cur[1] = '\0';
        } else {
            *slash = '\0';
        }
    }
    int n;
    if (suffix[0] == '\0') {
        n = snprintf(out, out_cap, "%s", real);
    } else if (strcmp(real, "/") == 0) {
        n = snprintf(out, out_cap, "%s", suffix);
    } else {
        n = snprintf(out, out_cap, "%s%s", real, suffix);
    }
    return (n < 0 || (size_t)n >= out_cap) ? -1 : 0;
}

static int fs_tool_ctx_add_protected(struct fs_tool_ctx *fctx, const char *path) {
    if (!fctx || !path || !path[0]) return 0;
    char canon[PATH_MAX];
    if (canonicalize_maybe_missing(path, canon, sizeof(canon)) != 0) return -1;
    return fs_tool_ctx_add_canonical(fctx, canon);
}

static int fs_tool_ctx_add_canonical(struct fs_tool_ctx *fctx, const char *canon) {
    int rc = 0;
    pthread_mutex_lock(&fctx->mu);
    for (size_t i = 0; i < fctx->protected_count; i++) {
        if (strcmp(fctx->protected_paths[i], canon) == 0) goto out;
    }
    char **grown = (char **)realloc(fctx->protected_paths,
                                    (fctx->protected_count + 1) * sizeof(char *));
    if (!grown) {
        rc = -1;
        goto out;
    }
    fctx->protected_paths = grown;
    char *copy = strdup(canon);
    if (!copy) {
        rc = -1;
        goto out;
    }
    fctx->protected_paths[fctx->protected_count++] = copy;
out:
    pthread_mutex_unlock(&fctx->mu);
    return rc;
}

static int fs_tool_ctx_add_relative(struct fs_tool_ctx *fctx, const char *rel) {
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/%s", fctx->workspace, rel);
    if (n < 0 || (size_t)n >= sizeof(path)) return -1;
    return fs_tool_ctx_add_protected(fctx, path);
}

static void fs_tool_ctx_destroy(void *ctx) {
    struct fs_tool_ctx *fctx = (struct fs_tool_ctx *)ctx;
    if (!fctx) return;
    free(fctx->workspace);
    for (size_t i = 0; i < fctx->protected_count; i++) free(fctx->protected_paths[i]);
    free(fctx->protected_paths);
    pthread_mutex_destroy(&fctx->mu);
    free(fctx);
}

static struct fs_tool_ctx *fs_tool_ctx_create(const struct claw_config *cfg, const char *config_path) {
    if (!cfg || !cfg->workspace[0]) return NULL;
    struct fs_tool_ctx *fctx = (struct fs_tool_ctx *)calloc(1, sizeof(*fctx));
    if (!fctx) return NULL;
    if (pthread_mutex_init(&fctx->mu, NULL) != 0) {
        free(fctx);
        return NULL;
    }
    fctx->workspace = strdup(cfg->workspace);
    if (!fctx->workspace) {
        fs_tool_ctx_destroy(fctx);
        return NULL;
    }
    static const char *const rels[] = {
        "sessions", "cron", "tools", "skills", "system_prompt.txt",
        "AGENT.md", "SOUL.md", ".gateway_versions.json", NULL
    };
    for (size_t i = 0; rels[i]; i++) {
        if (fs_tool_ctx_add_relative(fctx, rels[i]) != 0) {
            fs_tool_ctx_destroy(fctx);
            return NULL;
        }
    }
    if (cfg->sessions_dir[0] && fs_tool_ctx_add_protected(fctx, cfg->sessions_dir) != 0) {
        fs_tool_ctx_destroy(fctx);
        return NULL;
    }
    if (cfg->system_prompt_path[0] &&
        fs_tool_ctx_add_protected(fctx, cfg->system_prompt_path) != 0) {
        fs_tool_ctx_destroy(fctx);
        return NULL;
    }
    if (config_path && config_path[0] && fs_tool_ctx_add_protected(fctx, config_path) != 0) {
        fs_tool_ctx_destroy(fctx);
        return NULL;
    }
    return fctx;
}

/* Only the event loop changes path lists. Workers read them under ctx->mu.
 * Keep the live contexts stable and prepare both replacement lists privately. */
struct tool_paths {
    struct fs_tool_ctx *live[2];
    struct fs_tool_ctx *next[2];
    size_t count;
};

void tools_finish_paths(struct tool_paths *paths, int commit) {
    if (!paths) return;
    for (size_t i = 0; i < paths->count; i++) {
        struct fs_tool_ctx *live = paths->live[i], *next = paths->next[i];
        if (commit) {
            pthread_mutex_lock(&live->mu);
            char **old = live->protected_paths;
            size_t count = live->protected_count;
            live->protected_paths = next->protected_paths;
            live->protected_count = next->protected_count;
            next->protected_paths = old;
            next->protected_count = count;
            pthread_mutex_unlock(&live->mu);
        }
        fs_tool_ctx_destroy(next);
    }
    free(paths);
}

struct tool_paths *tools_prepare_paths(struct tool_registry *reg, const struct claw_config *cfg,
                                       const char *config_path) {
    if (!reg || !cfg) return NULL;
    struct tool_paths *paths = calloc(1, sizeof(*paths));
    if (!paths) return NULL;
    for (size_t i = 0; i < reg->count; i++) {
        const char *name = reg->entries[i].name;
        if (strcmp(name, "read_file") != 0 && strcmp(name, "write_file") != 0) continue;
        struct fs_tool_ctx *live = reg->entries[i].ctx;
        if (!live || paths->count >= 2) goto fail;
        struct fs_tool_ctx *next = fs_tool_ctx_create(cfg, config_path);
        if (!next) goto fail;
        paths->live[paths->count] = live;
        paths->next[paths->count++] = next;
        for (size_t j = 0; j < live->protected_count; j++) {
            if (fs_tool_ctx_add_canonical(next, live->protected_paths[j]) != 0) goto fail;
        }
    }
    return paths;
fail:
    tools_finish_paths(paths, 0);
    return NULL;
}

int tools_update_paths(struct tool_registry *reg, const struct claw_config *cfg,
                       const char *config_path) {
    struct tool_paths *paths = tools_prepare_paths(reg, cfg, config_path);
    if (!paths) return -1;
    tools_finish_paths(paths, 1);
    return 0;
}

static int path_is_internal_protected(const struct fs_tool_ctx *fctx, const char *ws_real,
                                      const char *cand) {
    if (!fctx || !path_within_root(ws_real, cand)) return 1;
    if (strcmp(cand, ws_real) == 0) return 1;
    struct fs_tool_ctx *mutable_fctx = (struct fs_tool_ctx *)fctx;
    int protected = 0;
    pthread_mutex_lock(&mutable_fctx->mu);
    for (size_t i = 0; i < mutable_fctx->protected_count; i++) {
        if (path_within_root(mutable_fctx->protected_paths[i], cand)) {
            protected = 1;
            break;
        }
    }
    pthread_mutex_unlock(&mutable_fctx->mu);
    return protected;
}

static _Atomic unsigned long s_write_tmp_seq = 0;

static int resolve_workspace_path(const struct fs_tool_ctx *fctx, const char *rel, int for_write,
                                  char *out, size_t out_cap) {
    const char *workspace = fctx ? fctx->workspace : NULL;
    if (!workspace || !workspace[0] || !rel || !rel[0]) return -1;
    if (rel[0] == '/' || strchr(rel, '\\') != NULL || path_has_dotdot(rel)) return -1;
    for (const char *p = rel; *p; p++) {
        if ((unsigned char)*p < 0x20 || (unsigned char)*p == 0x7F) return -1;
    }

    char ws_real[PATH_MAX];
    if (!realpath(workspace, ws_real)) return -1;

    char joined[PATH_MAX];
    int n = snprintf(joined, sizeof(joined), "%s", ws_real);
    if (n <= 0 || (size_t)n >= sizeof(joined)) return -1;
    size_t jpos = (size_t)n;
    const char *rp = rel;
    while (*rp) {
        while (*rp == '/') rp++;
        if (!*rp) break;
        const char *cs = rp;
        while (*rp && *rp != '/') rp++;
        size_t clen = (size_t)(rp - cs);
        if (clen == 1 && cs[0] == '.') continue;
        if (jpos + 1 + clen >= sizeof(joined)) return -1;
        joined[jpos++] = '/';
        memcpy(joined + jpos, cs, clen);
        jpos += clen;
        joined[jpos] = '\0';
    }
    if (jpos <= (size_t)n) return -1;

    if (!for_write) {
        char target_real[PATH_MAX];
        if (!realpath(joined, target_real)) return -1;
        if (!path_within_root(ws_real, target_real)) return -1;
        if (path_is_internal_protected(fctx, ws_real, target_real)) return -1;
        if (strlen(target_real) >= out_cap) return -1;
        snprintf(out, out_cap, "%s", target_real);
        return 0;
    }

    char *slash = strrchr(joined, '/');
    if (!slash || slash == joined) return -1;
    const char *base = slash + 1;
    if (!base[0] || strcmp(base, ".") == 0 || strcmp(base, "..") == 0) return -1;

    char parent[PATH_MAX];
    size_t plen = (size_t)(slash - joined);
    if (plen >= sizeof(parent)) return -1;
    memcpy(parent, joined, plen);
    parent[plen] = '\0';

    /* Verify the deepest existing ancestor of parent stays inside ws_real BEFORE mkdir. */
    char probe[PATH_MAX];
    snprintf(probe, sizeof(probe), "%s", parent);
    for (;;) {
        struct stat pst;
        if (lstat(probe, &pst) == 0) {
            char anc_real[PATH_MAX];
            if (!realpath(probe, anc_real) || !path_within_root(ws_real, anc_real) ||
                (strcmp(anc_real, ws_real) != 0 &&
                 path_is_internal_protected(fctx, ws_real, anc_real))) {
                return -1;
            }
            break;
        }
        char *pslash = strrchr(probe, '/');
        if (!pslash || pslash == probe) return -1;
        *pslash = '\0';
    }

    if (path_is_internal_protected(fctx, ws_real, joined)) return -1;

    if (fs_mkdir_p(parent) != 0) return -1;
    char parent_real[PATH_MAX];
    if (!realpath(parent, parent_real)) return -1;
    if (!path_within_root(ws_real, parent_real)) return -1;

    n = snprintf(out, out_cap, "%s/%s", parent_real, base);
    if (n <= 0 || (size_t)n >= out_cap) return -1;
    if (path_is_internal_protected(fctx, ws_real, out)) return -1;

    struct stat lst;
    if (lstat(out, &lst) == 0 && !S_ISREG(lst.st_mode)) {
        return -1;
    }
    return 0;
}

static cJSON *build_read_file_parameters(void) {
    cJSON *params = cJSON_CreateObject();
    if (!params) return NULL;
    cJSON_AddStringToObject(params, "type", "object");
    cJSON *props = cJSON_AddObjectToObject(params, "properties");
    cJSON *path = cJSON_AddObjectToObject(props, "path");
    cJSON_AddStringToObject(path, "type", "string");
    cJSON_AddStringToObject(path, "description", "Relative path inside the workspace (e.g. USER.md, memory/MEMORY.md)");
    cJSON *req = cJSON_AddArrayToObject(params, "required");
    if (req) cJSON_AddItemToArray(req, cJSON_CreateString("path"));
    cJSON_AddFalseToObject(params, "additionalProperties");
    return params;
}

static char *execute_read_file_tool(void *ctx, const char *args_json, int *is_error,
                                    const _Atomic int *cancel) {
    (void)cancel;
    const struct fs_tool_ctx *fctx = (const struct fs_tool_ctx *)ctx;
    cJSON *args = (args_json && args_json[0]) ? cJSON_Parse(args_json) : cJSON_CreateObject();
    if (!args) {
        set_error_flag(is_error, 1);
        return tools_make_error_json("invalid tool arguments JSON");
    }
    cJSON *path_j = cJSON_GetObjectItemCaseSensitive(args, "path");
    if (!cJSON_IsString(path_j) || !path_j->valuestring || !path_j->valuestring[0]) {
        cJSON_Delete(args);
        set_error_flag(is_error, 1);
        return tools_make_error_json("read_file requires a non-empty string 'path'");
    }
    char resolved[PATH_MAX];
    if (resolve_workspace_path(fctx, path_j->valuestring, 0, resolved, sizeof(resolved)) != 0) {
        cJSON_Delete(args);
        set_error_flag(is_error, 1);
        return tools_make_error_json("path not found or outside workspace");
    }
    int fd = open(resolved, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        cJSON_Delete(args);
        set_error_flag(is_error, 1);
        return tools_make_error_json("cannot open file");
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        cJSON_Delete(args);
        set_error_flag(is_error, 1);
        return tools_make_error_json("path is not a regular file");
    }
    FILE *f = fdopen(fd, "rb");
    if (!f) {
        close(fd);
        cJSON_Delete(args);
        set_error_flag(is_error, 1);
        return tools_make_error_json("cannot open file");
    }
    char *buf = (char *)malloc(FS_TOOL_MAX_READ_BYTES + 2);
    if (!buf) {
        fclose(f);
        cJSON_Delete(args);
        set_error_flag(is_error, 1);
        return tools_make_error_json("out of memory");
    }
    size_t n = fread(buf, 1, FS_TOOL_MAX_READ_BYTES + 1, f);
    fclose(f);
    int truncated = 0;
    if (n > FS_TOOL_MAX_READ_BYTES) {
        n = FS_TOOL_MAX_READ_BYTES;
        truncated = 1;
        if (n > 0 && (((unsigned char)buf[n]) & 0xC0) == 0x80) {
            while (n > 0 && (((unsigned char)buf[n - 1]) & 0xC0) == 0x80) n--;
            if (n > 0) n--;
        }
    }
    buf[n] = '\0';

    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "path", path_j->valuestring);
    cJSON_AddStringToObject(obj, "content", buf);
    cJSON_AddBoolToObject(obj, "truncated", truncated);
    char *out = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    free(buf);
    cJSON_Delete(args);
    set_error_flag(is_error, 0);
    return out ? out : tools_make_error_json("out of memory");
}

static cJSON *build_write_file_parameters(void) {
    cJSON *params = cJSON_CreateObject();
    if (!params) return NULL;
    cJSON_AddStringToObject(params, "type", "object");
    cJSON *props = cJSON_AddObjectToObject(params, "properties");
    cJSON *path = cJSON_AddObjectToObject(props, "path");
    cJSON_AddStringToObject(path, "type", "string");
    cJSON_AddStringToObject(path, "description", "Relative path inside the workspace (e.g. USER.md, memory/MEMORY.md)");
    cJSON *content = cJSON_AddObjectToObject(props, "content");
    cJSON_AddStringToObject(content, "type", "string");
    cJSON_AddStringToObject(content, "description", "UTF-8 text content to write");
    cJSON *append = cJSON_AddObjectToObject(props, "append");
    cJSON_AddStringToObject(append, "type", "boolean");
    cJSON_AddStringToObject(append, "description", "Append instead of overwriting (default false)");
    cJSON *req = cJSON_AddArrayToObject(params, "required");
    if (req) {
        cJSON_AddItemToArray(req, cJSON_CreateString("path"));
        cJSON_AddItemToArray(req, cJSON_CreateString("content"));
    }
    cJSON_AddFalseToObject(params, "additionalProperties");
    return params;
}

static char *execute_write_file_tool(void *ctx, const char *args_json, int *is_error,
                                     const _Atomic int *cancel) {
    (void)cancel;
    const struct fs_tool_ctx *fctx = (const struct fs_tool_ctx *)ctx;
    cJSON *args = (args_json && args_json[0]) ? cJSON_Parse(args_json) : cJSON_CreateObject();
    if (!args) {
        set_error_flag(is_error, 1);
        return tools_make_error_json("invalid tool arguments JSON");
    }
    cJSON *path_j = cJSON_GetObjectItemCaseSensitive(args, "path");
    cJSON *content_j = cJSON_GetObjectItemCaseSensitive(args, "content");
    cJSON *append_j = cJSON_GetObjectItemCaseSensitive(args, "append");
    if (!cJSON_IsString(path_j) || !path_j->valuestring || !path_j->valuestring[0] ||
        !cJSON_IsString(content_j) || !content_j->valuestring) {
        cJSON_Delete(args);
        set_error_flag(is_error, 1);
        return tools_make_error_json("write_file requires string 'path' and 'content'");
    }
    size_t clen = strlen(content_j->valuestring);
    if (clen > FS_TOOL_MAX_WRITE_BYTES) {
        cJSON_Delete(args);
        set_error_flag(is_error, 1);
        return tools_make_error_json("content exceeds max size (%d bytes)", FS_TOOL_MAX_WRITE_BYTES);
    }
    char resolved[PATH_MAX];
    if (resolve_workspace_path(fctx, path_j->valuestring, 1, resolved, sizeof(resolved)) != 0) {
        cJSON_Delete(args);
        set_error_flag(is_error, 1);
        return tools_make_error_json("invalid path or outside workspace");
    }
    int do_append = cJSON_IsBool(append_j) && cJSON_IsTrue(append_j);
    int wrc = 0;
    if (do_append) {
        int fd = open(resolved, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_NONBLOCK, 0644);
        struct stat st;
        if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            if (fd >= 0) close(fd);
            wrc = -1;
        } else {
            FILE *f = fdopen(fd, "ab");
            if (!f) {
                close(fd);
                wrc = -1;
            } else {
                if (clen > 0 && fwrite(content_j->valuestring, 1, clen, f) != clen) wrc = -1;
                if (fclose(f) != 0) wrc = -1;
            }
        }
    } else {
        char tmp[PATH_MAX + 48];
        unsigned long seq = atomic_fetch_add_explicit(&s_write_tmp_seq, 1, memory_order_relaxed) + 1;
        snprintf(tmp, sizeof(tmp), "%s.tmp.%ld.%lu", resolved, (long)getpid(), seq);
        int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
        FILE *f = (fd >= 0) ? fdopen(fd, "wb") : NULL;
        if (!f) {
            if (fd >= 0) close(fd);
            wrc = -1;
        } else {
            if (clen > 0 && fwrite(content_j->valuestring, 1, clen, f) != clen) wrc = -1;
            if (fclose(f) != 0) wrc = -1;
            if (wrc == 0 && rename(tmp, resolved) != 0) wrc = -1;
            if (wrc != 0) unlink(tmp);
        }
    }
    if (wrc != 0) {
        cJSON_Delete(args);
        set_error_flag(is_error, 1);
        return tools_make_error_json("failed to write file");
    }
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "path", path_j->valuestring);
    cJSON_AddNumberToObject(obj, "bytes", (double)clen);
    char *out = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    cJSON_Delete(args);
    set_error_flag(is_error, 0);
    return out ? out : tools_make_error_json("out of memory");
}

static int register_builtin_fs_tools(struct tool_registry *reg, const struct claw_config *cfg,
                                     const char *config_path) {
    struct fs_tool_ctx *read_ctx = fs_tool_ctx_create(cfg, config_path);
    struct fs_tool_ctx *write_ctx = fs_tool_ctx_create(cfg, config_path);
    cJSON *rp = build_read_file_parameters();
    cJSON *wp = build_write_file_parameters();
    if (!read_ctx || !write_ctx || !rp || !wp) {
        fs_tool_ctx_destroy(read_ctx);
        fs_tool_ctx_destroy(write_ctx);
        cJSON_Delete(rp);
        cJSON_Delete(wp);
        return -1;
    }
    struct tool_def rdef = {
        .name = "read_file",
        .description = "Read a UTF-8 text file inside the workspace (up to 16 KB).",
        .parameters = rp,
        .execute = execute_read_file_tool,
        .ctx = read_ctx,
        .destroy_ctx = fs_tool_ctx_destroy,
    };
    if (tools_register(reg, &rdef) != 0) {
        fs_tool_ctx_destroy(read_ctx);
        fs_tool_ctx_destroy(write_ctx);
        cJSON_Delete(rp);
        cJSON_Delete(wp);
        return -1;
    }
    struct tool_def wdef = {
        .name = "write_file",
        .description = "Write or append UTF-8 text to a file inside the workspace (e.g. USER.md, memory/MEMORY.md).",
        .parameters = wp,
        .execute = execute_write_file_tool,
        .ctx = write_ctx,
        .destroy_ctx = fs_tool_ctx_destroy,
    };
    if (tools_register(reg, &wdef) != 0) {
        fs_tool_ctx_destroy(write_ctx);
        cJSON_Delete(wp);
        return -1;
    }
    return 0;
}

struct tool_registry *tools_load_ex(const struct claw_config *cfg, const char *config_path) {
    if (!cfg) return NULL;
    struct tool_registry *reg = tools_registry_create();
    if (!reg) return NULL;
    /* Always register shell so /reload can toggle shell.enabled without moving entries. */
    if (register_builtin_shell(reg, cfg) != 0) {
        tools_destroy(reg);
        return NULL;
    }
    if (register_builtin_fs_tools(reg, cfg, config_path) != 0) {
        tools_destroy(reg);
        return NULL;
    }
#if CLAW_ENABLE_LUA
    char dirpath[1300];
    snprintf(dirpath, sizeof(dirpath), "%s/tools", cfg->workspace);
    (void)lua_tools_register_dir(reg, dirpath);
#endif
    return reg;
}

struct tool_registry *tools_load(const struct claw_config *cfg) {
    return tools_load_ex(cfg, NULL);
}

void tools_destroy(struct tool_registry *reg) {
    if (!reg) return;
    for (size_t i = 0; i < reg->count; i++) {
        free(reg->entries[i].name);
        free(reg->entries[i].description);
        cJSON_Delete(reg->entries[i].parameters);
        if (reg->entries[i].destroy_ctx) {
            reg->entries[i].destroy_ctx(reg->entries[i].ctx);
        }
    }
    free(reg->entries);
    free(reg);
}

cJSON *tools_openai_schema(const struct tool_registry *reg) {
    return tools_openai_schema_for_channel(reg, NULL, NULL);
}

cJSON *tools_openai_schema_for_channel(const struct tool_registry *reg,
                                  const struct security_config *sec, const char *channel) {
    if (!reg) return NULL;
    cJSON *arr = cJSON_CreateArray();
    if (!arr) return NULL;
    for (size_t i = 0; i < reg->count; i++) {
        if (!entry_enabled(&reg->entries[i]) ||
            (sec && !config_tool_allowed(sec, channel, reg->entries[i].name))) continue;
        cJSON *item = cJSON_CreateObject();
        if (!item) continue;
        cJSON_AddStringToObject(item, "type", "function");
        cJSON *fn = cJSON_AddObjectToObject(item, "function");
        if (!fn) {
            cJSON_Delete(item);
            continue;
        }
        cJSON_AddStringToObject(fn, "name", reg->entries[i].name);
        cJSON_AddStringToObject(fn, "description", reg->entries[i].description);
        cJSON *params = cJSON_Duplicate(reg->entries[i].parameters, 1);
        if (!params) params = cJSON_CreateObject();
        if (!params || !cJSON_AddItemToObject(fn, "parameters", params)) {
            cJSON_Delete(params);
            cJSON_Delete(item);
            continue;
        }
        cJSON_AddItemToArray(arr, item);
    }
    return arr;
}

size_t tools_count(const struct tool_registry *reg) {
    if (!reg) return 0;
    size_t count = 0;
    for (size_t i = 0; i < reg->count; i++) {
        if (entry_enabled(&reg->entries[i])) count++;
    }
    return count;
}

char *tools_format_list(const struct tool_registry *reg) {
    return tools_format_list_for_channel(reg, NULL, NULL);
}

char *tools_format_list_for_channel(const struct tool_registry *reg,
                                  const struct security_config *sec, const char *channel) {
    size_t count = 0;
    size_t cap = 64;
    if (reg) {
        for (size_t i = 0; i < reg->count; i++) {
            if (!entry_enabled(&reg->entries[i]) ||
                (sec && !config_tool_allowed(sec, channel, reg->entries[i].name))) continue;
            count++;
            cap += strlen(reg->entries[i].name) + strlen(reg->entries[i].description) + 8;
        }
    }
    char *out = (char *)malloc(cap);
    if (!out) return NULL;
    size_t len = (size_t)snprintf(out, cap, "Tools (%zu):", count);
    if (count == 0) {
        snprintf(out + len, cap - len, " none");
        return out;
    }
    for (size_t i = 0; i < reg->count; i++) {
        if (!entry_enabled(&reg->entries[i]) ||
            (sec && !config_tool_allowed(sec, channel, reg->entries[i].name))) continue;
        len += (size_t)snprintf(out + len, cap - len, "\n- %s: %s",
                                reg->entries[i].name, reg->entries[i].description);
    }
    return out;
}

int tools_has(const struct tool_registry *reg, const char *name) {
    const struct tool_entry *e = find_entry(reg, name);
    return e != NULL && entry_enabled(e);
}

/* Tools may emit arbitrary bytes, including a partial scalar at an output cap.
 * Replace only invalid bytes, preserving JSON syntax and the output byte budget. */
static void sanitize_tool_utf8(char *text) {
    unsigned char *p = (unsigned char *)text;
    while (p && *p) {
        unsigned char c = *p;
        if (c < 0x80) { p++; continue; }
        int width = c < 0xc2 || c > 0xf4 ? 0 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
        int valid = width != 0;
        for (int i = 1; valid && i < width; i++)
            valid = (p[i] & 0xc0) == 0x80;
        if (valid && ((c == 0xe0 && p[1] < 0xa0) || (c == 0xed && p[1] >= 0xa0) ||
                      (c == 0xf0 && p[1] < 0x90) || (c == 0xf4 && p[1] >= 0x90))) valid = 0;
        if (valid) p += width;
        else *p++ = '?';
    }
}

char *tools_execute_blocking_cancel(const struct tool_registry *reg, const char *name,
                                    const char *args_json, int *is_error,
                                    const _Atomic int *cancel) {
    return tools_execute_channel(reg, NULL, name, args_json, is_error, cancel);
}

char *tools_execute_channel(const struct tool_registry *reg, const char *channel, const char *name,
                            const char *args_json, int *is_error, const _Atomic int *cancel) {
    set_error_flag(is_error, 0);
    if (!reg || !name) {
        set_error_flag(is_error, 1);
        return tools_make_error_json("invalid tool call");
    }
    const struct tool_entry *e = find_entry(reg, name);
    if (!e || !e->execute) {
        set_error_flag(is_error, 1);
        return tools_make_error_json("unknown tool: %s", name);
    }
    if (!entry_enabled(e)) {
        set_error_flag(is_error, 1);
        return tools_make_error_json("tool disabled: %s", name);
    }
    /* Shell checks its role and command lists together under the policy lock. */
    if (e->execute != execute_shell_tool) {
        const struct tool_entry *shell = find_entry(reg, "shell");
        if (shell && shell->execute == execute_shell_tool) {
            struct shell_tool_ctx *ctx = shell->ctx;
            pthread_mutex_lock(&ctx->mu);
            int allowed = config_tool_allowed(&ctx->sec, channel, name);
            pthread_mutex_unlock(&ctx->mu);
            if (!allowed) {
                set_error_flag(is_error, 1);
                return tools_make_error_json("tool denied for channel role");
            }
        }
    }
    char *result = e->execute == execute_shell_tool
        ? execute_shell_for_channel(e->ctx, channel, args_json, is_error, cancel)
        : e->execute(e->ctx, args_json, is_error, cancel);
    sanitize_tool_utf8(result);
    return result;
}

char *tools_execute_blocking(const struct tool_registry *reg, const char *name,
                             const char *args_json, int *is_error) {
    return tools_execute_blocking_cancel(reg, name, args_json, is_error, NULL);
}
