#include "agent.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "secret.h"
#include "utils/fs_util.h"
#include "utils/json_size.h"
#include "utils/mongoose.h"

#define BASE_SYSTEM_PROMPT \
    "You are iot-claw, a concise and helpful IoT assistant. Use tools when needed and follow skill instructions."
#define COMPACT_SYSTEM_PROMPT \
    "Summarize the following earlier conversation turns concisely in the same language. " \
    "Preserve key facts, user preferences, decisions, file paths, tool outputs, and unresolved tasks. " \
    "Output only the summary text."
#define AGENT_PROMPT_MAX_BYTES (64L * 1024L)
#define AGENT_MEMORY_MAX_BYTES (2L * 1024L)
#define AGENT_COMPACT_INPUT_MAX_BYTES (32 * 1024)
#define AGENT_MAX_INPUT_BYTES (32 * 1024)
#define AGENT_MAX_TOOL_RESULT_BYTES (16 * 1024)
#define AGENT_MAX_TOOL_ARGS_BYTES (256 * 1024)
#define AGENT_MAX_STAGED_BYTES (8 * 1024 * 1024)
#define AGENT_MAX_TOOL_CALLS_PER_RESPONSE 16
#define AGENT_MAX_TOTAL_TOOL_CALLS 512
#define AGENT_MAX_PEER_SESSIONS 16

struct peer_memory {
    char *peer;
    struct memory *mem;
    unsigned long last_used;
};

struct prompt_file_stamp {
    int exists;
    time_t mtime_sec;
    long mtime_nsec;
    off_t size;
    ino_t ino;
};

#define PROMPT_FILE_COUNT 6

struct agent_core {
    const struct claw_config *cfg;
    const struct skills *skills;
    struct tool_registry *tools;
    struct cron_store *cron;
    struct tool_executor *executor;
    struct provider *provider;
    agent_exit_fn request_exit;
    void *exit_ud;
    char *system_prompt;
    int prompt_dirty;
    struct prompt_file_stamp prompt_stamps[PROMPT_FILE_COUNT];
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
    size_t staged_bytes;
    int tool_rounds;
    int total_tool_calls;
    cJSON *pending_calls;
    int pending_index;
    char *current_call_id;
    unsigned long current_tool_job_id;
    struct turn_cb_ctx *pending_llm_ctx;
    struct turn_cb_ctx *pending_tool_ctx;
    char *active_peer;
    int compact_split_idx;
    int manual_compact;
    int emergency_retried;
    int is_cron_turn;
    char pending_cron_id[sizeof(((struct cron_due_job *)0)->id)];
};

struct turn_cb_ctx {
    struct agent_session *session;
    unsigned long turn_id;
};

static void cancel_pending_llm(struct agent_session *s) {
    if (s && s->pending_llm_ctx) {
        struct turn_cb_ctx *cb = s->pending_llm_ctx;
        cb->session = NULL;
        s->pending_llm_ctx = NULL;
        provider_cancel(s->core->provider, cb);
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
    channel_unbind_turn(s->ch);
    clear_pending_tools(s);
    if (s->staged) {
        cJSON_Delete(s->staged);
        s->staged = NULL;
    }
    s->staged_bytes = 0;
    free(s->active_peer);
    s->active_peer = NULL;
    s->compact_split_idx = 0;
    s->manual_compact = 0;
    s->emergency_retried = 0;
    s->is_cron_turn = 0;
    s->pending_cron_id[0] = '\0';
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
    if (!s) return;
    if (s->pending_tool_ctx) {
        s->pending_tool_ctx->session = NULL;
        s->pending_tool_ctx = NULL;
    }
    if (s->current_tool_job_id) {
        tool_executor_cancel(s->core->executor, s->current_tool_job_id);
        s->current_tool_job_id = 0;
    }
}

static int is_context_overflow_error(const char *err) {
    if (!err || !err[0]) return 0;
    static const char *const needles[] = {
        "context_length", "maximum context", "too many tokens",
        "token limit", "context window", "prompt is too long", NULL
    };
    for (size_t k = 0; needles[k]; k++) {
        const char *needle = needles[k];
        size_t nlen = strlen(needle);
        for (const char *p = err; *p; p++) {
            size_t i = 0;
            while (i < nlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
                i++;
            }
            if (i == nlen) return 1;
        }
    }
    return 0;
}

static int append_tool_result(struct agent_session *s, const char *result) {
    if (!s->staged) return -1;
    cJSON *tool = cJSON_CreateObject();
    if (!tool) return -1;
    cJSON_AddStringToObject(tool, "role", "tool");
    cJSON_AddStringToObject(tool, "tool_call_id", s->current_call_id ? s->current_call_id : "");
    const char *text = result ? result : "";
    size_t len = strlen(text);
    if (len > AGENT_MAX_TOOL_RESULT_BYTES) {
        static const char suffix[] = "\n...[truncated]";
        size_t cut = AGENT_MAX_TOOL_RESULT_BYTES;
        if (cut > 0 && (((unsigned char)text[cut]) & 0xC0) == 0x80) {
            while (cut > 0 && (((unsigned char)text[cut - 1]) & 0xC0) == 0x80) cut--;
            if (cut > 0) cut--;
        }
        char *clipped = (char *)malloc(cut + sizeof(suffix));
        if (!clipped) {
            cJSON_Delete(tool);
            return -1;
        }
        memcpy(clipped, text, cut);
        memcpy(clipped + cut, suffix, sizeof(suffix));
        cJSON_AddStringToObject(tool, "content", clipped);
        free(clipped);
    } else {
        cJSON_AddStringToObject(tool, "content", text);
    }
    size_t sz = json_measure_bounded(tool, AGENT_MAX_STAGED_BYTES, 0);
    if (sz > AGENT_MAX_STAGED_BYTES || s->staged_bytes > AGENT_MAX_STAGED_BYTES - sz) {
        cJSON_Delete(tool);
        return -2;
    }
    cJSON_AddItemToArray(s->staged, tool);
    s->staged_bytes += sz;
    return 0;
}

static const char *session_ch_name(const struct agent_session *s) {
    return (s && s->ch && s->ch->ops && s->ch->ops->name) ? s->ch->ops->name : "?";
}

static int cron_copy_arg_field(const cJSON *in, cJSON *out, const char *key) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(in, key);
    if (!item) return 0;
    cJSON *copy = cJSON_Duplicate(item, 1);
    if (!copy) return -1;
    if (!cJSON_AddItemToObject(out, key, copy)) {
        cJSON_Delete(copy);
        return -1;
    }
    return 0;
}

