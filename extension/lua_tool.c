#include "extension/lua_tool.h"

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>

#ifndef LUA_OK
#define LUA_OK 0
#endif

static int to_absindex(lua_State *L, int idx) {
    return (idx > 0 || idx <= LUA_REGISTRYINDEX) ? idx : (lua_gettop(L) + idx + 1);
}

static const char *lua_err_text(lua_State *L) {
    if (lua_type(L, -1) != LUA_TSTRING) return "(non-string Lua error)";
    const char *msg = lua_tostring(L, -1);
    return msg ? msg : "(non-string Lua error)";
}

#define LUA_MAX_SOURCE_BYTES (256UL * 1024UL)

static int lua_load_text_file(lua_State *L, const char *path) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        lua_pushfstring(L, "cannot open %s", path);
        return LUA_ERRFILE;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        lua_pushfstring(L, "cannot open %s: not a regular file", path);
        return LUA_ERRFILE;
    }
    if (st.st_size < 0 || (size_t)st.st_size > LUA_MAX_SOURCE_BYTES) {
        close(fd);
        lua_pushfstring(L, "%s: file too large", path);
        return LUA_ERRFILE;
    }
    FILE *f = fdopen(fd, "rb");
    if (!f) {
        close(fd);
        lua_pushfstring(L, "cannot open %s", path);
        return LUA_ERRFILE;
    }
    size_t cap = (size_t)st.st_size;
    char *buf = (char *)malloc(cap + 1);
    if (!buf) {
        fclose(f);
        lua_pushliteral(L, "out of memory");
        return LUA_ERRMEM;
    }
    size_t n = cap > 0 ? fread(buf, 1, cap, f) : 0;
    fclose(f);
    buf[n] = '\0';

    size_t start = 0;
    if (n > 0 && buf[0] == '#') {
        while (start < n && buf[start] != '\n') start++;
        if (start < n) start++;
    }
    if (start < n && (unsigned char)buf[start] == (unsigned char)LUA_SIGNATURE[0]) {
        free(buf);
        lua_pushfstring(L, "%s: attempt to load a binary chunk (mode is 't')", path);
        return LUA_ERRSYNTAX;
    }
    char chunkname[520];
    snprintf(chunkname, sizeof(chunkname), "@%s", path);
    int rc = luaL_loadbuffer(L, buf + start, n - start, chunkname);
    free(buf);
    return rc;
}

#define LUA_INSTRUCTION_LIMIT 100000
#define LUA_HOOK_STEP 1000
#define LUA_CONVERT_MAX_DEPTH 32
#define LUA_CONVERT_MAX_NODES 100000
#define LUA_MEMORY_LIMIT (8UL * 1024UL * 1024UL)
#define LUA_RESULT_MAX_BYTES (1024UL * 1024UL)

struct lua_ctx;
struct lua_alloc_state {
    size_t used;
    size_t limit;
    struct lua_ctx *owner;
};

struct lua_ctx {
    struct lua_alloc_state alloc;
    lua_State *L;
    const _Atomic int *cancel;
    size_t executed_steps;
};

struct lua_tool_ctx {
    char *path;
};

static void set_error_flag(int *is_error, int value) {
    if (is_error) *is_error = value;
}

static void *lua_limited_alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
    struct lua_alloc_state *st = (struct lua_alloc_state *)ud;
    size_t old_size = ptr ? osize : 0;
    if (nsize == 0) {
        if (ptr) {
            if (st->used >= old_size) st->used -= old_size;
            else st->used = 0;
            free(ptr);
        }
        return NULL;
    }
    if (nsize > old_size) {
        size_t grow = nsize - old_size;
        if (st->used > st->limit || grow > st->limit - st->used) return NULL;
    }
    void *np = realloc(ptr, nsize);
    if (!np) return NULL;
    if (nsize >= old_size) {
        st->used += nsize - old_size;
    } else if (st->used >= old_size - nsize) {
        st->used -= old_size - nsize;
    } else {
        st->used = 0;
    }
    return np;
}

static int lua_cancel_requested(const _Atomic int *cancel) {
    return cancel && atomic_load_explicit(cancel, memory_order_relaxed) != 0;
}

static void lua_hook(lua_State *L, lua_Debug *ar) {
    (void)ar;
    void *ud = NULL;
    (void)lua_getallocf(L, &ud);
    struct lua_alloc_state *st = (struct lua_alloc_state *)ud;
    if (st && st->owner) {
        if (lua_cancel_requested(st->owner->cancel)) {
            luaL_error(L, "lua tool cancelled");
        }
        st->owner->executed_steps += LUA_HOOK_STEP;
        if (st->owner->executed_steps < LUA_INSTRUCTION_LIMIT) return;
    }
    luaL_error(L, "lua tool instruction limit exceeded");
}

