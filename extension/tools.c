#include "extension/tools.h"

#include <ctype.h>
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>

#include "extension/shell.h"
#include "utils/fs_util.h"

#define LUA_INSTRUCTION_LIMIT 100000
#define LUA_CONVERT_MAX_DEPTH 32
#define LUA_CONVERT_MAX_NODES 100000
#define LUA_MEMORY_LIMIT (8UL * 1024UL * 1024UL)
#define LUA_RESULT_MAX_BYTES (1024UL * 1024UL)

struct lua_alloc_state {
    size_t used;
    size_t limit;
};

static void *lua_limited_alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
    struct lua_alloc_state *st = (struct lua_alloc_state *)ud;
    if (nsize == 0) {
        if (ptr) {
            if (st->used >= osize) st->used -= osize;
            else st->used = 0;
            free(ptr);
        }
        return NULL;
    }
    if (nsize > osize) {
        size_t grow = nsize - osize;
        if (st->used > st->limit || grow > st->limit - st->used) return NULL;
    }
    void *np = realloc(ptr, nsize);
    if (!np) return NULL;
    if (nsize >= osize) {
        st->used += nsize - osize;
    } else if (st->used >= osize - nsize) {
        st->used -= osize - nsize;
    } else {
        st->used = 0;
    }
    return np;
}

struct lua_tool {
    char *name;
    char *description;
    char *path;
    cJSON *parameters;
};

struct tool_registry {
    struct claw_config cfg;
    int shell_enabled;
    struct lua_tool *lua_tools;
    size_t lua_count;
};

static char *make_error_json(const char *fmt, ...) {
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

static void set_error_flag(int *is_error, int value) {
    if (is_error) *is_error = value;
}

static int valid_tool_name(const char *name) {
    if (!name) return 0;
    size_t len = strlen(name);
    if (len < 1 || len > 64) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!(isalnum(c) || c == '_' || c == '-')) return 0;
    }
    return 1;
}

static void lua_hook(lua_State *L, lua_Debug *ar) {
    (void)ar;
    luaL_error(L, "lua tool instruction limit exceeded");
}

static void open_safe_libs(lua_State *L) {
    int libs = LUA_GLIBK | LUA_MATHLIBK | LUA_STRLIBK | LUA_TABLIBK | LUA_UTF8LIBK;
    luaL_openselectedlibs(L, libs, 0);
    static const char *blocked[] = {
        "dofile", "loadfile", "load", "pcall", "xpcall", "coroutine", NULL
    };
    for (size_t i = 0; blocked[i]; i++) {
        lua_pushnil(L);
        lua_setglobal(L, blocked[i]);
    }
}

struct lua_ctx {
    lua_State *L;
    struct lua_alloc_state alloc;
};

