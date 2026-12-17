#include "extension/cron.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "utils/cJSON.h"
#include "utils/fs_util.h"
#include "utils/mongoose.h"

#define CRON_MIN_EVERY_SEC 5
#define CRON_MAX_DELAY_SEC 31536000
#define CRON_MAX_FILE_BYTES (256 * 1024)

struct cron_job {
    char id[32];
    char name[64];
    char prompt[1024];
    char channel[32];
    char peer[128];
    int every_sec;
    time_t next_run;
};

struct cron_store {
    pthread_mutex_t mu;
    char dir_path[640];
    char file_path[704];
    struct cron_job jobs[CRON_MAX_JOBS];
    size_t count;
    unsigned long next_seq;
};

static int save_jobs_locked(struct cron_store *s) {
    if (fs_mkdir_p(s->dir_path) != 0) return -1;
    cJSON *arr = cJSON_CreateArray();
    if (!arr) return -1;
    for (size_t i = 0; i < s->count; i++) {
        cJSON *obj = cJSON_CreateObject();
        if (!obj) continue;
        cJSON_AddStringToObject(obj, "id", s->jobs[i].id);
        cJSON_AddStringToObject(obj, "name", s->jobs[i].name);
        cJSON_AddStringToObject(obj, "prompt", s->jobs[i].prompt);
        if (s->jobs[i].channel[0]) cJSON_AddStringToObject(obj, "channel", s->jobs[i].channel);
        if (s->jobs[i].peer[0]) cJSON_AddStringToObject(obj, "peer", s->jobs[i].peer);
        cJSON_AddNumberToObject(obj, "every_sec", s->jobs[i].every_sec);
        cJSON_AddNumberToObject(obj, "next_run", (double)s->jobs[i].next_run);
        cJSON_AddItemToArray(arr, obj);
    }
    char *json = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (!json) return -1;

    char tmp[768];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", s->file_path, (long)getpid());
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        free(json);
        return -1;
    }
    size_t len = strlen(json);
    int ok = (fwrite(json, 1, len, f) == len && fputc('\n', f) != EOF);
    if (fclose(f) != 0) ok = 0;
    free(json);
    if (!ok || rename(tmp, s->file_path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static void load_jobs_locked(struct cron_store *s) {
    FILE *f = fopen(s->file_path, "rb");
    if (!f) return;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return;
    }
    long sz = ftell(f);
    if (sz <= 0 || sz > CRON_MAX_FILE_BYTES) {
        fclose(f);
        return;
    }
    rewind(f);
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return;
    }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[n] = '\0';

    cJSON *arr = cJSON_Parse(buf);
    free(buf);
    if (!cJSON_IsArray(arr)) {
        cJSON_Delete(arr);
        return;
    }
    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, arr) {
        if (s->count >= CRON_MAX_JOBS || !cJSON_IsObject(item)) break;
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(item, "id");
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(item, "name");
        const cJSON *prompt = cJSON_GetObjectItemCaseSensitive(item, "prompt");
        const cJSON *ch = cJSON_GetObjectItemCaseSensitive(item, "channel");
        const cJSON *peer = cJSON_GetObjectItemCaseSensitive(item, "peer");
        const cJSON *every = cJSON_GetObjectItemCaseSensitive(item, "every_sec");
        const cJSON *next_r = cJSON_GetObjectItemCaseSensitive(item, "next_run");
        if (!cJSON_IsString(id) || !id->valuestring || !id->valuestring[0] ||
            !cJSON_IsString(prompt) || !prompt->valuestring || !prompt->valuestring[0] ||
            !cJSON_IsNumber(next_r)) {
            continue;
        }
        struct cron_job *j = &s->jobs[s->count++];
        memset(j, 0, sizeof(*j));
        snprintf(j->id, sizeof(j->id), "%s", id->valuestring);
        snprintf(j->name, sizeof(j->name), "%s",
                 (cJSON_IsString(name) && name->valuestring) ? name->valuestring : j->id);
        snprintf(j->prompt, sizeof(j->prompt), "%s", prompt->valuestring);
        if (cJSON_IsString(ch) && ch->valuestring) {
            snprintf(j->channel, sizeof(j->channel), "%s", ch->valuestring);
        }
        if (cJSON_IsString(peer) && peer->valuestring) {
            snprintf(j->peer, sizeof(j->peer), "%s", peer->valuestring);
        }
        j->every_sec = cJSON_IsNumber(every) ? (int)cJSON_GetNumberValue(every) : 0;
        j->next_run = (time_t)cJSON_GetNumberValue(next_r);

        if (strncmp(j->id, "job_", 4) == 0) {
            unsigned long seq = strtoul(j->id + 4, NULL, 10);
            if (seq >= s->next_seq) s->next_seq = seq + 1;
        }
    }
    cJSON_Delete(arr);
}

