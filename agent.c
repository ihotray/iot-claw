#include "agent.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "secret.h"

#define BASE_SYSTEM_PROMPT \
    "You are iot-claw, a concise and helpful IoT assistant. Use tools when needed and follow skill instructions."

struct agent {
    struct mg_mgr *mgr;
    struct channel *ch;
    struct claw_config cfg;
    struct memory *mem;
    const struct skills *skills;
    struct tool_registry *tools;
    struct tool_executor *executor;
    struct openai_provider *provider;
    agent_exit_fn request_exit;
    void *exit_ud;
    char *system_prompt;
    cJSON *staged;
    int busy;
    int exit_pending;
};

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

static void request_exit(struct agent *a) {
    if (a->request_exit) a->request_exit(a->exit_ud);
}

static void agent_fail(struct agent *a, const char *msg) {
    char *safe = secret_redact_dup(a->cfg.api_key, msg ? msg : "request failed");
    channel_send(a->ch, safe ? safe : "request failed", 1);
    free(safe);
    if (a->staged) {
        cJSON_Delete(a->staged);
        a->staged = NULL;
    }
    a->busy = 0;
    if (a->exit_pending) {
        request_exit(a);
    } else {
        channel_prompt(a->ch);
    }
}

static void on_llm_result(void *ud, struct openai_result result) {
    struct agent *a = (struct agent *)ud;
    if (!a) {
        cJSON_Delete(result.message);
        free(result.error);
        return;
    }
    if (!a->busy) {
        cJSON_Delete(result.message);
        free(result.error);
        return;
    }
    if (result.error) {
        agent_fail(a, result.error);
        free(result.error);
        cJSON_Delete(result.message);
        return;
    }
    cJSON *msg = result.message;
    cJSON *content = msg ? cJSON_GetObjectItemCaseSensitive(msg, "content") : NULL;
    if (!msg || !cJSON_IsString(content) || !content->valuestring || content->valuestring[0] == '\0') {
        cJSON_Delete(msg);
        agent_fail(a, "missing assistant content");
        return;
    }
    char *reply = strdup(content->valuestring);
    if (!reply) {
        cJSON_Delete(msg);
        agent_fail(a, "out of memory");
        return;
    }
    cJSON *copy = cJSON_Duplicate(msg, 1);
    cJSON_Delete(msg);
    if (!copy) {
        free(reply);
        agent_fail(a, "out of memory");
        return;
    }
    cJSON_AddItemToArray(a->staged, copy);
    if (memory_append_turn(a->mem, a->staged) != 0) {
        free(reply);
        agent_fail(a, "failed to save conversation history");
        return;
    }
    channel_send(a->ch, reply, 0);
    free(reply);
    cJSON_Delete(a->staged);
    a->staged = NULL;
    a->busy = 0;
    if (a->exit_pending) {
        request_exit(a);
    } else {
        channel_prompt(a->ch);
    }
}

static int start_request(struct agent *a) {
    cJSON *messages = cJSON_CreateArray();
    if (!messages) {
        agent_fail(a, "out of memory");
        return -1;
    }
    cJSON *sys = cJSON_CreateObject();
    if (!sys) {
        cJSON_Delete(messages);
        agent_fail(a, "out of memory");
        return -1;
    }
    cJSON_AddStringToObject(sys, "role", "system");
    cJSON_AddStringToObject(sys, "content", a->system_prompt);
    cJSON_AddItemToArray(messages, sys);

    const cJSON *history = memory_history(a->mem);
    if (cJSON_IsArray(history)) {
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, history) {
            cJSON *dup = cJSON_Duplicate(item, 1);
            if (dup) cJSON_AddItemToArray(messages, dup);
        }
    }
    if (a->staged) {
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, a->staged) {
            cJSON *dup = cJSON_Duplicate(item, 1);
            if (dup) cJSON_AddItemToArray(messages, dup);
        }
    }
    int rc = openai_chat_async(a->provider, messages, NULL, on_llm_result, a);
    cJSON_Delete(messages);
    if (rc != 0) {
        agent_fail(a, "failed to send request");
    }
    return rc;
}

static void start_task(struct agent *a, const char *msg) {
    a->busy = 1;
    a->staged = cJSON_CreateArray();
    if (!a->staged) {
        a->busy = 0;
        channel_send(a->ch, "out of memory", 1);
        channel_prompt(a->ch);
        return;
    }
    cJSON *user = cJSON_CreateObject();
    if (!user) {
        agent_fail(a, "out of memory");
        return;
    }
    cJSON_AddStringToObject(user, "role", "user");
    cJSON_AddStringToObject(user, "content", msg);
    cJSON_AddItemToArray(a->staged, user);
    start_request(a);
}