static struct lua_ctx *lua_ctx_create(void) {
    struct lua_ctx *ctx = (struct lua_ctx *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->alloc.limit = LUA_MEMORY_LIMIT;
    ctx->L = lua_newstate(lua_limited_alloc, &ctx->alloc, 0);
    if (!ctx->L) {
        free(ctx);
        return NULL;
    }
    open_safe_libs(ctx->L);
    lua_sethook(ctx->L, lua_hook, LUA_MASKCOUNT, LUA_INSTRUCTION_LIMIT);
    return ctx;
}

static void lua_ctx_destroy(struct lua_ctx *ctx) {
    if (!ctx) return;
    if (ctx->L) lua_close(ctx->L);
    free(ctx);
}

static void push_cjson(lua_State *L, const cJSON *item) {
    if (!item || cJSON_IsNull(item)) {
        lua_pushnil(L);
    } else if (cJSON_IsBool(item)) {
        lua_pushboolean(L, cJSON_IsTrue(item));
    } else if (cJSON_IsNumber(item)) {
        lua_pushnumber(L, cJSON_GetNumberValue(item));
    } else if (cJSON_IsString(item)) {
        lua_pushstring(L, item->valuestring ? item->valuestring : "");
    } else if (cJSON_IsArray(item)) {
        lua_newtable(L);
        int n = cJSON_GetArraySize(item);
        for (int i = 0; i < n; i++) {
            push_cjson(L, cJSON_GetArrayItem(item, i));
            lua_rawseti(L, -2, i + 1);
        }
    } else if (cJSON_IsObject(item)) {
        lua_newtable(L);
        const cJSON *child = NULL;
        cJSON_ArrayForEach(child, item) {
            if (!child->string) continue;
            push_cjson(L, child);
            lua_setfield(L, -2, child->string);
        }
    } else {
        lua_pushnil(L);
    }
}

static cJSON *cjson_from_lua(lua_State *L, int idx, int depth, int *nodes) {
    if (depth > LUA_CONVERT_MAX_DEPTH || !nodes) return NULL;
    if (++(*nodes) > LUA_CONVERT_MAX_NODES) return NULL;
    int absidx = lua_absindex(L, idx);
    int type = lua_type(L, absidx);
    switch (type) {
        case LUA_TNIL:
            return cJSON_CreateNull();
        case LUA_TBOOLEAN:
            return lua_toboolean(L, absidx) ? cJSON_CreateTrue() : cJSON_CreateFalse();
        case LUA_TNUMBER:
            return cJSON_CreateNumber((double)lua_tonumber(L, absidx));
        case LUA_TSTRING:
            return cJSON_CreateString(lua_tostring(L, absidx));
        case LUA_TTABLE: {
            int is_array = 1;
            int count = 0;
            int max = 0;
            lua_pushnil(L);
            while (lua_next(L, absidx) != 0) {
                if (lua_type(L, -2) != LUA_TNUMBER) {
                    is_array = 0;
                } else {
                    lua_Number k = lua_tonumber(L, -2);
                    int ki = (int)k;
                    if ((lua_Number)ki != k || ki < 1) {
                        is_array = 0;
                    } else {
                        count++;
                        if (ki > max) max = ki;
                    }
                }
                lua_pop(L, 1);
            }
            if (is_array && count > 0 && max == count) {
                cJSON *arr = cJSON_CreateArray();
                if (!arr) return NULL;
                for (int i = 1; i <= max; i++) {
                    lua_rawgeti(L, absidx, i);
                    cJSON *v = cjson_from_lua(L, -1, depth + 1, nodes);
                    lua_pop(L, 1);
                    if (!v) {
                        cJSON_Delete(arr);
                        return NULL;
                    }
                    cJSON_AddItemToArray(arr, v);
                }
                return arr;
            }
            cJSON *obj = cJSON_CreateObject();
            if (!obj) return NULL;
            lua_pushnil(L);
            while (lua_next(L, absidx) != 0) {
                char keybuf[64];
                const char *key = NULL;
                int kt = lua_type(L, -2);
                if (kt == LUA_TSTRING) {
                    key = lua_tostring(L, -2);
                } else if (kt == LUA_TNUMBER) {
                    snprintf(keybuf, sizeof(keybuf), "%g", (double)lua_tonumber(L, -2));
                    key = keybuf;
                }
                if (key) {
                    cJSON *v = cjson_from_lua(L, -1, depth + 1, nodes);
                    if (!v) {
                        lua_pop(L, 1);
                        cJSON_Delete(obj);
                        return NULL;
                    }
                    cJSON_AddItemToObject(obj, key, v);
                }
                lua_pop(L, 1);
            }
            return obj;
        }
        default:
            return cJSON_CreateNull();
    }
}



static char *get_lua_field_string(lua_State *L, int table_idx, const char *field) {
    lua_getfield(L, table_idx, field);
    char *out = NULL;
    if (lua_type(L, -1) == LUA_TSTRING) {
        out = strdup(lua_tostring(L, -1));
    }
    lua_pop(L, 1);
    return out;
}

static int load_lua_tool_metadata(struct tool_registry *reg, const char *path) {
    struct lua_ctx *ctx = lua_ctx_create();
    if (!ctx) return -1;
    lua_State *L = ctx->L;

    int rc = -1;
    char *name = NULL;
    char *description = NULL;
    cJSON *parameters = NULL;

    if (luaL_loadfile(L, path) != LUA_OK) {
        fprintf(stderr, "tools: failed to load %s: %s\n", path, lua_tostring(L, -1));
        goto done;
    }
    if (lua_pcall(L, 0, 1, 0) != LUA_OK) {
        fprintf(stderr, "tools: failed to evaluate %s: %s\n", path, lua_tostring(L, -1));
        goto done;
    }
    if (!lua_istable(L, -1)) {
        fprintf(stderr, "tools: %s did not return a table\n", path);
        goto done;
    }
    int tbl = lua_gettop(L);

    name = get_lua_field_string(L, tbl, "name");
    description = get_lua_field_string(L, tbl, "description");
    if (!name || !valid_tool_name(name) || tools_has(reg, name)) {
        fprintf(stderr, "tools: skipping %s: invalid or duplicate name\n", path);
        goto done;
    }
    if (!description || description[0] == '\0') {
        fprintf(stderr, "tools: skipping %s: missing description\n", path);
        goto done;
    }
    lua_getfield(L, tbl, "parameters");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        fprintf(stderr, "tools: skipping %s: missing parameters table\n", path);
        goto done;
    }
    int convert_nodes = 0;
    parameters = cjson_from_lua(L, -1, 0, &convert_nodes);
    lua_pop(L, 1);
    if (!parameters || !cJSON_IsObject(parameters)) {
        fprintf(stderr, "tools: skipping %s: parameters must be an object\n", path);
        goto done;
    }
    lua_getfield(L, tbl, "handler");
    int has_handler = lua_isfunction(L, -1);
    lua_pop(L, 1);
    if (!has_handler) {
        fprintf(stderr, "tools: skipping %s: missing handler function\n", path);
        goto done;
    }