struct cron_store *cron_store_create(const char *workspace) {
    if (!workspace || !workspace[0]) return NULL;
    struct cron_store *s = (struct cron_store *)calloc(1, sizeof(*s));
    if (!s) return NULL;
    if (pthread_mutex_init(&s->mu, NULL) != 0) {
        free(s);
        return NULL;
    }
    s->next_seq = 1;
    snprintf(s->dir_path, sizeof(s->dir_path), "%s/cron", workspace);
    snprintf(s->file_path, sizeof(s->file_path), "%s/jobs.json", s->dir_path);
    pthread_mutex_lock(&s->mu);
    load_jobs_locked(s);
    pthread_mutex_unlock(&s->mu);
    return s;
}

void cron_store_destroy(struct cron_store *store) {
    if (!store) return;
    pthread_mutex_destroy(&store->mu);
    free(store);
}

int cron_store_peek_due(struct cron_store *store, time_t now, size_t *cursor, struct cron_due_job *out) {
    if (!store || !out) return 0;
    size_t start = cursor ? *cursor : 0;
    int found = 0;
    pthread_mutex_lock(&store->mu);
    for (size_t i = start; i < store->count; i++) {
        if (store->jobs[i].next_run <= now) {
            memset(out, 0, sizeof(*out));
            snprintf(out->id, sizeof(out->id), "%s", store->jobs[i].id);
            snprintf(out->name, sizeof(out->name), "%s", store->jobs[i].name);
            snprintf(out->prompt, sizeof(out->prompt), "%s", store->jobs[i].prompt);
            snprintf(out->channel, sizeof(out->channel), "%s", store->jobs[i].channel);
            snprintf(out->peer, sizeof(out->peer), "%s", store->jobs[i].peer);
            out->every_sec = store->jobs[i].every_sec;
            if (cursor) *cursor = i + 1;
            found = 1;
            break;
        }
    }
    if (!found && cursor) *cursor = store->count;
    pthread_mutex_unlock(&store->mu);
    return found;
}

int cron_store_mark_dispatched(struct cron_store *store, const char *id, time_t now) {
    if (!store || !id || !id[0]) return -1;
    int rc = -1;
    pthread_mutex_lock(&store->mu);
    for (size_t i = 0; i < store->count; i++) {
        if (strcmp(store->jobs[i].id, id) != 0) continue;
        if (store->jobs[i].every_sec > 0) {
            time_t next = store->jobs[i].next_run + store->jobs[i].every_sec;
            if (next <= now) next = now + store->jobs[i].every_sec;
            store->jobs[i].next_run = next;
        } else {
            if (i + 1 < store->count) {
                memmove(&store->jobs[i], &store->jobs[i + 1],
                        (store->count - i - 1) * sizeof(store->jobs[0]));
            }
            store->count--;
        }
        (void)save_jobs_locked(store);
        rc = 0;
        break;
    }
    pthread_mutex_unlock(&store->mu);
    return rc;
}

static cJSON *build_cron_parameters(void) {
    cJSON *params = cJSON_CreateObject();
    if (!params) return NULL;
    cJSON_AddStringToObject(params, "type", "object");
    cJSON *props = cJSON_AddObjectToObject(params, "properties");

    cJSON *action = cJSON_AddObjectToObject(props, "action");
    cJSON_AddStringToObject(action, "type", "string");
    cJSON_AddStringToObject(action, "description", "Action: add, list, or remove");

    cJSON *id = cJSON_AddObjectToObject(props, "id");
    cJSON_AddStringToObject(id, "type", "string");
    cJSON_AddStringToObject(id, "description", "Job ID (required for remove)");

    cJSON *name = cJSON_AddObjectToObject(props, "name");
    cJSON_AddStringToObject(name, "type", "string");
    cJSON_AddStringToObject(name, "description", "Short job name (for add)");

    cJSON *prompt = cJSON_AddObjectToObject(props, "prompt");
    cJSON_AddStringToObject(prompt, "type", "string");
    cJSON_AddStringToObject(prompt, "description", "Prompt to execute when triggered (for add)");

    cJSON *at_sec = cJSON_AddObjectToObject(props, "at_sec");
    cJSON_AddStringToObject(at_sec, "type", "integer");
    cJSON_AddStringToObject(at_sec, "description", "Run once after N seconds (>= 1)");

    cJSON *every_sec = cJSON_AddObjectToObject(props, "every_sec");
    cJSON_AddStringToObject(every_sec, "type", "integer");
    cJSON_AddStringToObject(every_sec, "description", "Run repeatedly every N seconds (>= 5)");

    cJSON *channel = cJSON_AddObjectToObject(props, "channel");
    cJSON_AddStringToObject(channel, "type", "string");
    cJSON_AddStringToObject(channel, "description", "Optional target channel name (wecom, wechat, mqtt, tui)");

    cJSON *peer = cJSON_AddObjectToObject(props, "peer");
    cJSON_AddStringToObject(peer, "type", "string");
    cJSON_AddStringToObject(peer, "description", "Optional peer/chat id");

    cJSON *req = cJSON_AddArrayToObject(params, "required");
    cJSON_AddItemToArray(req, cJSON_CreateString("action"));
    cJSON_AddFalseToObject(params, "additionalProperties");
    return params;
}