/* Rebuild cron args from scratch so duplicate JSON keys cannot bypass scope forcing. */
static char *rewrite_cron_scope_args(const struct agent_session *s, const char *args_json) {
    cJSON *in = cJSON_Parse(args_json);
    if (!cJSON_IsObject(in) || !s->ch || !s->ch->scope[0]) {
        cJSON_Delete(in);
        return NULL;
    }
    cJSON *out = cJSON_CreateObject();
    if (!out) {
        cJSON_Delete(in);
        return NULL;
    }
    static const char *const fields[] = {
        "action", "id", "name", "prompt", "at_sec", "every_sec", "cron_expr", NULL
    };
    for (size_t i = 0; fields[i]; i++) {
        if (cron_copy_arg_field(in, out, fields[i]) != 0) {
            cJSON_Delete(out);
            cJSON_Delete(in);
            return NULL;
        }
    }
    cJSON_Delete(in);
    if (!cJSON_AddStringToObject(out, "channel", s->ch->scope)) {
        cJSON_Delete(out);
        return NULL;
    }
    if (s->active_peer && s->active_peer[0] &&
        !cJSON_AddStringToObject(out, "peer", s->active_peer)) {
        cJSON_Delete(out);
        return NULL;
    }
    char *updated = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    return updated;
}

enum { TOOL_INVALID_ARGS = -2 };

static int dispatch_tool_call(struct agent_session *s, int index) {
    cJSON *call = cJSON_IsArray(s->pending_calls) ? cJSON_GetArrayItem(s->pending_calls, index) : NULL;
    if (!cJSON_IsObject(call)) return -1;
    cJSON *id = cJSON_GetObjectItemCaseSensitive(call, "id");
    char fallback[64];
    char *new_call_id = NULL;
    if (cJSON_IsString(id) && id->valuestring && id->valuestring[0]) {
        new_call_id = strdup(id->valuestring);
    } else {
        snprintf(fallback, sizeof(fallback), "call_%d", index + 1);
        new_call_id = strdup(fallback);
    }
    if (!new_call_id) return -1;
    free(s->current_call_id);
    s->current_call_id = new_call_id;
    new_call_id = NULL;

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
    if (args_json && strcmp(name_str, "cron") == 0) {
        char *rewritten = rewrite_cron_scope_args(s, args_json);
        if (!rewritten) {
            free(args_json);
            return TOOL_INVALID_ARGS;
        }
        free(args_json);
        args_json = rewritten;
    }
    struct turn_cb_ctx *cb = (struct turn_cb_ctx *)malloc(sizeof(*cb));
    if (!args_json || !cb) {
        free(args_json);
        free(cb);
        return -1;
    }
    cb->session = s;
    cb->turn_id = s->turn_id;
    MG_INFO(("agent: tool start ch=%s name=%s", session_ch_name(s), name_str));
    unsigned long job_id = 0;
    int rc = tool_executor_run_channel(s->core->executor, session_ch_name(s), name_str,
                                       args_json, on_tool_done, cb, &job_id);
    free(args_json);
    if (rc != 0) {
        free(cb);
        return -1;
    }
    s->pending_tool_ctx = cb;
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
        int rc = dispatch_tool_call(s, s->pending_index);
        if (rc == 0) return;
        int arc = append_tool_result(s, rc == TOOL_INVALID_ARGS
            ? "{\"error\":\"invalid tool arguments JSON\"}"
            : "{\"error\":\"tool failed to start\"}");
        if (arc != 0) {
            session_fail(s, arc == -2 ? "staged conversation exceeds size limit" : "out of memory");
            return;
        }
        free(s->current_call_id);
        s->current_call_id = NULL;
        s->pending_index++;
    }
}