#define LUA_STR_PATTERN_MAX_LEN 64
#define LUA_STR_PATTERN_MAX_INPUT 4096
#define LUA_STR_PATTERN_MAX_QUANTIFIERS 2

static int lua_safe_string_pattern_call(lua_State *L, int is_find) {
    int nargs = lua_gettop(L);
    int plain = is_find && nargs >= 4 && lua_toboolean(L, 4);
    if (!plain) {
        size_t slen = 0, plen = 0;
        (void)luaL_checklstring(L, 1, &slen);
        const char *pat = luaL_checklstring(L, 2, &plen);
        if (slen > LUA_STR_PATTERN_MAX_INPUT || plen > LUA_STR_PATTERN_MAX_LEN) {
            return luaL_error(L, "lua string pattern or input too large");
        }
        int quants = 0;
        for (size_t i = 0; i < plen; i++) {
            if (pat[i] == '%') {
                if (i + 1 < plen) i++;
                continue;
            }
            if (pat[i] == '*' || pat[i] == '+' || pat[i] == '-' || pat[i] == '?') {
                if (++quants > LUA_STR_PATTERN_MAX_QUANTIFIERS) {
                    return luaL_error(L, "lua string pattern too complex");
                }
            }
        }
    }
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_call(L, nargs, LUA_MULTRET);
    return lua_gettop(L);
}

static int lua_safe_string_find(lua_State *L) { return lua_safe_string_pattern_call(L, 1); }
static int lua_safe_string_pat(lua_State *L) { return lua_safe_string_pattern_call(L, 0); }

static void wrap_string_fn(lua_State *L, const char *name, lua_CFunction wrapper) {
    lua_getfield(L, -1, name);
    if (lua_isfunction(L, -1)) {
        lua_pushcclosure(L, wrapper, 1);
        lua_setfield(L, -2, name);
    } else {
        lua_pop(L, 1);
    }
}

static void open_safe_libs(lua_State *L) {
    static const luaL_Reg safe_libs[] = {
        {"", luaopen_base},
        {LUA_TABLIBNAME, luaopen_table},
        {LUA_STRLIBNAME, luaopen_string},
        {LUA_MATHLIBNAME, luaopen_math},
        {NULL, NULL},
    };
    for (const luaL_Reg *lib = safe_libs; lib->func; lib++) {
        lua_pushcfunction(L, lib->func);
        lua_pushstring(L, lib->name);
        lua_call(L, 1, 0);
    }
    lua_getglobal(L, LUA_STRLIBNAME);
    if (lua_istable(L, -1)) {
        wrap_string_fn(L, "find", lua_safe_string_find);
        wrap_string_fn(L, "match", lua_safe_string_pat);
        wrap_string_fn(L, "gsub", lua_safe_string_pat);
        wrap_string_fn(L, "gmatch", lua_safe_string_pat);
    }
    lua_pop(L, 1);
    static const char *blocked[] = {
        "dofile", "loadfile", "load", "loadstring", "pcall", "xpcall",
        "coroutine", "setfenv", "getfenv", "newproxy", NULL
    };
    for (size_t i = 0; blocked[i]; i++) {
        lua_pushnil(L);
        lua_setglobal(L, blocked[i]);
    }
}

static struct lua_ctx *lua_ctx_create(void) {
    struct lua_ctx *ctx = (struct lua_ctx *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->alloc.limit = LUA_MEMORY_LIMIT;
    ctx->alloc.owner = ctx;
    ctx->L = lua_newstate(lua_limited_alloc, &ctx->alloc);
    if (!ctx->L) {
        free(ctx);
        return NULL;
    }
    open_safe_libs(ctx->L);
    lua_sethook(ctx->L, lua_hook, LUA_MASKCOUNT, LUA_HOOK_STEP);
    return ctx;
}

static void lua_ctx_destroy(struct lua_ctx *ctx) {
    if (!ctx) return;
    if (ctx->L) lua_close(ctx->L);
    free(ctx);
}

static void push_cjson(lua_State *L, const cJSON *item, int depth, int *nodes) {
    if (depth > LUA_CONVERT_MAX_DEPTH || !nodes || ++(*nodes) > LUA_CONVERT_MAX_NODES) {
        luaL_error(L, "tool arguments too deeply nested or too large");
        return;
    }
    if (!lua_checkstack(L, 4)) {
        luaL_error(L, "lua stack overflow");
        return;
    }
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
            push_cjson(L, cJSON_GetArrayItem(item, i), depth + 1, nodes);
            lua_rawseti(L, -2, i + 1);
        }
    } else if (cJSON_IsObject(item)) {
        lua_newtable(L);
        const cJSON *child = NULL;
        cJSON_ArrayForEach(child, item) {
            if (!child->string) continue;
            push_cjson(L, child, depth + 1, nodes);
            lua_setfield(L, -2, child->string);
        }
    } else {
        lua_pushnil(L);
    }
}