    struct lua_tool *grown = (struct lua_tool *)realloc(
        reg->lua_tools, (reg->lua_count + 1) * sizeof(*reg->lua_tools));
    if (!grown) goto done;
    reg->lua_tools = grown;
    struct lua_tool *t = &reg->lua_tools[reg->lua_count];
    t->name = name;
    t->description = description;
    t->path = strdup(path);
    t->parameters = parameters;
    if (!t->path) {
        free(t->name);
        free(t->description);
        cJSON_Delete(t->parameters);
        goto done;
    }
    reg->lua_count++;
    name = NULL;
    description = NULL;
    parameters = NULL;
    rc = 0;

done:
    free(name);
    free(description);
    cJSON_Delete(parameters);
    lua_ctx_destroy(ctx);
    return rc;
}

static int cmp_str(const void *a, const void *b) {
    const char *const *sa = (const char *const *)a;
    const char *const *sb = (const char *const *)b;
    return strcmp(*sa, *sb);
}

struct tool_registry *tools_load(const struct claw_config *cfg) {
    if (!cfg) return NULL;
    struct tool_registry *reg = (struct tool_registry *)calloc(1, sizeof(*reg));
    if (!reg) return NULL;
    memcpy(&reg->cfg, cfg, sizeof(reg->cfg));
    reg->shell_enabled = cfg->shell.enabled ? 1 : 0;

    char dirpath[1300];
    snprintf(dirpath, sizeof(dirpath), "%s/tools", cfg->workspace);
    DIR *dir = opendir(dirpath);
    if (!dir) return reg;

    char **names = NULL;
    size_t count = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        size_t len = strlen(de->d_name);
        if (len <= 4 || strcmp(de->d_name + len - 4, ".lua") != 0) continue;
        char **grown = (char **)realloc(names, (count + 1) * sizeof(char *));
        if (!grown) break;
        names = grown;
        names[count] = strdup(de->d_name);
        if (!names[count]) break;
        count++;
    }
    closedir(dir);
    if (count > 1) qsort(names, count, sizeof(char *), cmp_str);

    for (size_t i = 0; i < count; i++) {
        char path[1800];
        snprintf(path, sizeof(path), "%s/%s", dirpath, names[i]);
        (void)load_lua_tool_metadata(reg, path);
        free(names[i]);
    }
    free(names);
    return reg;
}

void tools_registry_destroy(struct tool_registry *reg) {
    if (!reg) return;
    for (size_t i = 0; i < reg->lua_count; i++) {
        free(reg->lua_tools[i].name);
        free(reg->lua_tools[i].description);
        free(reg->lua_tools[i].path);
        cJSON_Delete(reg->lua_tools[i].parameters);
    }
    free(reg->lua_tools);
    free(reg);
}