static void handle_command(struct agent *a, struct channel *ch, char *msg) {
    if (strcmp(msg, "/help") == 0) {
        channel_send(ch,
            "Commands:\n"
            "  /help - show this help\n"
            "  /clear - clear conversation history\n"
            "  /exit, /quit - exit iot-claw",
            0);
        channel_prompt(ch);
    } else if (strcmp(msg, "/clear") == 0) {
        if (memory_clear(a->mem) == 0) {
            channel_send(ch, "history cleared", 0);
        } else {
            channel_send(ch, "failed to clear history", 1);
        }
        channel_prompt(ch);
    } else if (strcmp(msg, "/exit") == 0 || strcmp(msg, "/quit") == 0) {
        request_exit(a);
    } else {
        char buf[512];
        snprintf(buf, sizeof(buf), "unknown command: %s (try /help)", msg);
        channel_send(ch, buf, 1);
        channel_prompt(ch);
    }
}

void agent_handle_message(struct channel *ch, const char *text, void *ud) {
    (void)ch;
    struct agent *a = (struct agent *)ud;
    if (!a) return;
    char *msg = trim_copy(text);
    if (!msg) return;
    if (msg[0] == '\0') {
        free(msg);
        return;
    }
    if (a->busy) {
        if (strcmp(msg, "/exit") == 0 || strcmp(msg, "/quit") == 0) {
            a->exit_pending = 1;
            channel_send(a->ch, "will exit after current task", 0);
        } else {
            channel_send(a->ch, "busy: current task is still running", 1);
            channel_prompt(a->ch);
        }
        free(msg);
        return;
    }
    if (msg[0] == '/') {
        handle_command(a, a->ch, msg);
        free(msg);
        return;
    }
    start_task(a, msg);
    free(msg);
}

void agent_handle_eof(struct channel *ch, void *ud) {
    (void)ch;
    struct agent *a = (struct agent *)ud;
    if (!a) return;
    if (a->busy) {
        a->exit_pending = 1;
    } else {
        request_exit(a);
    }
}

struct agent *agent_create(struct mg_mgr *mgr, struct channel *ch, const struct claw_config *cfg,
                           struct memory *mem, const struct skills *sk, struct tool_registry *tools,
                           struct tool_executor *executor, struct openai_provider *provider,
                           agent_exit_fn request_exit_cb, void *exit_ud) {
    if (!mgr || !ch || !cfg || !mem || !provider) return NULL;
    struct agent *a = (struct agent *)calloc(1, sizeof(*a));
    if (!a) return NULL;
    a->mgr = mgr;
    a->ch = ch;
    memcpy(&a->cfg, cfg, sizeof(a->cfg));
    a->mem = mem;
    a->skills = sk;
    a->tools = tools;
    a->executor = executor;
    a->provider = provider;
    a->request_exit = request_exit_cb;
    a->exit_ud = exit_ud;

    char *skills_prompt = skills_build_prompt(sk);
    size_t base_len = strlen(BASE_SYSTEM_PROMPT);
    size_t sk_len = skills_prompt ? strlen(skills_prompt) : 0;
    size_t total = base_len + (sk_len ? sk_len + 2 : 0) + 1;
    a->system_prompt = (char *)malloc(total);
    if (!a->system_prompt) {
        free(skills_prompt);
        free(a);
        return NULL;
    }
    memcpy(a->system_prompt, BASE_SYSTEM_PROMPT, base_len);
    if (sk_len > 0) {
        memcpy(a->system_prompt + base_len, "\n\n", 2);
        memcpy(a->system_prompt + base_len + 2, skills_prompt, sk_len);
    }
    a->system_prompt[total - 1] = '\0';
    free(skills_prompt);

    struct channel_callbacks cb;
    cb.on_message = agent_handle_message;
    cb.on_eof = agent_handle_eof;
    cb.ud = a;
    channel_set_callbacks(ch, cb);
    return a;
}

void agent_destroy(struct agent *a) {
    if (!a) return;
    if (a->staged) cJSON_Delete(a->staged);
    free(a->system_prompt);
    free(a);
}

int agent_busy(const struct agent *a) {
    return a ? a->busy : 0;
}
