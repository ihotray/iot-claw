#include "agent.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "secret.h"

#define BASE_SYSTEM_PROMPT \
    "You are iot-claw, a concise and helpful IoT assistant. Use tools when needed and follow skill instructions."
#define AGENT_MAX_INPUT_BYTES (32 * 1024)
#define AGENT_MAX_TOOL_CALLS_PER_RESPONSE 16
#define AGENT_MAX_TOTAL_TOOL_CALLS 64
#define AGENT_MAX_PEER_SESSIONS 16

struct peer_memory {
    char *peer;
    struct memory *mem;
    unsigned long last_used;
};

struct agent_core {
    const struct claw_config *cfg;
    const struct skills *skills;
    struct tool_registry *tools;
    struct tool_executor *executor;
    struct provider *provider;
    agent_exit_fn request_exit;
    void *exit_ud;
    char *system_prompt;
};

struct agent_session {
    struct agent_core *core;
    struct channel *ch;
    struct memory *base_mem;
    struct memory *mem;
    char *base_session_key;
    struct peer_memory peers[AGENT_MAX_PEER_SESSIONS];
    size_t peer_count;
    unsigned long peer_clock;
    enum agent_state state;
    unsigned long turn_id;
    int streamed_output;
    int exit_pending;
    cJSON *staged;
    int tool_rounds;
    int total_tool_calls;
    cJSON *pending_calls;
    int pending_index;
    char *current_call_id;
    unsigned long current_tool_job_id;
    struct turn_cb_ctx *pending_llm_ctx;
    char *active_peer;
};

struct turn_cb_ctx {
    struct agent_session *session;
    unsigned long turn_id;
};

static void cancel_pending_llm(struct agent_session *s) {
    if (s && s->pending_llm_ctx) {
        provider_cancel(s->core->provider, s->pending_llm_ctx);
        s->pending_llm_ctx = NULL;
    }
}

static char *trim_copy(const char *s) {
    if (!s) return NULL;
    while (*s && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) len--;
    char *out = (char *)malloc(len + 1);
    if (!out) return NULL;
    memcpy(out, s, len);
    out[len] = '\0';
    return out;
}

static void request_exit(struct agent_session *s) {
    if (s->core && s->core->request_exit) {
        s->core->request_exit(s->core->exit_ud);
    }
}

static void cancel_current_tool(struct agent_session *s);

static void clear_pending_tools(struct agent_session *s) {
    cancel_current_tool(s);
    if (s->pending_calls) {
        cJSON_Delete(s->pending_calls);
        s->pending_calls = NULL;
    }
    s->pending_index = 0;
    free(s->current_call_id);
    s->current_call_id = NULL;
}

static void session_reset_turn(struct agent_session *s) {
    cancel_pending_llm(s);
    if (s->streamed_output) {
        channel_send_end(s->ch);
        s->streamed_output = 0;
    }
    clear_pending_tools(s);
    if (s->staged) {
        cJSON_Delete(s->staged);
        s->staged = NULL;
    }
    free(s->active_peer);
    s->active_peer = NULL;
    s->tool_rounds = 0;
    s->total_tool_calls = 0;
    s->state = AGENT_IDLE;
}

static void session_finish_turn(struct agent_session *s) {
    session_reset_turn(s);
    if (s->exit_pending) {
        request_exit(s);
    } else {
        channel_prompt(s->ch);
    }
}

static void session_fail(struct agent_session *s, const char *msg) {
    char *safe = secret_redact_dup(s->core->cfg->api_key, msg ? msg : "request failed");
    channel_send(s->ch, safe ? safe : "request failed", 1);
    free(safe);
    session_finish_turn(s);
}

static int start_request(struct agent_session *s);
static void on_tool_done(void *ud, int is_error, const char *result);
static int select_peer_memory(struct agent_session *s, const char *peer);

static void cancel_current_tool(struct agent_session *s) {
    if (s && s->current_tool_job_id) {
        tool_executor_cancel(s->core->executor, s->current_tool_job_id);
        s->current_tool_job_id = 0;
    }
}