static cJSON *build_shell_function_schema(void) {
    cJSON *item = cJSON_CreateObject();
    if (!item) return NULL;
    cJSON_AddStringToObject(item, "type", "function");
    cJSON *fn = cJSON_AddObjectToObject(item, "function");
    cJSON_AddStringToObject(fn, "name", "shell");
    cJSON_AddStringToObject(fn, "description",
        "Run a shell command via /bin/sh -c in the workspace. Returns JSON with exit_code, stdout, stderr, timed_out, truncated.");
    cJSON *params = cJSON_AddObjectToObject(fn, "parameters");
    cJSON_AddStringToObject(params, "type", "object");
    cJSON *props = cJSON_AddObjectToObject(params, "properties");
    cJSON *cmd = cJSON_AddObjectToObject(props, "command");
    cJSON_AddStringToObject(cmd, "type", "string");
    cJSON_AddStringToObject(cmd, "description", "Shell command to execute");
    cJSON *req = cJSON_AddArrayToObject(params, "required");
    cJSON_AddItemToArray(req, cJSON_CreateString("command"));
    cJSON_AddFalseToObject(params, "additionalProperties");
    return item;
}

cJSON *tools_openai_schema(const struct tool_registry *reg) {
    if (!reg) return NULL;
    cJSON *arr = cJSON_CreateArray();
    if (!arr) return NULL;
    if (reg->shell_enabled) {
        cJSON *item = build_shell_function_schema();
        if (item) cJSON_AddItemToArray(arr, item);
    }
    for (size_t i = 0; i < reg->lua_count; i++) {
        cJSON *item = cJSON_CreateObject();
        if (!item) continue;
        cJSON_AddStringToObject(item, "type", "function");
        cJSON *fn = cJSON_AddObjectToObject(item, "function");
        cJSON_AddStringToObject(fn, "name", reg->lua_tools[i].name);
        cJSON_AddStringToObject(fn, "description", reg->lua_tools[i].description);
        cJSON *params = cJSON_Duplicate(reg->lua_tools[i].parameters, 1);
        cJSON_AddItemToObject(fn, "parameters", params ? params : cJSON_CreateObject());
        cJSON_AddItemToArray(arr, item);
    }
    return arr;
}

size_t tools_count(const struct tool_registry *reg) {
    if (!reg) return 0;
    return (reg->shell_enabled ? 1 : 0) + reg->lua_count;
}

int tools_has(const struct tool_registry *reg, const char *name) {
    if (!reg || !name) return 0;
    if (reg->shell_enabled && strcmp(name, "shell") == 0) return 1;
    for (size_t i = 0; i < reg->lua_count; i++) {
        if (strcmp(reg->lua_tools[i].name, name) == 0) return 1;
    }
    return 0;
}

