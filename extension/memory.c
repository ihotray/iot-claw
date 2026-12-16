#include "extension/memory.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "utils/fs_util.h"

#define MEMORY_MAX_FILE_BYTES (4 * 1024 * 1024)
#define MEMORY_LOAD_TAIL_BYTES (4 * 1024 * 1024)
#define MEMORY_MAX_MESSAGE_BYTES (1024 * 1024)

struct memory {
    char *path;
    int max_history_messages;
    cJSON *history;
    size_t disk_lines;
};

static int valid_message(const cJSON *item) {
    if (!cJSON_IsObject(item)) return 0;
    const cJSON *role = cJSON_GetObjectItemCaseSensitive(item, "role");
    return cJSON_IsString(role) && role->valuestring && role->valuestring[0] != '\0';
}

static int role_is(const cJSON *msg, const char *role) {
    const cJSON *r = cJSON_GetObjectItemCaseSensitive(msg, "role");
    return cJSON_IsString(r) && strcmp(r->valuestring, role) == 0;
}

static void truncate_to(cJSON *history, int keep) {
    while (cJSON_GetArraySize(history) > keep) {
        cJSON_DeleteItemFromArray(history, keep);
    }
}

/* Drop trailing assistant tool_calls groups that lack matching tool results. */
static void drop_incomplete_trailing_tool_group(cJSON *history) {
    for (;;) {
        int n = cJSON_GetArraySize(history);
        int last_call_idx = -1;
        for (int i = 0; i < n; i++) {
            cJSON *msg = cJSON_GetArrayItem(history, i);
            cJSON *calls = cJSON_GetObjectItemCaseSensitive(msg, "tool_calls");
            if (role_is(msg, "assistant") && cJSON_IsArray(calls) && cJSON_GetArraySize(calls) > 0) {
                last_call_idx = i;
            }
        }
        if (last_call_idx < 0) return;

        cJSON *assistant = cJSON_GetArrayItem(history, last_call_idx);
        cJSON *calls = cJSON_GetObjectItemCaseSensitive(assistant, "tool_calls");
        int call_count = cJSON_GetArraySize(calls);
        int matched = 0;
        for (int c = 0; c < call_count; c++) {
            cJSON *call = cJSON_GetArrayItem(calls, c);
            cJSON *id = cJSON_GetObjectItemCaseSensitive(call, "id");
            if (!cJSON_IsString(id)) continue;
            int found = 0;
            for (int i = last_call_idx + 1; i < n; i++) {
                cJSON *msg = cJSON_GetArrayItem(history, i);
                if (!role_is(msg, "tool")) continue;
                cJSON *tid = cJSON_GetObjectItemCaseSensitive(msg, "tool_call_id");
                if (cJSON_IsString(tid) && strcmp(tid->valuestring, id->valuestring) == 0) {
                    found = 1;
                    break;
                }
            }
            if (found) matched++;
        }
        if (matched == call_count) return;
        truncate_to(history, last_call_idx);
    }
}

static void trim_history(cJSON *history, int max_messages) {
    int n = cJSON_GetArraySize(history);
    if (max_messages < 1) max_messages = 1;
    if (n <= max_messages) return;

    int last_user_idx = -1;
    int drop_idx = -1;
    for (int i = 0; i < n; i++) {
        cJSON *msg = cJSON_GetArrayItem(history, i);
        if (role_is(msg, "user")) {
            last_user_idx = i;
            if (n - i <= max_messages) {
                drop_idx = i;
                break;
            }
        }
    }
    if (drop_idx < 0) drop_idx = last_user_idx;
    if (drop_idx <= 0) {
        if (drop_idx == 0) return;
        /* No user message found: drop down to limit as a defensive fallback. */
        drop_idx = n - max_messages;
    }
    for (int i = 0; i < drop_idx; i++) {
        cJSON_DeleteItemFromArray(history, 0);
    }
}