static int lua_invoke_handler(lua_State *L) {
    /* Stack: 1 = module table, 2 = lightuserdata (const cJSON *args) */
    const cJSON *args = (const cJSON *)lua_touserdata(L, 2);
    lua_getfield(L, 1, "handler");
    if (!lua_isfunction(L, -1)) {
        return luaL_error(L, "lua script has no handler function");
    }
    int nodes = 0;
    push_cjson(L, args, 0, &nodes);
    lua_call(L, 1, 1);
    return 1;
}

static int budget_add(size_t *bytes, size_t add) {
    if (!bytes || add > LUA_RESULT_MAX_BYTES || *bytes > LUA_RESULT_MAX_BYTES - add) return 0;
    *bytes += add;
    return 1;
}

static cJSON *cjson_from_lua(lua_State *L, int idx, int depth, int *nodes, size_t *bytes) {
    if (depth > LUA_CONVERT_MAX_DEPTH || !nodes || !bytes) return NULL;
    if (++(*nodes) > LUA_CONVERT_MAX_NODES) return NULL;
    if (!lua_checkstack(L, 4)) return NULL;
    int absidx = to_absindex(L, idx);
    int type = lua_type(L, absidx);
    switch (type) {
        case LUA_TNIL:
            return budget_add(bytes, 5) ? cJSON_CreateNull() : NULL;
        case LUA_TBOOLEAN:
            return budget_add(bytes, 6)
                       ? (lua_toboolean(L, absidx) ? cJSON_CreateTrue() : cJSON_CreateFalse())
                       : NULL;
        case LUA_TNUMBER:
            return budget_add(bytes, 24) ? cJSON_CreateNumber((double)lua_tonumber(L, absidx)) : NULL;
        case LUA_TSTRING: {
            size_t slen = 0;
            const char *s = lua_tolstring(L, absidx, &slen);
            if (!budget_add(bytes, slen + 3)) return NULL;
            return cJSON_CreateString(s ? s : "");
        }
        case LUA_TTABLE: {
            if (!budget_add(bytes, 2)) return NULL;
            int is_array = 1;
            int count = 0;
            int max = 0;
            lua_pushnil(L);
            while (lua_next(L, absidx) != 0) {
                if (lua_type(L, -2) != LUA_TNUMBER) {
                    is_array = 0;
                } else {
                    lua_Number k = lua_tonumber(L, -2);
                    if (!(k >= 1.0 && k <= (lua_Number)INT_MAX)) {
                        is_array = 0;
                    } else {
                        int ki = (int)k;
                        if ((lua_Number)ki != k || ki < 1) {
                            is_array = 0;
                        } else {
                            count++;
                            if (ki > max) max = ki;
                        }
                    }
                }
                lua_pop(L, 1);
            }
            if (is_array && count > 0 && max == count) {
                cJSON *arr = cJSON_CreateArray();
                if (!arr) return NULL;
                for (int i = 1; i <= max; i++) {
                    lua_rawgeti(L, absidx, i);
                    cJSON *v = cjson_from_lua(L, -1, depth + 1, nodes, bytes);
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
                size_t klen = 0;
                int kt = lua_type(L, -2);
                if (kt == LUA_TSTRING) {
                    key = lua_tolstring(L, -2, &klen);
                } else if (kt == LUA_TNUMBER) {
                    int n = snprintf(keybuf, sizeof(keybuf), "%g", (double)lua_tonumber(L, -2));
                    key = keybuf;
                    klen = n > 0 ? (size_t)n : 0;
                }
                if (key) {
                    if (!budget_add(bytes, klen + 4)) {
                        lua_pop(L, 2);
                        cJSON_Delete(obj);
                        return NULL;
                    }
                    cJSON *v = cjson_from_lua(L, -1, depth + 1, nodes, bytes);
                    if (!v || !cJSON_AddItemToObject(obj, key, v)) {
                        cJSON_Delete(v);
                        lua_pop(L, 2);
                        cJSON_Delete(obj);
                        return NULL;
                    }
                }
                lua_pop(L, 1);
            }
            return obj;
        }
        default:
            return budget_add(bytes, 5) ? cJSON_CreateNull() : NULL;
    }
}

static char *get_lua_raw_field_string(lua_State *L, int table_idx, const char *field) {
    int absidx = to_absindex(L, table_idx);
    lua_pushstring(L, field);
    lua_rawget(L, absidx);
    char *out = NULL;
    if (lua_type(L, -1) == LUA_TSTRING) {
        out = strdup(lua_tostring(L, -1));
    }
    lua_pop(L, 1);
    return out;
}

static void lua_tool_ctx_destroy(void *ctx) {
    struct lua_tool_ctx *tc = (struct lua_tool_ctx *)ctx;
    if (!tc) return;
    free(tc->path);
    free(tc);
}

struct lua_exec_env {
    const char *path;
    const cJSON *args;
    char *result;
    int is_error;
};

static int lua_exec_protected(lua_State *L) {
    struct lua_exec_env *env = (struct lua_exec_env *)lua_touserdata(L, 1);
    if (lua_load_text_file(L, env->path) != LUA_OK) {
        env->result = tools_make_error_json("lua load error: %s", lua_err_text(L));
        env->is_error = 1;
        return 0;
    }
    if (lua_pcall(L, 0, 1, 0) != LUA_OK) {
        env->result = tools_make_error_json("lua script error: %s", lua_err_text(L));
        env->is_error = 1;
        return 0;
    }
    if (!lua_istable(L, -1)) {
        env->result = tools_make_error_json("lua script did not return a table");
        env->is_error = 1;
        return 0;
    }
    lua_pushcfunction(L, lua_invoke_handler);
    lua_insert(L, -2);
    lua_pushlightuserdata(L, (void *)env->args);
    if (lua_pcall(L, 2, 1, 0) != LUA_OK) {
        env->result = tools_make_error_json("lua handler error: %s", lua_err_text(L));
        env->is_error = 1;
        return 0;
    }
    if (lua_type(L, -1) == LUA_TSTRING) {
        size_t rlen = 0;
        const char *rstr = lua_tolstring(L, -1, &rlen);
        if (rlen > LUA_RESULT_MAX_BYTES) {
            env->result = tools_make_error_json("lua tool result too large");
            env->is_error = 1;
        } else {
            env->result = strdup(rstr ? rstr : "");
            env->is_error = 0;
        }
    } else {
        int convert_nodes = 0;
        size_t convert_bytes = 0;
        cJSON *converted = cjson_from_lua(L, -1, 0, &convert_nodes, &convert_bytes);
        if (!converted) {
            env->result = tools_make_error_json("failed to convert lua result");
            env->is_error = 1;
        } else {
            env->result = cJSON_PrintUnformatted(converted);
            cJSON_Delete(converted);
            if (!env->result) {
                env->result = tools_make_error_json("out of memory");
                env->is_error = 1;
            } else if (strlen(env->result) > LUA_RESULT_MAX_BYTES) {
                free(env->result);
                env->result = tools_make_error_json("lua tool result too large");
                env->is_error = 1;
            } else {
                env->is_error = 0;
            }
        }
    }
    return 0;
}

static char *lua_tool_execute(void *ctx, const char *args_json, int *is_error,
                              const _Atomic int *cancel) {
    const struct lua_tool_ctx *tool = (const struct lua_tool_ctx *)ctx;
    if (lua_cancel_requested(cancel)) {
        set_error_flag(is_error, 1);
        return tools_make_error_json("lua tool cancelled");
    }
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

    struct lua_ctx *lctx = lua_ctx_create();
    if (!lctx) {
        cJSON_Delete(args);
        set_error_flag(is_error, 1);
        return tools_make_error_json("cannot create Lua state");
    }
    lctx->cancel = cancel;

    struct lua_exec_env env;
    memset(&env, 0, sizeof(env));
    env.path = tool->path;
    env.args = args;
    env.is_error = 1;

    if (lua_cpcall(lctx->L, lua_exec_protected, &env) != LUA_OK) {
        free(env.result);
        env.result = tools_make_error_json("lua runtime error: %s", lua_err_text(lctx->L));
        env.is_error = 1;
    }

    if (!env.result) {
        env.result = tools_make_error_json("lua tool failed");
        env.is_error = 1;
    }
    set_error_flag(is_error, env.is_error);
    cJSON_Delete(args);
    lua_ctx_destroy(lctx);
    return env.result;
}

struct lua_load_env {
    struct tool_registry *reg;
    const char *path;
    char *name;
    char *description;
    cJSON *parameters;
    int ok;
};

static int lua_load_protected(lua_State *L) {
    struct lua_load_env *env = (struct lua_load_env *)lua_touserdata(L, 1);
    if (lua_load_text_file(L, env->path) != LUA_OK) {
        fprintf(stderr, "tools: failed to load %s: %s\n", env->path, lua_err_text(L));
        return 0;
    }
    if (lua_pcall(L, 0, 1, 0) != LUA_OK) {
        fprintf(stderr, "tools: failed to evaluate %s: %s\n", env->path, lua_err_text(L));
        return 0;
    }
    if (!lua_istable(L, -1)) {
        fprintf(stderr, "tools: %s did not return a table\n", env->path);
        return 0;
    }
    int tbl = lua_gettop(L);

    env->name = get_lua_raw_field_string(L, tbl, "name");
    env->description = get_lua_raw_field_string(L, tbl, "description");
    if (!env->name || !tools_valid_name(env->name) || tools_has(env->reg, env->name)) {
        fprintf(stderr, "tools: skipping %s: invalid or duplicate name\n", env->path);
        return 0;
    }
    if (!env->description || env->description[0] == '\0') {
        fprintf(stderr, "tools: skipping %s: missing description\n", env->path);
        return 0;
    }
    lua_pushliteral(L, "parameters");
    lua_rawget(L, tbl);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        fprintf(stderr, "tools: skipping %s: missing parameters table\n", env->path);
        return 0;
    }
    int convert_nodes = 0;
    size_t convert_bytes = 0;
    env->parameters = cjson_from_lua(L, -1, 0, &convert_nodes, &convert_bytes);
    lua_pop(L, 1);
    if (!env->parameters || !cJSON_IsObject(env->parameters)) {
        fprintf(stderr, "tools: skipping %s: parameters must be an object\n", env->path);
        return 0;
    }
    lua_pushliteral(L, "handler");
    lua_rawget(L, tbl);
    int has_handler = lua_isfunction(L, -1);
    lua_pop(L, 1);
    if (!has_handler) {
        fprintf(stderr, "tools: skipping %s: missing handler function\n", env->path);
        return 0;
    }
    env->ok = 1;
    return 0;
}