static void on_tool_done(void *ud, int is_error, const char *result) {
    struct turn_cb_ctx *cb = (struct turn_cb_ctx *)ud;
    if (!cb) return;
    struct agent_session *s = cb->session;
    unsigned long turn_id = cb->turn_id;
    if (s && s->pending_tool_ctx == cb) s->pending_tool_ctx = NULL;
    free(cb);
    if (!s || s->state != AGENT_WAIT_TOOL || s->turn_id != turn_id) return;
    s->current_tool_job_id = 0;
    MG_INFO(("agent: tool done ch=%s is_error=%d result_len=%zu",
             session_ch_name(s), is_error, result ? strlen(result) : 0));
    int arc = append_tool_result(s, result);
    if (arc != 0) {
        session_fail(s, arc == -2 ? "staged conversation exceeds size limit"
                                  : "internal error: no staged conversation");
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
    const cJSON *tc = NULL;
    cJSON_ArrayForEach(tc, tool_calls) {
        if (!cJSON_IsObject(tc)) continue;
        const cJSON *fn = cJSON_GetObjectItemCaseSensitive(tc, "function");
        const cJSON *args = fn ? cJSON_GetObjectItemCaseSensitive(fn, "arguments") : NULL;
        if (!args) continue;
        size_t alen;
        if (cJSON_IsString(args)) {
            alen = args->valuestring
                       ? json_escaped_len_bounded(args->valuestring, AGENT_MAX_TOOL_ARGS_BYTES)
                       : 0;
        } else {
            alen = json_measure_bounded(args, AGENT_MAX_TOOL_ARGS_BYTES, 0);
        }
        if (alen > AGENT_MAX_TOOL_ARGS_BYTES) {
            cJSON_Delete(msg);
            session_fail(s, "tool call arguments too large");
            return;
        }
    }
    size_t msg_size = json_measure_bounded(msg, AGENT_MAX_STAGED_BYTES, 0);
    if (msg_size > AGENT_MAX_STAGED_BYTES ||
        s->staged_bytes > AGENT_MAX_STAGED_BYTES - msg_size) {
        cJSON_Delete(msg);
        session_fail(s, "staged conversation exceeds size limit");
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
    s->staged_bytes += msg_size;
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
        if (!s->emergency_retried && !s->streamed_output &&
            is_context_overflow_error(result.error) &&
            memory_emergency_drop(s->mem) > 0) {
            s->emergency_retried = 1;
            MG_INFO(("agent: context overflow, dropped older history and retrying ch=%s peer=%s",
                     session_ch_name(s), s->active_peer ? s->active_peer : "-"));
            free(result.error);
            cJSON_Delete(result.message);
            start_request(s);
            return;
        }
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
        MG_DEBUG(("agent: llm tool_calls ch=%s count=%d",
                  session_ch_name(s), cJSON_GetArraySize(tool_calls)));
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
    size_t msg_size = json_measure_bounded(msg, AGENT_MAX_STAGED_BYTES, 0);
    if (msg_size > AGENT_MAX_STAGED_BYTES ||
        s->staged_bytes > AGENT_MAX_STAGED_BYTES - msg_size) {
        cJSON_Delete(msg);
        session_fail(s, "staged conversation exceeds size limit");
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
    s->staged_bytes += msg_size;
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
    MG_INFO(("agent: turn done ch=%s peer=%s rounds=%d reply_len=%zu",
             session_ch_name(s), s->active_peer ? s->active_peer : "-",
             s->tool_rounds, strlen(reply)));
    free(reply);
    session_finish_turn(s);
}

static int refresh_system_prompt(struct agent_core *core);

static int start_request(struct agent_session *s) {
    if (!config_has_enabled_model(s->core->cfg)) {
        session_fail(s, "no usable model enabled");
        return -1;
    }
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
    if ((s->tool_rounds == 0 || s->core->prompt_dirty || !s->core->system_prompt) &&
        refresh_system_prompt(s->core) != 0) {
        cJSON_Delete(sys);
        cJSON_Delete(messages);
        session_fail(s, "failed to rebuild system prompt");
        return -1;
    }
    if (!cJSON_AddStringToObject(sys, "role", "system") ||
        !cJSON_AddStringToObject(sys, "content", s->core->system_prompt)) {
        cJSON_Delete(sys);
        cJSON_Delete(messages);
        session_fail(s, "out of memory");
        return -1;
    }
    cJSON_AddItemToArray(messages, sys);

    const cJSON *history = memory_history(s->mem);
    if (cJSON_IsArray(history)) {
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, history) {
            cJSON *dup = cJSON_Duplicate(item, 1);
            if (!dup) {
                cJSON_Delete(messages);
                session_fail(s, "out of memory");
                return -1;
            }
            cJSON_AddItemToArray(messages, dup);
        }
    }
    if (s->staged) {
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, s->staged) {
            cJSON *dup = cJSON_Duplicate(item, 1);
            if (!dup) {
                cJSON_Delete(messages);
                session_fail(s, "out of memory");
                return -1;
            }
            cJSON_AddItemToArray(messages, dup);
        }
    }
    MG_DEBUG(("agent: llm request ch=%s peer=%s round=%d msgs=%d",
              session_ch_name(s), s->active_peer ? s->active_peer : "-",
              s->tool_rounds, cJSON_GetArraySize(messages)));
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
    cJSON *tools_schema = tools_openai_schema_for_channel(s->core->tools,
                                           &s->core->cfg->security, session_ch_name(s));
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
    } else if (s->pending_cron_id[0]) {
        /* An automatic summary can precede the first actual request. Only
         * advance the schedule here, once, never for a summary or tool round. */
        if (cron_store_mark_dispatched(s->core->cron, s->pending_cron_id, time(NULL)) != 0)
            MG_ERROR(("cron: failed to persist dispatched job %s", s->pending_cron_id));
        s->pending_cron_id[0] = '\0';
    }
    return rc;
}