static char *execute_cron_tool(void *ctx, const char *args_json, int *is_error,
                               const _Atomic int *cancel) {
    (void)cancel;
    struct cron_store *s = (struct cron_store *)ctx;
    cJSON *args = (args_json && args_json[0]) ? cJSON_Parse(args_json) : cJSON_CreateObject();
    if (!args) {
        if (is_error) *is_error = 1;
        return tools_make_error_json("invalid tool arguments JSON");
    }
    const cJSON *act_j = cJSON_GetObjectItemCaseSensitive(args, "action");
    if (!cJSON_IsString(act_j) || !act_j->valuestring) {
        cJSON_Delete(args);
        if (is_error) *is_error = 1;
        return tools_make_error_json("cron requires string 'action' (add, list, remove)");
    }
    const char *action = act_j->valuestring;

    if (strcmp(action, "list") == 0) {
        cJSON *arr = cJSON_CreateArray();
        pthread_mutex_lock(&s->mu);
        for (size_t i = 0; i < s->count; i++) {
            cJSON *obj = cJSON_CreateObject();
            cJSON_AddStringToObject(obj, "id", s->jobs[i].id);
            cJSON_AddStringToObject(obj, "name", s->jobs[i].name);
            cJSON_AddStringToObject(obj, "prompt", s->jobs[i].prompt);
            cJSON_AddNumberToObject(obj, "every_sec", s->jobs[i].every_sec);
            cJSON_AddNumberToObject(obj, "next_run", (double)s->jobs[i].next_run);
            cJSON_AddItemToArray(arr, obj);
        }
        pthread_mutex_unlock(&s->mu);
        cJSON *res = cJSON_CreateObject();
        cJSON_AddItemToObject(res, "jobs", arr);
        char *out = cJSON_PrintUnformatted(res);
        cJSON_Delete(res);
        cJSON_Delete(args);
        if (is_error) *is_error = 0;
        return out ? out : tools_make_error_json("out of memory");
    }

    if (strcmp(action, "remove") == 0) {
        const cJSON *id_j = cJSON_GetObjectItemCaseSensitive(args, "id");
        if (!cJSON_IsString(id_j) || !id_j->valuestring || !id_j->valuestring[0]) {
            cJSON_Delete(args);
            if (is_error) *is_error = 1;
            return tools_make_error_json("cron remove requires 'id'");
        }
        int removed = 0;
        pthread_mutex_lock(&s->mu);
        for (size_t i = 0; i < s->count; i++) {
            if (strcmp(s->jobs[i].id, id_j->valuestring) == 0) {
                if (i + 1 < s->count) {
                    memmove(&s->jobs[i], &s->jobs[i + 1],
                            (s->count - i - 1) * sizeof(s->jobs[0]));
                }
                s->count--;
                (void)save_jobs_locked(s);
                removed = 1;
                break;
            }
        }
        pthread_mutex_unlock(&s->mu);
        cJSON_Delete(args);
        if (!removed) {
            if (is_error) *is_error = 1;
            return tools_make_error_json("cron job not found");
        }
        if (is_error) *is_error = 0;
        return strdup("{\"removed\":true}");
    }

    if (strcmp(action, "add") == 0) {
        const cJSON *name_j = cJSON_GetObjectItemCaseSensitive(args, "name");
        const cJSON *prompt_j = cJSON_GetObjectItemCaseSensitive(args, "prompt");
        const cJSON *at_j = cJSON_GetObjectItemCaseSensitive(args, "at_sec");
        const cJSON *every_j = cJSON_GetObjectItemCaseSensitive(args, "every_sec");
        const cJSON *ch_j = cJSON_GetObjectItemCaseSensitive(args, "channel");
        const cJSON *peer_j = cJSON_GetObjectItemCaseSensitive(args, "peer");

        if (!cJSON_IsString(prompt_j) || !prompt_j->valuestring || !prompt_j->valuestring[0]) {
            cJSON_Delete(args);
            if (is_error) *is_error = 1;
            return tools_make_error_json("cron add requires non-empty 'prompt'");
        }
        int at_sec = 0;
        int every_sec = 0;
        if (cJSON_IsNumber(at_j)) {
            double v = cJSON_GetNumberValue(at_j);
            if (!(v >= 1.0 && v <= (double)CRON_MAX_DELAY_SEC)) {
                cJSON_Delete(args);
                if (is_error) *is_error = 1;
                return tools_make_error_json("at_sec out of range (1..%d)", CRON_MAX_DELAY_SEC);
            }
            at_sec = (int)v;
        }
        if (cJSON_IsNumber(every_j)) {
            double v = cJSON_GetNumberValue(every_j);
            if (!(v >= (double)CRON_MIN_EVERY_SEC && v <= (double)CRON_MAX_DELAY_SEC)) {
                cJSON_Delete(args);
                if (is_error) *is_error = 1;
                return tools_make_error_json("every_sec out of range (%d..%d)",
                                             CRON_MIN_EVERY_SEC, CRON_MAX_DELAY_SEC);
            }
            every_sec = (int)v;
        }
        if (every_sec <= 0 && at_sec < 1) {
            cJSON_Delete(args);
            if (is_error) *is_error = 1;
            return tools_make_error_json("cron add requires at_sec (>= 1) or every_sec (>= %d)",
                                         CRON_MIN_EVERY_SEC);
        }

        time_t now = time(NULL);
        char new_id[32];
        pthread_mutex_lock(&s->mu);
        if (s->count >= CRON_MAX_JOBS) {
            pthread_mutex_unlock(&s->mu);
            cJSON_Delete(args);
            if (is_error) *is_error = 1;
            return tools_make_error_json("max cron jobs reached (%d)", CRON_MAX_JOBS);
        }
        struct cron_job *j = &s->jobs[s->count++];
        memset(j, 0, sizeof(*j));
        snprintf(j->id, sizeof(j->id), "job_%lu", s->next_seq++);
        snprintf(new_id, sizeof(new_id), "%s", j->id);
        snprintf(j->name, sizeof(j->name), "%s",
                 (cJSON_IsString(name_j) && name_j->valuestring && name_j->valuestring[0])
                     ? name_j->valuestring
                     : j->id);
        snprintf(j->prompt, sizeof(j->prompt), "%s", prompt_j->valuestring);
        if (cJSON_IsString(ch_j) && ch_j->valuestring) {
            snprintf(j->channel, sizeof(j->channel), "%s", ch_j->valuestring);
        }
        if (cJSON_IsString(peer_j) && peer_j->valuestring) {
            snprintf(j->peer, sizeof(j->peer), "%s", peer_j->valuestring);
        }
        j->every_sec = every_sec > 0 ? every_sec : 0;
        j->next_run = now + (every_sec > 0 ? every_sec : at_sec);
        int saved = save_jobs_locked(s);
        pthread_mutex_unlock(&s->mu);
        cJSON_Delete(args);
        if (saved != 0) {
            if (is_error) *is_error = 1;
            return tools_make_error_json("failed to save cron jobs");
        }
        MG_INFO(("cron: added %s (every_sec=%d)", new_id, every_sec));
        cJSON *res = cJSON_CreateObject();
        cJSON_AddStringToObject(res, "id", new_id);
        char *out = cJSON_PrintUnformatted(res);
        cJSON_Delete(res);
        if (is_error) *is_error = 0;
        return out ? out : tools_make_error_json("out of memory");
    }

    cJSON_Delete(args);
    if (is_error) *is_error = 1;
    return tools_make_error_json("unknown cron action: %s", action);
}

int cron_register_tool(struct tool_registry *reg, struct cron_store *store) {
    if (!reg || !store) return -1;
    cJSON *params = build_cron_parameters();
    if (!params) return -1;
    struct tool_def def = {
        .name = "cron",
        .description = "Schedule one-shot (at_sec) or recurring (every_sec) prompts persisted in workspace/cron/jobs.json.",
        .parameters = params,
        .execute = execute_cron_tool,
        .ctx = store,
        .destroy_ctx = NULL,
    };
    if (tools_register(reg, &def) != 0) {
        cJSON_Delete(params);
        return -1;
    }
    return 0;
}