static int append_tool_result(struct agent_session *s, const char *result) {
    if (!s->staged) return -1;
    cJSON *tool = cJSON_CreateObject();
    if (!tool) return -1;
    cJSON_AddStringToObject(tool, "role", "tool");
    cJSON_AddStringToObject(tool, "tool_call_id", s->current_call_id ? s->current_call_id : "");
    cJSON_AddStringToObject(tool, "content", result ? result : "");
    cJSON_AddItemToArray(s->staged, tool);
    return 0;
}

static int dispatch_tool_call(struct agent_session *s, int index) {
    cJSON *call = cJSON_IsArray(s->pending_calls) ? cJSON_GetArrayItem(s->pending_calls, index) : NULL;
    if (!cJSON_IsObject(call)) return -1;
    cJSON *id = cJSON_GetObjectItemCaseSensitive(call, "id");
    char fallback[64];
    char *call_id = NULL;
    if (cJSON_IsString(id) && id->valuestring && id->valuestring[0]) {
        call_id = strdup(id->valuestring);
    } else {
        snprintf(fallback, sizeof(fallback), "call_%d", index + 1);
        call_id = strdup(fallback);
    }
    if (!call_id) return -1;

    cJSON *fn = cJSON_GetObjectItemCaseSensitive(call, "function");
    cJSON *name = fn ? cJSON_GetObjectItemCaseSensitive(fn, "name") : NULL;
    cJSON *args = fn ? cJSON_GetObjectItemCaseSensitive(fn, "arguments") : NULL;
    const char *name_str = cJSON_IsString(name) && name->valuestring ? name->valuestring : "";
    char *args_json = NULL;
    if (cJSON_IsString(args)) {
        args_json = strdup(args->valuestring ? args->valuestring : "");
    } else if (args) {
        args_json = cJSON_PrintUnformatted(args);
    } else {
        args_json = strdup("{}");
    }
    if (!args_json) args_json = strdup("{}");
    struct turn_cb_ctx *cb = (struct turn_cb_ctx *)malloc(sizeof(*cb));
    if (!args_json || !cb) {
        free(args_json);
        free(call_id);
        free(cb);
        return -1;
    }
    cb->session = s;
    cb->turn_id = s->turn_id;
    free(s->current_call_id);
    s->current_call_id = call_id;
    unsigned long job_id = 0;
    int rc = tool_executor_run_ex(s->core->executor, name_str, args_json, on_tool_done, cb, &job_id);
    free(args_json);
    if (rc != 0) {
        free(cb);
        return -1;
    }
    s->current_tool_job_id = job_id;
    return 0;
}

static void pump_tool_calls(struct agent_session *s) {
    if (!s || s->state != AGENT_WAIT_TOOL) return;
    for (;;) {
        if (!s->pending_calls || s->pending_index >= cJSON_GetArraySize(s->pending_calls)) {
            clear_pending_tools(s);
            start_request(s);
            return;
        }
        if (dispatch_tool_call(s, s->pending_index) == 0) return;
        if (append_tool_result(s, "{\"error\":\"tool failed to start\"}") != 0) {
            session_fail(s, "out of memory");
            return;
        }
        free(s->current_call_id);
        s->current_call_id = NULL;
        s->pending_index++;
    }
}

static void on_tool_done(void *ud, int is_error, const char *result) {
    (void)is_error;
    struct turn_cb_ctx *cb = (struct turn_cb_ctx *)ud;
    if (!cb) return;
    struct agent_session *s = cb->session;
    unsigned long turn_id = cb->turn_id;
    free(cb);
    if (!s || s->state != AGENT_WAIT_TOOL || s->turn_id != turn_id) return;
    s->current_tool_job_id = 0;
    if (append_tool_result(s, result) != 0) {
        session_fail(s, "internal error: no staged conversation");
        return;
    }
    free(s->current_call_id);
    s->current_call_id = NULL;
    s->pending_index++;
    pump_tool_calls(s);
}