static void on_compact_result(void *ud, struct provider_result result) {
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
    if (!s || s->state != AGENT_COMPACTING || s->turn_id != turn_id) {
        cJSON_Delete(result.message);
        free(result.error);
        return;
    }

    int split_idx = s->compact_split_idx;
    int manual = s->manual_compact;
    s->compact_split_idx = 0;
    s->manual_compact = 0;
    int applied = 0;
    if (!result.error && result.message) {
        cJSON *content = cJSON_GetObjectItemCaseSensitive(result.message, "content");
        if (cJSON_IsString(content) && content->valuestring && content->valuestring[0]) {
            char *summary = trim_copy(content->valuestring);
            if (summary && summary[0]) {
                if (memory_apply_compaction(s->mem, split_idx, summary,
                                            s->core->cfg->max_history_bytes / 4) == 0) {
                    applied = 1;
                }
            }
            free(summary);
        }
    } else if (result.error && !manual) {
        char *safe = secret_redact_dup(s->core->cfg->api_key, result.error);
        fprintf(stderr, "agent: history compaction failed, falling back to sliding window: %s\n",
                safe ? safe : "error");
        free(safe);
    }
    if (manual) {
        MG_INFO(("agent: compact done ch=%s peer=%s applied=%d manual=1",
                 session_ch_name(s), s->active_peer ? s->active_peer : "-", applied));
        cJSON_Delete(result.message);
        if (applied) {
            free(result.error);
            channel_send(s->ch, "history compacted", 0);
            session_finish_turn(s);
        } else {
            session_fail(s, result.error ? result.error : "failed to compact history");
            free(result.error);
        }
        return;
    }
    MG_INFO(("agent: compact done ch=%s peer=%s applied=%d manual=0",
             session_ch_name(s), s->active_peer ? s->active_peer : "-", applied));
    cJSON_Delete(result.message);
    free(result.error);
    if (s->pending_cron_id[0] && !channel_is_running(s->ch)) {
        session_finish_turn(s);
        return;
    }
    start_request(s);
}

static int start_compaction(struct agent_session *s, int split_idx) {
    if (!config_has_enabled_model(s->core->cfg)) return -1;
    char *transcript = memory_format_prefix(s->mem, split_idx, AGENT_COMPACT_INPUT_MAX_BYTES);
    if (!transcript || !transcript[0]) {
        free(transcript);
        return -1;
    }
    cJSON *messages = cJSON_CreateArray();
    cJSON *sys = cJSON_CreateObject();
    cJSON *usr = cJSON_CreateObject();
    struct turn_cb_ctx *cb = (struct turn_cb_ctx *)malloc(sizeof(*cb));
    if (!messages || !sys || !usr || !cb) {
        free(transcript);
        cJSON_Delete(messages);
        cJSON_Delete(sys);
        cJSON_Delete(usr);
        free(cb);
        return -1;
    }
    cJSON_AddStringToObject(sys, "role", "system");
    cJSON_AddStringToObject(sys, "content", COMPACT_SYSTEM_PROMPT);
    cJSON_AddItemToArray(messages, sys);
    cJSON_AddStringToObject(usr, "role", "user");
    cJSON_AddStringToObject(usr, "content", transcript);
    cJSON_AddItemToArray(messages, usr);
    free(transcript);

    s->state = AGENT_COMPACTING;
    s->compact_split_idx = split_idx;
    MG_INFO(("agent: compact start ch=%s peer=%s split=%d",
             session_ch_name(s), s->active_peer ? s->active_peer : "-", split_idx));
    cb->session = s;
    cb->turn_id = s->turn_id;
    s->pending_llm_ctx = cb;
    int rc = provider_chat_async(s->core->provider, messages, NULL, on_compact_result, cb);
    cJSON_Delete(messages);
    if (rc != 0) {
        if (s->pending_llm_ctx == cb) s->pending_llm_ctx = NULL;
        free(cb);
        s->compact_split_idx = 0;
        return -1;
    }
    return 0;
}

