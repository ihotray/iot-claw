#include "extension/tools.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "extension/lua_tool.h"
#include "extension/shell.h"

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
    struct shell_config cfg;
};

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
    cJSON_AddItemToArray(req, cJSON_CreateString("command"));
    cJSON_AddFalseToObject(params, "additionalProperties");
    return params;
}

static char *execute_shell_tool(void *ctx, const char *args_json, int *is_error,
                                const volatile int *cancel) {
    const struct shell_tool_ctx *sctx = (const struct shell_tool_ctx *)ctx;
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
    struct shell_options opts;
    opts.cwd = sctx->cfg.cwd;
    opts.timeout_sec = sctx->cfg.timeout_sec;
    opts.max_output_bytes = sctx->cfg.max_output_bytes;
    opts.cancel = cancel;
    struct shell_result sr;
    memset(&sr, 0, sizeof(sr));
    int rc = shell_exec(cmd->valuestring, &opts, &sr);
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

static int register_builtin_shell(struct tool_registry *reg, const struct claw_config *cfg) {
    struct shell_tool_ctx *sctx = (struct shell_tool_ctx *)calloc(1, sizeof(*sctx));
    if (!sctx) return -1;
    sctx->cfg = cfg->shell;
    if (sctx->cfg.cwd[0] == '\0') {
        snprintf(sctx->cfg.cwd, sizeof(sctx->cfg.cwd), "%s", cfg->workspace);
    }
    cJSON *params = build_shell_parameters();
    if (!params) {
        free(sctx);
        return -1;
    }
    struct tool_def def;
    def.name = "shell";
    def.description =
        "Run a shell command via /bin/sh -c in the workspace. Returns JSON with exit_code, stdout, stderr, timed_out, truncated.";
    def.parameters = params;
    def.execute = execute_shell_tool;
    def.ctx = sctx;
    def.destroy_ctx = free;
    if (tools_register(reg, &def) != 0) {
        cJSON_Delete(params);
        free(sctx);
        return -1;
    }
    return 0;
}

struct tool_registry *tools_load(const struct claw_config *cfg) {
    if (!cfg) return NULL;
    struct tool_registry *reg = tools_registry_create();
    if (!reg) return NULL;
    if (cfg->shell.enabled) {
        if (register_builtin_shell(reg, cfg) != 0) {
            tools_destroy(reg);
            return NULL;
        }
    }
    char dirpath[1300];
    snprintf(dirpath, sizeof(dirpath), "%s/tools", cfg->workspace);
    (void)lua_tools_register_dir(reg, dirpath);
    return reg;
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
    if (!reg) return NULL;
    cJSON *arr = cJSON_CreateArray();
    if (!arr) return NULL;
    for (size_t i = 0; i < reg->count; i++) {
        cJSON *item = cJSON_CreateObject();
        if (!item) continue;
        cJSON_AddStringToObject(item, "type", "function");
        cJSON *fn = cJSON_AddObjectToObject(item, "function");
        cJSON_AddStringToObject(fn, "name", reg->entries[i].name);
        cJSON_AddStringToObject(fn, "description", reg->entries[i].description);
        cJSON *params = cJSON_Duplicate(reg->entries[i].parameters, 1);
        cJSON_AddItemToObject(fn, "parameters", params ? params : cJSON_CreateObject());
        cJSON_AddItemToArray(arr, item);
    }
    return arr;
}

size_t tools_count(const struct tool_registry *reg) {
    return reg ? reg->count : 0;
}

char *tools_format_list(const struct tool_registry *reg) {
    size_t count = reg ? reg->count : 0;
    size_t cap = 64;
    for (size_t i = 0; i < count; i++) {
        cap += strlen(reg->entries[i].name) + strlen(reg->entries[i].description) + 8;
    }
    char *out = (char *)malloc(cap);
    if (!out) return NULL;
    size_t len = (size_t)snprintf(out, cap, "Tools (%zu):", count);
    if (count == 0) {
        snprintf(out + len, cap - len, " none");
        return out;
    }
    for (size_t i = 0; i < count; i++) {
        len += (size_t)snprintf(out + len, cap - len, "\n- %s: %s",
                                reg->entries[i].name, reg->entries[i].description);
    }
    return out;
}

int tools_has(const struct tool_registry *reg, const char *name) {
    return find_entry(reg, name) != NULL;
}

char *tools_execute_blocking_cancel(const struct tool_registry *reg, const char *name,
                                    const char *args_json, int *is_error,
                                    const volatile int *cancel) {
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
    return e->execute(e->ctx, args_json, is_error, cancel);
}

char *tools_execute_blocking(const struct tool_registry *reg, const char *name,
                             const char *args_json, int *is_error) {
    return tools_execute_blocking_cancel(reg, name, args_json, is_error, NULL);
}
