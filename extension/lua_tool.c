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
    static const char *blocked[] = {
        "dofile", "loadfile", "load", "loadstring", "pcall", "xpcall",
        "coroutine", "setfenv", "getfenv", NULL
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

static cJSON *cjson_from_lua(lua_State *L, int idx, int depth, int *nodes) {
    if (depth > LUA_CONVERT_MAX_DEPTH || !nodes) return NULL;
    if (++(*nodes) > LUA_CONVERT_MAX_NODES) return NULL;
    if (!lua_checkstack(L, 4)) return NULL;
    int absidx = to_absindex(L, idx);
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
            return cJSON_CreateNull();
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
    lua_State *L = lctx->L;
    char *result = NULL;

    if (lua_load_text_file(L, tool->path) != LUA_OK) {
        const char *msg = lua_tostring(L, -1);
        result = tools_make_error_json("lua load error: %s", msg ? msg : "unknown");
        set_error_flag(is_error, 1);
        goto done;
    }
    if (lua_pcall(L, 0, 1, 0) != LUA_OK) {
        const char *msg = lua_tostring(L, -1);
        result = tools_make_error_json("lua script error: %s", msg ? msg : "unknown");
        set_error_flag(is_error, 1);
        goto done;
    }
    if (!lua_istable(L, -1)) {
        result = tools_make_error_json("lua script did not return a table");
        set_error_flag(is_error, 1);
        goto done;
    }
    lua_pushcfunction(L, lua_invoke_handler);
    lua_insert(L, -2);
    lua_pushlightuserdata(L, args);
    if (lua_pcall(L, 2, 1, 0) != LUA_OK) {
        const char *msg = lua_tostring(L, -1);
        result = tools_make_error_json("lua handler error: %s", msg ? msg : "unknown");
        set_error_flag(is_error, 1);
        goto done;
    }
    if (lua_type(L, -1) == LUA_TSTRING) {
        size_t rlen = 0;
        const char *rstr = lua_tolstring(L, -1, &rlen);
        if (rlen > LUA_RESULT_MAX_BYTES) {
            result = tools_make_error_json("lua tool result too large");
            set_error_flag(is_error, 1);
        } else {
            result = strdup(rstr ? rstr : "");
            set_error_flag(is_error, 0);
        }
    } else {
        int convert_nodes = 0;
        cJSON *converted = cjson_from_lua(L, -1, 0, &convert_nodes);
        if (!converted) {
            result = tools_make_error_json("failed to convert lua result");
            set_error_flag(is_error, 1);
        } else {
            result = cJSON_PrintUnformatted(converted);
            cJSON_Delete(converted);
            if (!result) {
                result = tools_make_error_json("out of memory");
                set_error_flag(is_error, 1);
            } else if (strlen(result) > LUA_RESULT_MAX_BYTES) {
                free(result);
                result = tools_make_error_json("lua tool result too large");
                set_error_flag(is_error, 1);
            } else {
                set_error_flag(is_error, 0);
            }
        }
    }

done:
    if (!result) result = tools_make_error_json("lua tool failed");
    cJSON_Delete(args);
    lua_ctx_destroy(lctx);
    return result;
}

static int load_lua_tool_file(struct tool_registry *reg, const char *path) {
    struct lua_ctx *lctx = lua_ctx_create();
    if (!lctx) return -1;
    lua_State *L = lctx->L;

    int rc = -1;
    char *name = NULL;
    char *description = NULL;
    cJSON *parameters = NULL;
    struct lua_tool_ctx *tc = NULL;

    if (lua_load_text_file(L, path) != LUA_OK) {
        fprintf(stderr, "tools: failed to load %s: %s\n", path, lua_err_text(L));
        goto done;
    }
    if (lua_pcall(L, 0, 1, 0) != LUA_OK) {
        fprintf(stderr, "tools: failed to evaluate %s: %s\n", path, lua_err_text(L));
        goto done;
    }
    if (!lua_istable(L, -1)) {
        fprintf(stderr, "tools: %s did not return a table\n", path);
        goto done;
    }
    int tbl = lua_gettop(L);

    name = get_lua_raw_field_string(L, tbl, "name");
    description = get_lua_raw_field_string(L, tbl, "description");
    if (!name || !tools_valid_name(name) || tools_has(reg, name)) {
        fprintf(stderr, "tools: skipping %s: invalid or duplicate name\n", path);
        goto done;
    }
    if (!description || description[0] == '\0') {
        fprintf(stderr, "tools: skipping %s: missing description\n", path);
        goto done;
    }
    lua_pushliteral(L, "parameters");
    lua_rawget(L, tbl);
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
    lua_pushliteral(L, "handler");
    lua_rawget(L, tbl);
    int has_handler = lua_isfunction(L, -1);
    lua_pop(L, 1);
    if (!has_handler) {
        fprintf(stderr, "tools: skipping %s: missing handler function\n", path);
        goto done;
    }

    tc = (struct lua_tool_ctx *)calloc(1, sizeof(*tc));
    if (!tc) goto done;
    tc->path = strdup(path);
    if (!tc->path) goto done;

    struct tool_def def;
    def.name = name;
    def.description = description;
    def.parameters = parameters;
    def.execute = lua_tool_execute;
    def.ctx = tc;
    def.destroy_ctx = lua_tool_ctx_destroy;

    if (tools_register(reg, &def) == 0) {
        parameters = NULL;
        tc = NULL;
        rc = 0;
    }

done:
    free(name);
    free(description);
    cJSON_Delete(parameters);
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