static int start_task(struct agent_session *s, const char *msg, const char *peer) {
    s->turn_id++;
    s->state = AGENT_WAIT_LLM;
    s->tool_rounds = 0;
    s->total_tool_calls = 0;
    free(s->active_peer);
    s->active_peer = (peer && peer[0]) ? strdup(peer) : NULL;
    MG_INFO(("agent: turn start ch=%s peer=%s len=%zu",
             session_ch_name(s), s->active_peer ? s->active_peer : "-", strlen(msg)));
    clear_pending_tools(s);
    channel_bind_turn(s->ch);
    s->staged = cJSON_CreateArray();
    s->staged_bytes = 0;
    if (!s->staged || (peer && peer[0] && !s->active_peer)) {
        session_fail(s, "out of memory");
        return -1;
    }
    cJSON *user = cJSON_CreateObject();
    if (!user || !cJSON_AddStringToObject(user, "role", "user") ||
        !cJSON_AddStringToObject(user, "content", msg)) {
        cJSON_Delete(user);
        session_fail(s, "out of memory");
        return -1;
    }
    size_t user_size = json_measure_bounded(user, AGENT_MAX_STAGED_BYTES, 0);
    if (user_size > AGENT_MAX_STAGED_BYTES) {
        cJSON_Delete(user);
        session_fail(s, "input exceeds size limit");
        return -1;
    }
    cJSON_AddItemToArray(s->staged, user);
    s->staged_bytes += user_size;
    int split_idx = 0;
    if (memory_compaction_split(s->mem, s->core->cfg->max_history_bytes, &split_idx) &&
        start_compaction(s, split_idx) == 0) {
        return 0;
    }
    return start_request(s);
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
                "  /cron [clear] - list or clear scheduled cron jobs\n"
                "  /stop - stop the current running task\n"
                "  /compact - compact conversation history into a summary\n"
                "  /clear - clear conversation history\n"
                "  /exit - exit iot-claw",
                0);
        } else {
            channel_send(ch,
                "Commands:\n"
                "  /help - show this help\n"
                "  /skills - list available skills\n"
                "  /tools - list available tools\n"
                "  /cron [clear] - list or clear scheduled cron jobs\n"
                "  /stop - stop the current running task\n"
                "  /compact - compact conversation history into a summary\n"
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
        char *text = tools_format_list_for_channel(s->core->tools,
                                           &s->core->cfg->security, session_ch_name(s));
        channel_send(ch, text ? text : "failed to list tools", text ? 0 : 1);
        free(text);
        channel_prompt(ch);
    } else if ((!strcmp(msg, "/cron") || !strcmp(msg, "/cron list") || !strcmp(msg, "/cron clear")) &&
               !config_tool_allowed(&s->core->cfg->security, session_ch_name(s), "cron")) {
        channel_send(ch, "cron denied for channel role", 1);
        channel_prompt(ch);
    } else if (strcmp(msg, "/cron") == 0 || strcmp(msg, "/cron list") == 0) {
        const char *peer = s->ch ? s->ch->inbound_peer : NULL;
        char *text = cron_store_format_list(s->core->cron, s->ch->scope, peer);
        channel_send(ch, text ? text : "failed to list cron jobs: check cron/jobs.json", text ? 0 : 1);
        free(text);
        channel_prompt(ch);
    } else if (strcmp(msg, "/cron clear") == 0) {
        const char *peer = s->ch ? s->ch->inbound_peer : NULL;
        if (s->core->cron && cron_store_clear(s->core->cron, s->ch->scope, peer) == 0) {
            channel_send(ch, "cron jobs cleared", 0);
        } else {
            channel_send(ch, "failed to clear cron jobs: check cron/jobs.json", 1);
        }
        channel_prompt(ch);
    } else if (strcmp(msg, "/stop") == 0) {
        channel_send(ch, "no active task", 0);
        channel_prompt(ch);
    } else if (strcmp(msg, "/compact") == 0) {
        const char *peer = s->ch ? s->ch->inbound_peer : NULL;
        if (select_peer_memory(s, peer) != 0) {
            channel_send(ch, "failed to open peer session history", 1);
            channel_prompt(ch);
            return;
        }
        size_t count = memory_history_count(s->mem);
        if (count < 2) {
            channel_send(ch, "nothing to compact", 0);
            channel_prompt(ch);
            return;
        }
        s->turn_id++;
        s->manual_compact = 1;
        free(s->active_peer);
        s->active_peer = (peer && peer[0]) ? strdup(peer) : NULL;
        channel_bind_turn(s->ch);
        if (start_compaction(s, (int)count) != 0) {
            s->manual_compact = 0;
            session_fail(s, "failed to compact history");
        }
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
    char peer_hash[65];
    if (fs_sha256_hex(peer, peer_hash, sizeof(peer_hash)) != 0) return -1;
    int n = snprintf(key, sizeof(key), "%s-%s", s->base_session_key, peer_hash);
    if (n < 0 || (size_t)n >= sizeof(key)) return -1;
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

static int contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return 0;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return 1;
    }
    return 0;
}

static int prompt_guard_blocked(const struct claw_config *cfg, const char *msg) {
    if (!cfg || !msg || cfg->security.prompt_guard_count == 0) return 0;
    for (size_t i = 0; i < cfg->security.prompt_guard_count; i++) {
        if (cfg->security.prompt_guard[i][0] &&
            contains_ci(msg, cfg->security.prompt_guard[i])) {
            return 1;
        }
    }
    return 0;
}