static void handle_tool_calls(struct agent_session *s, cJSON *msg, cJSON *tool_calls) {
    int call_count = cJSON_GetArraySize(tool_calls);
    if (call_count > AGENT_MAX_TOOL_CALLS_PER_RESPONSE) {
        cJSON_Delete(msg);
        session_fail(s, "too many tool calls in one response");
        return;
    }
    if (s->total_tool_calls + call_count > AGENT_MAX_TOTAL_TOOL_CALLS) {
        cJSON_Delete(msg);
        session_fail(s, "too many tool calls in one turn");
        return;
    }
    s->tool_rounds++;
    if (s->tool_rounds > s->core->cfg->max_tool_iterations) {
        cJSON_Delete(msg);
        session_fail(s, "max tool iterations exceeded");
        return;
    }
    s->total_tool_calls += call_count;
    cJSON *copy = cJSON_Duplicate(msg, 1);
    cJSON *calls = cJSON_Duplicate(tool_calls, 1);
    cJSON_Delete(msg);
    if (!copy || !calls) {
        cJSON_Delete(copy);
        cJSON_Delete(calls);
        session_fail(s, "out of memory");
        return;
    }
    cJSON_AddItemToArray(s->staged, copy);
    clear_pending_tools(s);
    s->pending_calls = calls;
    s->pending_index = 0;
    s->state = AGENT_WAIT_TOOL;
    pump_tool_calls(s);
}

static void on_llm_delta(void *ud, const char *delta, size_t len) {
    struct turn_cb_ctx *cb = (struct turn_cb_ctx *)ud;
    if (!cb || !delta || len == 0) return;
    struct agent_session *s = cb->session;
    if (!s || s->state != AGENT_WAIT_LLM || s->turn_id != cb->turn_id) return;
    if (channel_send_delta(s->ch, delta, len) == 0) {
        s->streamed_output = 1;
    }
}

static void on_llm_result(void *ud, struct provider_result result) {
    struct turn_cb_ctx *cb = (struct turn_cb_ctx *)ud;
    if (!cb) {
        cJSON_Delete(result.message);
        free(result.error);
        return;
    }
    struct agent_session *s = cb->session;
    if (s && s->pending_llm_ctx == cb) s->pending_llm_ctx = NULL;
    unsigned long turn_id = cb->turn_id;
    free(cb);
    if (!s || s->state != AGENT_WAIT_LLM || s->turn_id != turn_id) {
        cJSON_Delete(result.message);
        free(result.error);
        return;
    }
    if (result.error) {
        session_fail(s, result.error);
        free(result.error);
        cJSON_Delete(result.message);
        return;
    }
    cJSON *msg = result.message;
    if (!msg) {
        session_fail(s, "missing assistant content");
        return;
    }
    cJSON *tool_calls = cJSON_GetObjectItemCaseSensitive(msg, "tool_calls");
    if (cJSON_IsArray(tool_calls) && cJSON_GetArraySize(tool_calls) > 0) {
        if (s->streamed_output) {
            channel_send_end(s->ch);
            s->streamed_output = 0;
        }
        handle_tool_calls(s, msg, tool_calls);
        return;
    }
    cJSON *content = cJSON_GetObjectItemCaseSensitive(msg, "content");
    if (!cJSON_IsString(content) || !content->valuestring || content->valuestring[0] == '\0') {
        cJSON_Delete(msg);
        session_fail(s, "missing assistant content");
        return;
    }
    char *reply = strdup(content->valuestring);
    if (!reply) {
        cJSON_Delete(msg);
        session_fail(s, "out of memory");
        return;
    }
    cJSON *copy = cJSON_Duplicate(msg, 1);
    cJSON_Delete(msg);
    if (!copy) {
        free(reply);
        session_fail(s, "out of memory");
        return;
    }
    cJSON_AddItemToArray(s->staged, copy);
    if (memory_append_turn(s->mem, s->staged) != 0) {
        free(reply);
        session_fail(s, "failed to save conversation history");
        return;
    }
    if (s->streamed_output) {
        channel_send_end(s->ch);
        s->streamed_output = 0;
    } else {
        channel_send(s->ch, reply, 0);
    }
    free(reply);
    session_finish_turn(s);
}