static char *build_path(const char *workspace, const char *session_key) {
    size_t wlen = strlen(workspace);
    size_t slen = strlen(session_key);
    char *dir = (char *)malloc(wlen + 10);
    if (!dir) return NULL;
    snprintf(dir, wlen + 10, "%s/sessions", workspace);
    if (fs_mkdir_p(dir) != 0) {
        free(dir);
        return NULL;
    }
    free(dir);

    char *safe = (char *)malloc(slen + 1);
    if (!safe) return NULL;
    for (size_t i = 0; i < slen; i++) {
        char ch = session_key[i];
        safe[i] = (ch == ':' || ch == '/' || ch == '\\') ? '_' : ch;
    }
    safe[slen] = '\0';

    size_t total = wlen + 11 + slen + 6 + 1;
    char *path = (char *)malloc(total);
    if (path) snprintf(path, total, "%s/sessions/%s.jsonl", workspace, safe);
    free(safe);
    return path;
}

struct memory *memory_create(const char *workspace, const char *session_key, int max_history_messages) {
    if (!workspace || !workspace[0] || !session_key || !session_key[0]) return NULL;
    struct memory *mem = (struct memory *)calloc(1, sizeof(*mem));
    if (!mem) return NULL;
    mem->max_history_messages = max_history_messages > 0 ? max_history_messages : 1;
    mem->path = build_path(workspace, session_key);
    mem->history = cJSON_CreateArray();
    if (!mem->path || !mem->history) {
        memory_destroy(mem);
        return NULL;
    }

    FILE *touch = fopen(mem->path, "ab");
    if (!touch) {
        memory_destroy(mem);
        return NULL;
    }
    fclose(touch);

    FILE *f = fopen(mem->path, "rb");
    if (!f) {
        memory_destroy(mem);
        return NULL;
    }
    struct stat st;
    int skip_partial = 0;
    if (fstat(fileno(f), &st) == 0 && st.st_size > (off_t)MEMORY_LOAD_TAIL_BYTES) {
        if (fseek(f, st.st_size - (off_t)MEMORY_LOAD_TAIL_BYTES, SEEK_SET) != 0) {
            fclose(f);
            memory_destroy(mem);
            return NULL;
        }
        skip_partial = 1;
    }
    char *line = NULL;
    size_t cap = 0;
    ssize_t nread;
    while ((nread = getline(&line, &cap, f)) != -1) {
        if (skip_partial) {
            skip_partial = 0;
            continue;
        }
        mem->disk_lines++;
        while (nread > 0 && (line[nread - 1] == '\n' || line[nread - 1] == '\r')) {
            line[--nread] = '\0';
        }
        if (nread == 0) continue;
        cJSON *item = cJSON_Parse(line);
        if (!item || !valid_message(item)) {
            fprintf(stderr, "memory: skipping invalid line in %s\n", mem->path);
            cJSON_Delete(item);
            continue;
        }
        cJSON_AddItemToArray(mem->history, item);
    }
    free(line);
    fclose(f);

    drop_incomplete_trailing_tool_group(mem->history);
    trim_history(mem->history, mem->max_history_messages);
    return mem;
}

void memory_destroy(struct memory *mem) {
    if (!mem) return;
    cJSON_Delete(mem->history);
    free(mem->path);
    free(mem);
}

const cJSON *memory_history(const struct memory *mem) {
    return mem ? mem->history : NULL;
}

size_t memory_history_count(const struct memory *mem) {
    if (!mem || !mem->history) return 0;
    return (size_t)cJSON_GetArraySize(mem->history);
}