static void agent_handle_message(struct channel *ch, const char *text, void *ud) {
    (void)ch;
    struct agent_session *s = (struct agent_session *)ud;
    if (!s) return;
    char *msg = trim_copy(text);
    if (!msg) return;
    if (msg[0] == '\0') {
        channel_prompt(s->ch);
        free(msg);
        return;
    }
    if (strlen(msg) > AGENT_MAX_INPUT_BYTES) {
        channel_send(s->ch, "input too long", 1);
        channel_prompt(s->ch);
        free(msg);
        return;
    }
    if (s->state != AGENT_IDLE && s->is_cron_turn && strcmp(msg, "/stop") != 0) {
        MG_INFO(("agent: preempting cron turn for user input ch=%s", session_ch_name(s)));
        s->turn_id++;
        session_reset_turn(s);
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
    if (prompt_guard_blocked(s->core->cfg, msg)) {
        MG_INFO(("agent: blocked message by prompt_guard ch=%s", session_ch_name(s)));
        channel_send(s->ch, "request blocked by prompt guard policy", 1);
        channel_prompt(s->ch);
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

static const char *const PROMPT_RELPATHS[PROMPT_FILE_COUNT - 1] = {
    "AGENT.md",
    "SOUL.md",
    "USER.md",
    "memory/MEMORY.md",
    "MEMORY.md",
};

static char *load_workspace_markdown(const char *workspace, const char *relpath,
                                     long max_bytes, int keep_tail, int *failed) {
    if (!workspace || !workspace[0] || !relpath || !relpath[0] || max_bytes <= 0) return NULL;
    char path[640];
    int n = snprintf(path, sizeof(path), "%s/%s", workspace, relpath);
    if (n < 0 || (size_t)n >= sizeof(path)) return NULL;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno != ENOENT && errno != ELOOP) *failed = 1;
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        *failed = 1;
        close(fd);
        return NULL;
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        return NULL;
    }
    if (st.st_size <= 0) {
        close(fd);
        return NULL;
    }
    int truncated = 0;
    size_t sz = (size_t)st.st_size;
    if (st.st_size > max_bytes) {
        if (!keep_tail) {
            fprintf(stderr, "agent: %s exceeds %ld bytes; ignoring\n", path, max_bytes);
            close(fd);
            return NULL;
        }
        fprintf(stderr, "agent: %s exceeds %ld bytes; keeping latest %ld bytes\n",
                path, max_bytes, max_bytes);
        if (lseek(fd, st.st_size - max_bytes, SEEK_SET) < 0) {
            *failed = 1;
            close(fd);
            return NULL;
        }
        sz = (size_t)max_bytes;
        truncated = 1;
    }
    FILE *f = fdopen(fd, "rb");
    if (!f) {
        *failed = 1;
        close(fd);
        return NULL;
    }
    char *raw = (char *)malloc(sz + 1);
    if (!raw) {
        *failed = 1;
        fclose(f);
        return NULL;
    }
    size_t got = fread(raw, 1, sz, f);
    fclose(f);
    if (got != sz) {
        *failed = 1;
        free(raw);
        return NULL;
    }
    raw[got] = '\0';
    const char *start = raw;
    if (truncated) {
        const char *nl = (const char *)memchr(raw, '\n', got);
        if (nl && (size_t)(nl + 1 - raw) < got) {
            start = nl + 1;
        } else {
            while (*start && ((unsigned char)*start & 0xC0) == 0x80) start++;
        }
    }
    char *trimmed = trim_copy(start);
    free(raw);
    if (!trimmed) *failed = 1;
    if (!trimmed || trimmed[0] == '\0') {
        free(trimmed);
        return NULL;
    }
    return trimmed;
}

static int prompt_buf_append(char **buf, size_t *len, size_t *cap, const char *s, size_t slen) {
    if (slen == 0) return 0;
    if (*len + slen + 1 > *cap) {
        size_t ncap = (*cap == 0) ? 1024 : *cap;
        while (ncap < *len + slen + 1) ncap *= 2;
        char *nbuf = (char *)realloc(*buf, ncap);
        if (!nbuf) return -1;
        *buf = nbuf;
        *cap = ncap;
    }
    memcpy(*buf + *len, s, slen);
    *len += slen;
    (*buf)[*len] = '\0';
    return 0;
}

static int prompt_append_section(char **buf, size_t *len, size_t *cap,
                                 const char *heading, const char *content) {
    if (!content || !content[0]) return 0;
    if (*len > 0 && prompt_buf_append(buf, len, cap, "\n\n", 2) != 0) return -1;
    if (heading && heading[0]) {
        if (prompt_buf_append(buf, len, cap, heading, strlen(heading)) != 0) return -1;
        if (prompt_buf_append(buf, len, cap, "\n\n", 2) != 0) return -1;
    }
    return prompt_buf_append(buf, len, cap, content, strlen(content));
}

static void resolve_custom_prompt_path(const struct claw_config *cfg, char *out, size_t outlen) {
    if (!out || outlen == 0) return;
    out[0] = '\0';
    if (!cfg) return;
    if (cfg->system_prompt_path[0]) {
        snprintf(out, outlen, "%s", cfg->system_prompt_path);
    } else if (cfg->workspace[0]) {
        snprintf(out, outlen, "%s/system_prompt.txt", cfg->workspace);
    }
}

static char *load_text_file_bounded(const char *path, size_t max_bytes, int *failed) {
    if (!path || !path[0]) return NULL;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno != ENOENT && errno != ELOOP) *failed = 1;
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        *failed = 1;
        close(fd);
        return NULL;
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        return NULL;
    }
    char *buf = (char *)malloc(max_bytes + 1);
    if (!buf) {
        *failed = 1;
        close(fd);
        return NULL;
    }
    size_t n = 0;
    while (n < max_bytes) {
        ssize_t r = read(fd, buf + n, max_bytes - n);
        if (r < 0) {
            if (errno == EINTR) continue;
            *failed = 1;
            free(buf);
            close(fd);
            return NULL;
        }
        if (r == 0) break;
        n += (size_t)r;
    }
    close(fd);
    buf[n] = '\0';
    while (n > 0 && isspace((unsigned char)buf[n - 1])) buf[--n] = '\0';
    if (n == 0) {
        free(buf);
        return NULL;
    }
    return buf;
}