static int start_request(struct agent_session *s) {
    s->state = AGENT_WAIT_LLM;
    cJSON *messages = cJSON_CreateArray();
    if (!messages) {
        session_fail(s, "out of memory");
        return -1;
    }
    cJSON *sys = cJSON_CreateObject();
    if (!sys) {
        cJSON_Delete(messages);
        session_fail(s, "out of memory");
        return -1;
    }
    cJSON_AddStringToObject(sys, "role", "system");
    cJSON_AddStringToObject(sys, "content", s->core->system_prompt);
    cJSON_AddItemToArray(messages, sys);

    const cJSON *history = memory_history(s->mem);
    if (cJSON_IsArray(history)) {
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, history) {
            cJSON *dup = cJSON_Duplicate(item, 1);
            if (dup) cJSON_AddItemToArray(messages, dup);
        }
    }
    if (s->staged) {
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, s->staged) {
            cJSON *dup = cJSON_Duplicate(item, 1);
            if (dup) cJSON_AddItemToArray(messages, dup);
        }
    }
    struct turn_cb_ctx *cb = (struct turn_cb_ctx *)malloc(sizeof(*cb));
    if (!cb) {
        cJSON_Delete(messages);
        session_fail(s, "out of memory");
        return -1;
    }
    cb->session = s;
    cb->turn_id = s->turn_id;
    s->pending_llm_ctx = cb;
    s->streamed_output = 0;
    cJSON *tools_schema = tools_openai_schema(s->core->tools);
    const cJSON *tools_arg = (tools_schema && cJSON_GetArraySize(tools_schema) > 0) ? tools_schema : NULL;
    int rc;
    if (channel_supports_stream(s->ch)) {
        rc = provider_chat_stream_async(s->core->provider, messages, tools_arg,
                                        on_llm_delta, on_llm_result, cb);
    } else {
        rc = provider_chat_async(s->core->provider, messages, tools_arg, on_llm_result, cb);
    }
    cJSON_Delete(tools_schema);
    cJSON_Delete(messages);
    if (rc != 0) {
        if (s->pending_llm_ctx == cb) s->pending_llm_ctx = NULL;
        free(cb);
        session_fail(s, "failed to send request");
    }
    return rc;
}

static void start_task(struct agent_session *s, const char *msg, const char *peer) {
    s->turn_id++;
    s->state = AGENT_WAIT_LLM;
    s->tool_rounds = 0;
    s->total_tool_calls = 0;
    free(s->active_peer);
    s->active_peer = (peer && peer[0]) ? strdup(peer) : NULL;
    clear_pending_tools(s);
    channel_bind_turn(s->ch);
    s->staged = cJSON_CreateArray();
    if (!s->staged) {
        s->state = AGENT_IDLE;
        channel_send(s->ch, "out of memory", 1);
        channel_prompt(s->ch);
        return;
    }
    cJSON *user = cJSON_CreateObject();
    if (!user) {
        session_fail(s, "out of memory");
        return;
    }
    cJSON_AddStringToObject(user, "role", "user");
    cJSON_AddStringToObject(user, "content", msg);
    cJSON_AddItemToArray(s->staged, user);
    start_request(s);
}

static int is_tui_channel(const struct channel *ch) {
    return ch && ch->ops && ch->ops->name && strcmp(ch->ops->name, "tui") == 0;
}