static char *execute_shell_tool(const struct tool_registry *reg, const char *args_json, int *is_error) {
    cJSON *args = NULL;
    if (!args_json || args_json[0] == '\0') {
        args = cJSON_CreateObject();
    } else {
        args = cJSON_Parse(args_json);
    }
    if (!args) {
        set_error_flag(is_error, 1);
        return make_error_json("invalid tool arguments JSON");
    }
    cJSON *cmd = cJSON_GetObjectItemCaseSensitive(args, "command");
    if (!cJSON_IsString(cmd) || !cmd->valuestring || cmd->valuestring[0] == '\0') {
        cJSON_Delete(args);
        set_error_flag(is_error, 1);
        return make_error_json("shell tool requires a non-empty string 'command'");
    }
    struct shell_options opts;
    opts.cwd = reg->cfg.shell.cwd[0] ? reg->cfg.shell.cwd : reg->cfg.workspace;
    opts.timeout_sec = reg->cfg.shell.timeout_sec;
    opts.max_output_bytes = reg->cfg.shell.max_output_bytes;
    struct shell_result sr;
    memset(&sr, 0, sizeof(sr));
    int rc = shell_exec(cmd->valuestring, &opts, &sr);
    cJSON_Delete(args);
    if (rc != 0) {
        char *out = make_error_json("%s", sr.error ? sr.error : "shell execution failed");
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
    return out ? out : make_error_json("out of memory");
}

static const struct lua_tool *find_lua_tool(const struct tool_registry *reg, const char *name) {
    for (size_t i = 0; i < reg->lua_count; i++) {
        if (strcmp(reg->lua_tools[i].name, name) == 0) return &reg->lua_tools[i];
    }
    return NULL;
}

static char *execute_lua_tool(const struct lua_tool *tool, const char *args_json, int *is_error) {
    cJSON *args = NULL;
    if (!args_json || args_json[0] == '\0') {
        args = cJSON_CreateObject();
    } else {
        args = cJSON_Parse(args_json);
    }
    if (!args) {
        set_error_flag(is_error, 1);
        return make_error_json("invalid tool arguments JSON");
    }

    struct lua_ctx *ctx = lua_ctx_create();
    if (!ctx) {
        cJSON_Delete(args);
        set_error_flag(is_error, 1);
        return make_error_json("cannot create Lua state");
    }
    lua_State *L = ctx->L;
    char *result = NULL;

    if (luaL_loadfile(L, tool->path) != LUA_OK) {
        const char *msg = lua_tostring(L, -1);
        result = make_error_json("lua load error: %s", msg ? msg : "unknown");
        set_error_flag(is_error, 1);
        goto done;
    }
    if (lua_pcall(L, 0, 1, 0) != LUA_OK) {
        const char *msg = lua_tostring(L, -1);
        result = make_error_json("lua script error: %s", msg ? msg : "unknown");
        set_error_flag(is_error, 1);
        goto done;
    }
    if (!lua_istable(L, -1)) {
        result = make_error_json("lua script did not return a table");
        set_error_flag(is_error, 1);
        goto done;
    }
    int tbl = lua_gettop(L);
    lua_getfield(L, tbl, "handler");
    if (!lua_isfunction(L, -1)) {
        result = make_error_json("lua script has no handler function");
        set_error_flag(is_error, 1);
        goto done;
    }
    push_cjson(L, args);
    if (lua_pcall(L, 1, 1, 0) != LUA_OK) {
        const char *msg = lua_tostring(L, -1);
        result = make_error_json("lua handler error: %s", msg ? msg : "unknown");
        set_error_flag(is_error, 1);
        goto done;
    }
    if (lua_type(L, -1) == LUA_TSTRING) {
        size_t rlen = 0;
        const char *rstr = lua_tolstring(L, -1, &rlen);
        if (rlen > LUA_RESULT_MAX_BYTES) {
            result = make_error_json("lua tool result too large");
            set_error_flag(is_error, 1);
        } else {
            result = strdup(rstr ? rstr : "");
            set_error_flag(is_error, 0);
        }
    } else {
        int convert_nodes = 0;
        cJSON *converted = cjson_from_lua(L, -1, 0, &convert_nodes);
        if (!converted) {
            result = make_error_json("failed to convert lua result");
            set_error_flag(is_error, 1);
        } else {
            result = cJSON_PrintUnformatted(converted);
            cJSON_Delete(converted);
            if (!result) {
                result = make_error_json("out of memory");
                set_error_flag(is_error, 1);
            } else if (strlen(result) > LUA_RESULT_MAX_BYTES) {
                free(result);
                result = make_error_json("lua tool result too large");
                set_error_flag(is_error, 1);
            } else {
                set_error_flag(is_error, 0);
            }
        }
    }

done:
    if (!result) result = make_error_json("lua tool failed");
    cJSON_Delete(args);
    lua_ctx_destroy(ctx);
    return result;
}

char *tools_execute_blocking(const struct tool_registry *reg, const char *name,
                             const char *args_json, int *is_error) {
    set_error_flag(is_error, 0);
    if (!reg || !name) {
        set_error_flag(is_error, 1);
        return make_error_json("invalid tool call");
    }
    if (reg->shell_enabled && strcmp(name, "shell") == 0) {
        return execute_shell_tool(reg, args_json, is_error);
    }
    const struct lua_tool *lt = find_lua_tool(reg, name);
    if (lt) {
        return execute_lua_tool(lt, args_json, is_error);
    }
    set_error_flag(is_error, 1);
    return make_error_json("unknown tool: %s", name);
}