static void collect_prompt_stamps(const struct claw_config *cfg,
                                  struct prompt_file_stamp out[PROMPT_FILE_COUNT]) {
    memset(out, 0, sizeof(*out) * PROMPT_FILE_COUNT);
    if (!cfg || !cfg->workspace[0]) return;
    for (int i = 0; i < PROMPT_FILE_COUNT - 1; i++) {
        char path[640];
        int n = snprintf(path, sizeof(path), "%s/%s", cfg->workspace, PROMPT_RELPATHS[i]);
        if (n < 0 || (size_t)n >= sizeof(path)) continue;
        struct stat st;
        if (lstat(path, &st) == 0 && S_ISREG(st.st_mode)) {
            out[i].exists = 1;
            out[i].mtime_sec = st.st_mtim.tv_sec;
            out[i].mtime_nsec = st.st_mtim.tv_nsec;
            out[i].size = st.st_size;
            out[i].ino = st.st_ino;
        }
    }
    char custom_path[640];
    resolve_custom_prompt_path(cfg, custom_path, sizeof(custom_path));
    if (custom_path[0]) {
        struct stat st;
        if (lstat(custom_path, &st) == 0 && S_ISREG(st.st_mode)) {
            int idx = PROMPT_FILE_COUNT - 1;
            out[idx].exists = 1;
            out[idx].mtime_sec = st.st_mtim.tv_sec;
            out[idx].mtime_nsec = st.st_mtim.tv_nsec;
            out[idx].size = st.st_size;
            out[idx].ino = st.st_ino;
        }
    }
}

static int prompt_stamps_equal(const struct prompt_file_stamp a[PROMPT_FILE_COUNT],
                               const struct prompt_file_stamp b[PROMPT_FILE_COUNT]) {
    for (int i = 0; i < PROMPT_FILE_COUNT; i++) {
        if (a[i].exists != b[i].exists ||
            a[i].mtime_sec != b[i].mtime_sec ||
            a[i].mtime_nsec != b[i].mtime_nsec ||
            a[i].size != b[i].size ||
            a[i].ino != b[i].ino) {
            return 0;
        }
    }
    return 1;
}

static int refresh_system_prompt(struct agent_core *core) {
    if (!core || !core->cfg) return -1;
    struct prompt_file_stamp stamps[PROMPT_FILE_COUNT];
    collect_prompt_stamps(core->cfg, stamps);
    if (!core->prompt_dirty && core->system_prompt &&
        prompt_stamps_equal(stamps, core->prompt_stamps)) {
        return 0;
    }

    const char *ws = core->cfg->workspace;
    char custom_path[640];
    resolve_custom_prompt_path(core->cfg, custom_path, sizeof(custom_path));
    int read_failed = 0;
    char *custom_prompt = load_text_file_bounded(custom_path, AGENT_PROMPT_MAX_BYTES, &read_failed);
    char *agent_md = custom_prompt ? NULL : load_workspace_markdown(ws, "AGENT.md", AGENT_PROMPT_MAX_BYTES, 0, &read_failed);
    char *soul_md = load_workspace_markdown(ws, "SOUL.md", AGENT_PROMPT_MAX_BYTES, 0, &read_failed);
    char *user_md = load_workspace_markdown(ws, "USER.md", AGENT_PROMPT_MAX_BYTES, 0, &read_failed);
    char *skills_md = skills_build_prompt(core->skills);
    char *memory_md = load_workspace_markdown(ws, "memory/MEMORY.md", AGENT_MEMORY_MAX_BYTES, 1, &read_failed);
    if (!memory_md) memory_md = load_workspace_markdown(ws, "MEMORY.md", AGENT_MEMORY_MAX_BYTES, 1, &read_failed);

    char *buf = NULL;
    size_t len = 0;
    size_t cap = 0;
    int rc = skills_md && !read_failed ? 0 : -1;

    const char *base_prompt = custom_prompt ? custom_prompt : (agent_md ? agent_md : BASE_SYSTEM_PROMPT);
    if (prompt_append_section(&buf, &len, &cap, NULL, base_prompt) != 0) rc = -1;
    if (rc == 0 && soul_md &&
        prompt_append_section(&buf, &len, &cap, "## SOUL.md", soul_md) != 0) rc = -1;
    if (rc == 0 && user_md &&
        prompt_append_section(&buf, &len, &cap, "## USER.md", user_md) != 0) rc = -1;
    if (rc == 0 && skills_md && skills_md[0] &&
        prompt_append_section(&buf, &len, &cap, NULL, skills_md) != 0) rc = -1;
    if (rc == 0 && memory_md &&
        prompt_append_section(&buf, &len, &cap, "# Memory", memory_md) != 0) rc = -1;

    free(custom_prompt);
    free(agent_md);
    free(soul_md);
    free(user_md);
    free(skills_md);
    free(memory_md);

    if (rc != 0 || !buf) {
        free(buf);
        return -1;
    }
    free(core->system_prompt);
    core->system_prompt = buf;
    core->prompt_dirty = 0;
    memcpy(core->prompt_stamps, stamps, sizeof(stamps));
    return 0;
}