static void handle_command(struct agent_session *s, struct channel *ch, char *msg) {
    if (strcmp(msg, "/help") == 0) {
        if (is_tui_channel(ch)) {
            channel_send(ch,
                "Commands:\n"
                "  /help - show this help\n"
                "  /skills - list available skills\n"
                "  /tools - list available tools\n"
                "  /stop - stop the current running task\n"
                "  /clear - clear conversation history\n"
                "  /exit - exit iot-claw",
                0);
        } else {
            channel_send(ch,
                "Commands:\n"
                "  /help - show this help\n"
                "  /skills - list available skills\n"
                "  /tools - list available tools\n"
                "  /stop - stop the current running task\n"
                "  /clear - clear conversation history",
                0);
        }
        channel_prompt(ch);
    } else if (strcmp(msg, "/skills") == 0) {
        char *text = skills_format_list(s->core->skills);
        channel_send(ch, text ? text : "failed to list skills", text ? 0 : 1);
        free(text);
        channel_prompt(ch);
    } else if (strcmp(msg, "/tools") == 0) {
        char *text = tools_format_list(s->core->tools);
        channel_send(ch, text ? text : "failed to list tools", text ? 0 : 1);
        free(text);
        channel_prompt(ch);
    } else if (strcmp(msg, "/stop") == 0) {
        channel_send(ch, "no active task", 0);
        channel_prompt(ch);
    } else if (strcmp(msg, "/clear") == 0) {
        const char *peer = s->ch ? s->ch->inbound_peer : NULL;
        if (select_peer_memory(s, peer) != 0) {
            channel_send(ch, "failed to open peer session history", 1);
            channel_prompt(ch);
            return;
        }
        if (memory_clear(s->mem) == 0) {
            channel_send(ch, "history cleared", 0);
        } else {
            channel_send(ch, "failed to clear history", 1);
        }
        channel_prompt(ch);
    } else if (is_tui_channel(ch) && strcmp(msg, "/exit") == 0) {
        channel_stop(ch);
        request_exit(s);
    } else {
        char buf[512];
        snprintf(buf, sizeof(buf), "unknown command: %s (try /help)", msg);
        channel_send(ch, buf, 1);
        channel_prompt(ch);
    }
}

static int select_peer_memory(struct agent_session *s, const char *peer) {
    if (!s) return -1;
    if (!peer || !peer[0]) {
        s->mem = s->base_mem;
        return 0;
    }
    for (size_t i = 0; i < s->peer_count; i++) {
        if (strcmp(s->peers[i].peer, peer) == 0) {
            s->mem = s->peers[i].mem;
            s->peers[i].last_used = ++s->peer_clock;
            return 0;
        }
    }
    size_t slot = s->peer_count;
    if (slot >= AGENT_MAX_PEER_SESSIONS) {
        slot = 0;
        for (size_t i = 1; i < s->peer_count; i++) {
            if (s->peers[i].last_used < s->peers[slot].last_used) slot = i;
        }
    }
    char key[512];
    snprintf(key, sizeof(key), "%s_%s", s->base_session_key ? s->base_session_key : "session", peer);
    struct memory *mem = memory_create(s->core->cfg->sessions_dir, key,
                                       s->core->cfg->max_history_messages);
    if (!mem) return -1;
    char *peer_copy = strdup(peer);
    if (!peer_copy) {
        memory_destroy(mem);
        return -1;
    }
    if (slot == s->peer_count) {
        s->peer_count++;
    } else {
        free(s->peers[slot].peer);
        memory_destroy(s->peers[slot].mem);
    }
    s->peers[slot].peer = peer_copy;
    s->peers[slot].mem = mem;
    s->peers[slot].last_used = ++s->peer_clock;
    s->mem = mem;
    return 0;
}

static void agent_handle_message(struct channel *ch, const char *text, void *ud) {
    (void)ch;
    struct agent_session *s = (struct agent_session *)ud;
    if (!s) return;
    char *msg = trim_copy(text);
    if (!msg) return;
    if (msg[0] == '\0') {
        free(msg);
        return;
    }
    if (strlen(msg) > AGENT_MAX_INPUT_BYTES) {
        channel_send(s->ch, "input too long", 1);
        channel_prompt(s->ch);
        free(msg);
        return;
    }
    if (s->state != AGENT_IDLE) {
        if (strcmp(msg, "/stop") == 0) {
            const char *peer = s->ch ? s->ch->inbound_peer : NULL;
            int same_peer = (!s->active_peer && (!peer || !peer[0])) ||
                            (s->active_peer && peer && strcmp(s->active_peer, peer) == 0);
            if (same_peer) {
                s->turn_id++;
                channel_send(s->ch, "stopped", 0);
                session_finish_turn(s);
            } else {
                channel_send(s->ch, "busy: current task is still running", 1);
                channel_prompt(s->ch);
            }
        } else if (is_tui_channel(s->ch) && strcmp(msg, "/exit") == 0) {
            s->turn_id++;
            session_reset_turn(s);
            channel_stop(s->ch);
            request_exit(s);
        } else {
            channel_send(s->ch, "busy: current task is still running", 1);
            channel_prompt(s->ch);
        }
        free(msg);
        return;
    }
    if (msg[0] == '/') {
        handle_command(s, s->ch, msg);
        free(msg);
        return;
    }
    const char *peer = s->ch ? s->ch->inbound_peer : NULL;
    if (select_peer_memory(s, peer) != 0) {
        channel_send(s->ch, "failed to open peer session history", 1);
        channel_prompt(s->ch);
        free(msg);
        return;
    }
    start_task(s, msg, peer);
    free(msg);
}