static int load_lua_tool_file(struct tool_registry *reg, const char *path) {
    struct lua_ctx *lctx = lua_ctx_create();
    if (!lctx) return -1;

    int rc = -1;
    struct lua_tool_ctx *tc = NULL;
    struct lua_load_env env;
    memset(&env, 0, sizeof(env));
    env.reg = reg;
    env.path = path;

    if (lua_cpcall(lctx->L, lua_load_protected, &env) != LUA_OK) {
        fprintf(stderr, "tools: failed to inspect %s: %s\n", path, lua_err_text(lctx->L));
        goto done;
    }
    if (!env.ok) goto done;

    tc = (struct lua_tool_ctx *)calloc(1, sizeof(*tc));
    if (!tc) goto done;
    tc->path = strdup(path);
    if (!tc->path) goto done;

    struct tool_def def;
    def.name = env.name;
    def.description = env.description;
    def.parameters = env.parameters;
    def.execute = lua_tool_execute;
    def.ctx = tc;
    def.destroy_ctx = lua_tool_ctx_destroy;

    if (tools_register(reg, &def) == 0) {
        env.parameters = NULL;
        tc = NULL;
        rc = 0;
    }

done:
    free(env.name);
    free(env.description);
    cJSON_Delete(env.parameters);
    lua_tool_ctx_destroy(tc);
    lua_ctx_destroy(lctx);
    return rc;
}

static int cmp_str(const void *a, const void *b) {
    const char *const *sa = (const char *const *)a;
    const char *const *sb = (const char *const *)b;
    return strcmp(*sa, *sb);
}

int lua_tools_register_dir(struct tool_registry *reg, const char *dirpath) {
    if (!reg || !dirpath) return -1;
    DIR *dir = opendir(dirpath);
    if (!dir) return 0;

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
        (void)load_lua_tool_file(reg, path);
        free(names[i]);
    }
    free(names);
    return 0;
}