struct agent_core *agent_core_create(const struct agent_deps *deps) {
    if (!deps || !deps->cfg || !deps->provider) return NULL;
    struct agent_core *core = (struct agent_core *)calloc(1, sizeof(*core));
    if (!core) return NULL;
    core->cfg = deps->cfg;
    core->skills = deps->skills;
    core->tools = deps->tools;
    core->cron = deps->cron;
    core->executor = deps->executor;
    core->provider = deps->provider;
    core->request_exit = deps->request_exit;
    core->exit_ud = deps->exit_ud;

    if (refresh_system_prompt(core) != 0) {
        free(core);
        return NULL;
    }
    return core;
}

/* Build against the candidate configuration without touching active sessions. */
struct agent_core *agent_prepare_prompt(const struct claw_config *cfg, const struct skills *skills) {
    struct agent_core *candidate = calloc(1, sizeof(*candidate));
    if (!candidate) return NULL;
    candidate->cfg = cfg;
    candidate->skills = skills;
    if (refresh_system_prompt(candidate) != 0) {
        agent_core_destroy(candidate);
        return NULL;
    }
    return candidate;
}

void agent_commit_prompt(struct agent_core *core, struct agent_core *candidate) {
    free(core->system_prompt);
    core->system_prompt = candidate->system_prompt;
    core->skills = candidate->skills;
    memcpy(core->prompt_stamps, candidate->prompt_stamps, sizeof(core->prompt_stamps));
    core->prompt_dirty = 0;
    free(candidate);
}

int agent_core_invalidate_prompt(struct agent_core *core) {
    if (!core) return -1;
    core->prompt_dirty = 1;
    return refresh_system_prompt(core);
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
    s->streamed_output = 0;
    s->exit_pending = 0;
    session_reset_turn(s);
}

int agent_session_trigger_cron(struct agent_session *s, const struct cron_due_job *job) {
    if (!job || !job->id[0]) return AGENT_TRIGGER_BUSY;
    const char *peer = job->peer[0] ? job->peer : NULL;
    const char *prompt = job->prompt;
    if (!s || !prompt || !prompt[0] || s->state != AGENT_IDLE) return AGENT_TRIGGER_BUSY;
    if (!config_tool_allowed(&s->core->cfg->security, session_ch_name(s), "cron"))
        return AGENT_TRIGGER_BLOCKED;
    if (!config_has_enabled_model(s->core->cfg)) return AGENT_TRIGGER_BUSY;
    if (prompt_guard_blocked(s->core->cfg, prompt)) {
        MG_INFO(("agent: blocked cron prompt by prompt_guard ch=%s", session_ch_name(s)));
        return AGENT_TRIGGER_BLOCKED;
    }
    if (select_peer_memory(s, peer) != 0) return AGENT_TRIGGER_BUSY;
    const char *prev_peer = s->ch ? s->ch->inbound_peer : NULL;
    if (s->ch) s->ch->inbound_peer = (peer && peer[0]) ? peer : NULL;
    s->is_cron_turn = 1;
    snprintf(s->pending_cron_id, sizeof(s->pending_cron_id), "%s", job->id);
    int rc = start_task(s, prompt, peer);
    if (s->ch) s->ch->inbound_peer = prev_peer;
    return rc == 0 ? AGENT_TRIGGER_OK : AGENT_TRIGGER_BUSY;
}

void agent_session_destroy(struct agent_session *s) {
    if (!s) return;
    if (s->pending_llm_ctx) {
        struct turn_cb_ctx *cb = s->pending_llm_ctx;
        cb->session = NULL;
        s->pending_llm_ctx = NULL;
        if (s->core && s->core->provider) {
            provider_cancel(s->core->provider, cb);
        }
    }
    if (s->pending_tool_ctx) {
        s->pending_tool_ctx->session = NULL;
        s->pending_tool_ctx = NULL;
    }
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