static void agent_handle_eof(struct channel *ch, void *ud) {
    (void)ch;
    struct agent_session *s = (struct agent_session *)ud;
    if (!s) return;
    if (s->state != AGENT_IDLE) {
        s->exit_pending = 1;
    } else {
        request_exit(s);
    }
}

struct agent_core *agent_core_create(const struct agent_deps *deps) {
    if (!deps || !deps->cfg || !deps->provider) return NULL;
    struct agent_core *core = (struct agent_core *)calloc(1, sizeof(*core));
    if (!core) return NULL;
    core->cfg = deps->cfg;
    core->skills = deps->skills;
    core->tools = deps->tools;
    core->executor = deps->executor;
    core->provider = deps->provider;
    core->request_exit = deps->request_exit;
    core->exit_ud = deps->exit_ud;

    char *skills_prompt = skills_build_prompt(deps->skills);
    size_t base_len = strlen(BASE_SYSTEM_PROMPT);
    size_t sk_len = skills_prompt ? strlen(skills_prompt) : 0;
    size_t total = base_len + (sk_len ? sk_len + 2 : 0) + 1;
    core->system_prompt = (char *)malloc(total);
    if (!core->system_prompt) {
        free(skills_prompt);
        free(core);
        return NULL;
    }
    memcpy(core->system_prompt, BASE_SYSTEM_PROMPT, base_len);
    if (sk_len > 0) {
        memcpy(core->system_prompt + base_len, "\n\n", 2);
        memcpy(core->system_prompt + base_len + 2, skills_prompt, sk_len);
    }
    core->system_prompt[total - 1] = '\0';
    free(skills_prompt);
    return core;
}

void agent_core_destroy(struct agent_core *core) {
    if (!core) return;
    free(core->system_prompt);
    free(core);
}

struct agent_session *agent_session_create(struct agent_core *core, struct channel *ch,
                                           struct memory *mem, const char *session_key) {
    if (!core || !ch || !mem) return NULL;
    struct agent_session *s = (struct agent_session *)calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->core = core;
    s->ch = ch;
    s->base_mem = mem;
    s->mem = mem;
    s->base_session_key = strdup(session_key && session_key[0] ? session_key : "session");
    if (!s->base_session_key) {
        free(s);
        return NULL;
    }
    s->state = AGENT_IDLE;

    struct channel_callbacks cb;
    cb.on_message = agent_handle_message;
    cb.on_eof = agent_handle_eof;
    cb.ud = s;
    channel_set_callbacks(ch, cb);
    return s;
}

void agent_session_cancel(struct agent_session *s) {
    if (!s) return;
    s->turn_id++;
    cancel_pending_llm(s);
    s->streamed_output = 0;
    clear_pending_tools(s);
    if (s->staged) {
        cJSON_Delete(s->staged);
        s->staged = NULL;
    }
    free(s->active_peer);
    s->active_peer = NULL;
    s->tool_rounds = 0;
    s->total_tool_calls = 0;
    s->exit_pending = 0;
    s->state = AGENT_IDLE;
}

void agent_session_destroy(struct agent_session *s) {
    if (!s) return;
    if (s->staged) cJSON_Delete(s->staged);
    clear_pending_tools(s);
    free(s->active_peer);
    for (size_t i = 0; i < s->peer_count; i++) {
        free(s->peers[i].peer);
        memory_destroy(s->peers[i].mem);
    }
    free(s->base_session_key);
    free(s);
}

enum agent_state agent_session_state(const struct agent_session *s) {
    return s ? s->state : AGENT_IDLE;
}

int agent_session_busy(const struct agent_session *s) {
    return s ? (s->state != AGENT_IDLE) : 0;
}