static int memory_compact(struct memory *mem) {
    size_t plen = strlen(mem->path) + 5;
    char *tmp = (char *)malloc(plen);
    if (!tmp) return -1;
    snprintf(tmp, plen, "%s.tmp", mem->path);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        free(tmp);
        return -1;
    }
    int count = cJSON_GetArraySize(mem->history);
    int ok = 1;
    for (int i = 0; i < count; i++) {
        char *printed = cJSON_PrintUnformatted(cJSON_GetArrayItem(mem->history, i));
        if (!printed) {
            ok = 0;
            break;
        }
        if (fputs(printed, f) == EOF || fputc('\n', f) == EOF) ok = 0;
        cJSON_free(printed);
        if (!ok) break;
    }
    if (fflush(f) != 0) ok = 0;
    if (fclose(f) != 0) ok = 0;
    if (!ok || rename(tmp, mem->path) != 0) {
        remove(tmp);
        free(tmp);
        return -1;
    }
    free(tmp);
    mem->disk_lines = (size_t)count;
    return 0;
}

static void maybe_compact(struct memory *mem) {
    size_t threshold = (size_t)mem->max_history_messages * 4;
    if (threshold < 64) threshold = 64;
    struct stat st;
    int oversized = (stat(mem->path, &st) == 0 && st.st_size > (off_t)MEMORY_MAX_FILE_BYTES);
    if (oversized || mem->disk_lines > threshold) {
        if (memory_compact(mem) != 0) {
            fprintf(stderr, "memory: failed to compact %s\n", mem->path);
        }
    }
}

int memory_append_turn(struct memory *mem, const cJSON *turn_messages) {
    if (!mem || !cJSON_IsArray(turn_messages)) return -1;
    int count = cJSON_GetArraySize(turn_messages);
    if (count <= 0) return -1;
    for (int i = 0; i < count; i++) {
        cJSON *item = cJSON_GetArrayItem(turn_messages, i);
        if (!valid_message(item)) return -1;
    }

    size_t buflen = 0;
    size_t bufcap = 256;
    char *buf = (char *)malloc(bufcap);
    if (!buf) return -1;
    buf[0] = '\0';

    for (int i = 0; i < count; i++) {
        cJSON *item = cJSON_GetArrayItem(turn_messages, i);
        char *printed = cJSON_PrintUnformatted(item);
        if (!printed) {
            free(buf);
            return -1;
        }
        size_t plen = strlen(printed);
        if (plen > MEMORY_MAX_MESSAGE_BYTES) {
            cJSON_free(printed);
            free(buf);
            return -1;
        }
        if (buflen + plen + 2 > bufcap) {
            size_t newcap = (buflen + plen + 2) * 2;
            char *nbuf = (char *)realloc(buf, newcap);
            if (!nbuf) {
                cJSON_free(printed);
                free(buf);
                return -1;
            }
            buf = nbuf;
            bufcap = newcap;
        }
        memcpy(buf + buflen, printed, plen);
        buflen += plen;
        buf[buflen++] = '\n';
        buf[buflen] = '\0';
        cJSON_free(printed);
    }

    FILE *f = fopen(mem->path, "ab");
    if (!f) {
        free(buf);
        return -1;
    }
    size_t written = fwrite(buf, 1, buflen, f);
    int flush_rc = fflush(f);
    int close_rc = fclose(f);
    free(buf);
    if (written != buflen || flush_rc != 0 || close_rc != 0) return -1;

    mem->disk_lines += (size_t)count;
    for (int i = 0; i < count; i++) {
        cJSON *copy = cJSON_Duplicate(cJSON_GetArrayItem(turn_messages, i), 1);
        if (!copy) return -1;
        cJSON_AddItemToArray(mem->history, copy);
    }
    trim_history(mem->history, mem->max_history_messages);
    maybe_compact(mem);
    return 0;
}

int memory_clear(struct memory *mem) {
    if (!mem) return -1;
    FILE *f = fopen(mem->path, "wb");
    if (!f) return -1;
    if (fclose(f) != 0) return -1;
    cJSON_Delete(mem->history);
    mem->history = cJSON_CreateArray();
    mem->disk_lines = 0;
    return mem->history ? 0 : -1;
}
