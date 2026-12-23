#include "extension/memory.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "utils/fs_util.h"
#include "utils/json_size.h"

#define MEMORY_MAX_FILE_BYTES (4 * 1024 * 1024)
#define MEMORY_LOAD_TAIL_BYTES (8 * 1024 * 1024)
#define MEMORY_MAX_MESSAGE_BYTES (8UL * 1024UL * 1024UL)
#define MEMORY_MAX_HISTORY_BYTES (8UL * 1024UL * 1024UL)
#define MEMORY_COMPACT_SUMMARY_MAX_BYTES (8UL * 1024UL)
#define MEMORY_NAME_MAX 200

struct memory {
    char *path;
    int max_history_messages;
    cJSON *history;
    size_t disk_lines;
    int sync_dirty;
};

static int valid_message(const cJSON *item) {
    if (!cJSON_IsObject(item)) return 0;
    const cJSON *role = cJSON_GetObjectItemCaseSensitive(item, "role");
    if (!cJSON_IsString(role) || !role->valuestring) return 0;
    return strcmp(role->valuestring, "user") == 0 ||
           strcmp(role->valuestring, "assistant") == 0 ||
           strcmp(role->valuestring, "tool") == 0;
}

static int role_is(const cJSON *msg, const char *role) {
    const cJSON *r = cJSON_GetObjectItemCaseSensitive(msg, "role");
    return cJSON_IsString(r) && strcmp(r->valuestring, role) == 0;
}

struct pending_group {
    int msg_index;
    char **ids;
    int *matched;
    int count;
};

static void pending_clear(struct pending_group *pg) {
    if (pg->ids) {
        for (int i = 0; i < pg->count; i++) free(pg->ids[i]);
        free(pg->ids);
    }
    free(pg->matched);
    memset(pg, 0, sizeof(*pg));
    pg->msg_index = -1;
}

static void pending_rollback(cJSON *out, struct pending_group *pg) {
    if (pg->msg_index >= 0) {
        while (cJSON_GetArraySize(out) > pg->msg_index) {
            cJSON_DeleteItemFromArray(out, pg->msg_index);
        }
    }
    pending_clear(pg);
}

/* Rebuild a valid conversation prefix: starts with user, drops orphan tools/bad tool groups. */
static cJSON *normalize_history(cJSON *old) {
    cJSON *out = cJSON_CreateArray();
    if (!out) return NULL;
    struct pending_group pg;
    memset(&pg, 0, sizeof(pg));
    pg.msg_index = -1;

    while (cJSON_GetArraySize(old) > 0) {
        cJSON *msg = cJSON_DetachItemFromArray(old, 0);
        if (!valid_message(msg)) {
            cJSON_Delete(msg);
            continue;
        }
        int is_user = role_is(msg, "user");
        int is_asst = role_is(msg, "assistant");
        int is_tool = role_is(msg, "tool");

        if (pg.msg_index >= 0) {
            if (is_tool) {
                const cJSON *tid = cJSON_GetObjectItemCaseSensitive(msg, "tool_call_id");
                int found = -1;
                if (cJSON_IsString(tid) && tid->valuestring) {
                    for (int i = 0; i < pg.count; i++) {
                        if (!pg.matched[i] && strcmp(pg.ids[i], tid->valuestring) == 0) {
                            found = i;
                            break;
                        }
                    }
                }
                if (found < 0) {
                    cJSON_Delete(msg);
                    continue;
                }
                pg.matched[found] = 1;
                cJSON_AddItemToArray(out, msg);
                int all = 1;
                for (int i = 0; i < pg.count; i++) {
                    if (!pg.matched[i]) all = 0;
                }
                if (all) pending_clear(&pg);
                continue;
            }
            pending_rollback(out, &pg);
        }

        if (cJSON_GetArraySize(out) == 0 && !is_user) {
            cJSON_Delete(msg);
            continue;
        }
        if (is_tool) {
            cJSON_Delete(msg);
            continue;
        }
        if (is_asst) {
            cJSON *calls = cJSON_GetObjectItemCaseSensitive(msg, "tool_calls");
            if (cJSON_IsArray(calls) && cJSON_GetArraySize(calls) > 0) {
                int cc = cJSON_GetArraySize(calls);
                char **ids = (char **)calloc((size_t)cc, sizeof(char *));
                int *matched = (int *)calloc((size_t)cc, sizeof(int));
                int ok = ids && matched;
                for (int i = 0; ok && i < cc; i++) {
                    cJSON *call = cJSON_GetArrayItem(calls, i);
                    cJSON *id = cJSON_IsObject(call) ? cJSON_GetObjectItemCaseSensitive(call, "id") : NULL;
                    if (!cJSON_IsString(id) || !id->valuestring || !id->valuestring[0]) {
                        ok = 0;
                        break;
                    }
                    ids[i] = strdup(id->valuestring);
                    if (!ids[i]) ok = 0;
                }
                if (!ok) {
                    if (ids) {
                        for (int i = 0; i < cc; i++) free(ids[i]);
                    }
                    free(ids);
                    free(matched);
                    cJSON_Delete(msg);
                    continue;
                }
                pg.msg_index = cJSON_GetArraySize(out);
                pg.ids = ids;
                pg.matched = matched;
                pg.count = cc;
                cJSON_AddItemToArray(out, msg);
                continue;
            }
        }
        cJSON_AddItemToArray(out, msg);
    }
    if (pg.msg_index >= 0) pending_rollback(out, &pg);
    cJSON_Delete(old);
    return out;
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
        drop_idx = n - max_messages;
    }
    for (int i = 0; i < drop_idx; i++) {
        cJSON_DeleteItemFromArray(history, 0);
    }
}

static void trim_history_bytes(cJSON *history) {
    int n = cJSON_GetArraySize(history);
    if (n <= 1) return;
    size_t *sizes = (size_t *)calloc((size_t)n, sizeof(size_t));
    if (!sizes) return;
    size_t total = 0;
    for (int i = 0; i < n; i++) {
        char *printed = cJSON_PrintUnformatted(cJSON_GetArrayItem(history, i));
        if (printed) {
            sizes[i] = strlen(printed) + 1;
            total += sizes[i];
            cJSON_free(printed);
        }
    }
    while (total > MEMORY_MAX_HISTORY_BYTES && cJSON_GetArraySize(history) > 1) {
        int cur = cJSON_GetArraySize(history);
        int next_user = -1;
        for (int i = 1; i < cur; i++) {
            if (role_is(cJSON_GetArrayItem(history, i), "user")) {
                next_user = i;
                break;
            }
        }
        if (next_user < 0) break;
        for (int i = 0; i < next_user; i++) {
            if (total >= sizes[i]) total -= sizes[i];
            else total = 0;
            cJSON_DeleteItemFromArray(history, 0);
        }
        memmove(sizes, sizes + next_user, (size_t)(cur - next_user) * sizeof(size_t));
    }
    free(sizes);
}

static int key_char_safe(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
}

static char *encode_component(const char *key) {
    static const char hex[] = "0123456789ABCDEF";
    size_t n = strlen(key);
    char *out = (char *)malloc(n * 3 + 1);
    if (!out) return NULL;
    size_t pos = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)key[i];
        if (key_char_safe(c)) {
            out[pos++] = (char)c;
        } else {
            out[pos++] = '%';
            out[pos++] = hex[c >> 4];
            out[pos++] = hex[c & 0x0F];
        }
    }
    out[pos] = '\0';
    if (pos <= MEMORY_NAME_MAX) return out;

    uint64_t hash = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) {
        hash ^= (unsigned char)key[i];
        hash *= 1099511628211ULL;
    }
    char suffix[32];
    /* '~' is never emitted by key_char_safe, so hashed names cannot collide with un-truncated names. */
    snprintf(suffix, sizeof(suffix), "~%016llx", (unsigned long long)hash);
    size_t suffix_len = strlen(suffix);
    size_t keep = MEMORY_NAME_MAX - suffix_len;
    char *bounded = (char *)malloc(keep + suffix_len + 1);
    if (!bounded) {
        free(out);
        return NULL;
    }
    memcpy(bounded, out, keep);
    memcpy(bounded + keep, suffix, suffix_len + 1);
    free(out);
    return bounded;
}

static char *build_path(const char *sessions_dir, const char *session_key) {
    if (fs_mkdir_p(sessions_dir) != 0) return NULL;
    char *safe = encode_component(session_key);
    if (!safe) return NULL;
    size_t total = strlen(sessions_dir) + 1 + strlen(safe) + 6 + 1;
    char *path = (char *)malloc(total);
    if (path) snprintf(path, total, "%s/%s.jsonl", sessions_dir, safe);
    free(safe);
    return path;
}

struct memory *memory_create(const char *sessions_dir, const char *session_key, int max_history_messages) {
    if (!sessions_dir || !sessions_dir[0] || !session_key || !session_key[0]) return NULL;
    struct memory *mem = (struct memory *)calloc(1, sizeof(*mem));
    if (!mem) return NULL;
    mem->max_history_messages = max_history_messages > 0 ? max_history_messages : 1;
    mem->path = build_path(sessions_dir, session_key);
    mem->history = cJSON_CreateArray();
    if (!mem->path || !mem->history) {
        memory_destroy(mem);
        return NULL;
    }

    int fd = open(mem->path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT) return mem;
        memory_destroy(mem);
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        memory_destroy(mem);
        return NULL;
    }
    FILE *f = fdopen(fd, "rb");
    if (!f) {
        close(fd);
        memory_destroy(mem);
        return NULL;
    }
    int skip_partial = 0;
    if (st.st_size > (off_t)MEMORY_LOAD_TAIL_BYTES) {
        off_t offset = st.st_size - (off_t)MEMORY_LOAD_TAIL_BYTES;
        if (fseek(f, offset - 1, SEEK_SET) != 0) {
            fclose(f);
            memory_destroy(mem);
            return NULL;
        }
        int prev = fgetc(f);
        if (prev != '\n') {
            /* Scan backward to the start of the straddling line so valid large lines are not dropped. */
            off_t min_off = offset > (off_t)MEMORY_MAX_MESSAGE_BYTES
                                ? offset - (off_t)MEMORY_MAX_MESSAGE_BYTES
                                : 0;
            off_t scan = offset;
            char buf[4096];
            int found_nl = 0;
            while (scan > min_off) {
                size_t step = (size_t)(scan - min_off);
                if (step > sizeof(buf)) step = sizeof(buf);
                scan -= (off_t)step;
                if (fseek(f, scan, SEEK_SET) != 0) break;
                size_t got = fread(buf, 1, step, f);
                if (got == 0) break;
                for (size_t i = got; i > 0; i--) {
                    if (buf[i - 1] == '\n') {
                        offset = scan + (off_t)i;
                        found_nl = 1;
                        break;
                    }
                }
                if (found_nl) break;
            }
            if (!found_nl) {
                if (scan == 0) offset = 0;
                else skip_partial = 1;
            }
        }
        if (fseek(f, offset, SEEK_SET) != 0) {
            fclose(f);
            memory_destroy(mem);
            return NULL;
        }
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

    cJSON *normalized = normalize_history(mem->history);
    if (!normalized) {
        memory_destroy(mem);
        return NULL;
    }
    mem->history = normalized;
    trim_history(mem->history, mem->max_history_messages);
    trim_history_bytes(mem->history);
    return mem;
}

static void sync_history_dir(struct memory *mem) {
    mem->sync_dirty = fs_sync_parent(mem->path) != 0;
    if (mem->sync_dirty) fprintf(stderr, "memory: failed to sync parent of %s\n", mem->path);
}

void memory_destroy(struct memory *mem) {
    if (!mem) return;
    if (mem->sync_dirty) sync_history_dir(mem);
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
    size_t plen = strlen(mem->path) + 12;
    char *tmp = (char *)malloc(plen);
    if (!tmp) return -1;
    snprintf(tmp, plen, "%s.tmp.XXXXXX", mem->path);
    int fd = mkstemp(tmp);
    if (fd < 0) {
        free(tmp);
        return -1;
    }
    if (fchmod(fd, 0600) != 0) {
        close(fd);
        unlink(tmp);
        free(tmp);
        return -1;
    }
    FILE *f = fdopen(fd, "wb");
    if (!f) {
        close(fd);
        unlink(tmp);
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
    if (fflush(f) != 0 || fsync(fileno(f)) != 0) ok = 0;
    if (fclose(f) != 0) ok = 0;
    if (!ok || rename(tmp, mem->path) != 0) {
        unlink(tmp);
        free(tmp);
        return -1;
    }
    free(tmp);
    /* Rename is visible. Never roll back only the in-memory history. */
    sync_history_dir(mem);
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
    size_t measured = 0;
    for (int i = 0; i < count; i++) {
        cJSON *item = cJSON_GetArrayItem(turn_messages, i);
        if (!valid_message(item)) return -1;
        size_t sz = json_measure_bounded(item, MEMORY_MAX_HISTORY_BYTES, 0);
        if (sz > MEMORY_MAX_HISTORY_BYTES || measured > MEMORY_MAX_HISTORY_BYTES - sz) {
            return -1;
        }
        measured += sz;
        if (measured >= MEMORY_MAX_HISTORY_BYTES) return -1;
        measured++; /* newline separator */
    }

    size_t buflen = 0;
    size_t bufcap = measured + 1;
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
            size_t need = buflen + plen + 2;
            if (need > MEMORY_MAX_HISTORY_BYTES + 1) {
                cJSON_free(printed);
                free(buf);
                return -1;
            }
            char *nbuf = (char *)realloc(buf, need);
            if (!nbuf) {
                cJSON_free(printed);
                free(buf);
                return -1;
            }
            buf = nbuf;
            bufcap = need;
        }
        memcpy(buf + buflen, printed, plen);
        buflen += plen;
        buf[buflen++] = '\n';
        buf[buflen] = '\0';
        cJSON_free(printed);
    }
    if (buflen > MEMORY_MAX_HISTORY_BYTES) {
        free(buf);
        return -1;
    }

    cJSON *pending = cJSON_Duplicate(turn_messages, 1);
    int fd = pending ? open(mem->path, O_RDWR | O_CREAT | O_APPEND | O_NOFOLLOW | O_NONBLOCK, 0600) : -1;
    struct stat st;
    int ok = fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
    if (ok) {
        /* Keep an unterminated legacy record separate from the new turn. */
        char last = 0;
        if (st.st_size > 0) {
            ok = pread(fd, &last, 1, st.st_size - 1) == 1;
            if (ok && last != '\n') ok = write(fd, "\n", 1) == 1;
        }
        size_t off = 0;
        while (ok && off < buflen) {
            ssize_t n = write(fd, buf + off, buflen - off);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) ok = 0;
            else off += (size_t)n;
        }
        if (ok && fsync(fd) != 0) ok = 0;
        if (!ok && ftruncate(fd, st.st_size) != 0)
            fprintf(stderr, "memory: failed to roll back %s\n", mem->path);
    }
    if (fd >= 0 && close(fd) != 0) ok = 0;
    free(buf);
    if (!ok) {
        cJSON_Delete(pending);
        return -1;
    }
    mem->disk_lines += (size_t)count;
    while (pending->child)
        cJSON_AddItemToArray(mem->history, cJSON_DetachItemFromArray(pending, 0));
    cJSON_Delete(pending);
    trim_history(mem->history, mem->max_history_messages);
    trim_history_bytes(mem->history);
    if (mem->sync_dirty) sync_history_dir(mem);
    maybe_compact(mem);
    return 0;
}

int memory_clear(struct memory *mem) {
    if (!mem) return -1;
    int fd = open(mem->path, O_WRONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd >= 0) {
        struct stat st;
        int ok = (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
                  ftruncate(fd, 0) == 0 && fsync(fd) == 0);
        if (close(fd) != 0) ok = 0;
        if (!ok) return -1;
    } else if (errno != ENOENT) {
        return -1;
    }
    cJSON_Delete(mem->history);
    mem->history = cJSON_CreateArray();
    mem->disk_lines = 0;
    return mem->history ? 0 : -1;
}

#define MEMORY_SUMMARY_PREFIX "[Conversation summary of earlier turns]\n"

static size_t message_content_bytes(const cJSON *msg) {
    if (!cJSON_IsObject(msg)) return 0;
    size_t total = 32; /* role + JSON framing overhead */
    const cJSON *content = cJSON_GetObjectItemCaseSensitive(msg, "content");
    if (cJSON_IsString(content) && content->valuestring) {
        total += strlen(content->valuestring);
    }
    const cJSON *tcs = cJSON_GetObjectItemCaseSensitive(msg, "tool_calls");
    if (cJSON_IsArray(tcs)) {
        const cJSON *tc = NULL;
        cJSON_ArrayForEach(tc, tcs) {
            const cJSON *fn = cJSON_GetObjectItemCaseSensitive(tc, "function");
            const cJSON *name = fn ? cJSON_GetObjectItemCaseSensitive(fn, "name") : NULL;
            const cJSON *args = fn ? cJSON_GetObjectItemCaseSensitive(fn, "arguments") : NULL;
            if (cJSON_IsString(name) && name->valuestring) total += strlen(name->valuestring);
            if (cJSON_IsString(args) && args->valuestring) total += strlen(args->valuestring);
            total += 32;
        }
    }
    return total;
}

static int message_is_summary(const cJSON *msg) {
    if (!role_is(msg, "user")) return 0;
    const cJSON *content = cJSON_GetObjectItemCaseSensitive(msg, "content");
    return cJSON_IsString(content) && content->valuestring &&
           strncmp(content->valuestring, MEMORY_SUMMARY_PREFIX,
                   sizeof(MEMORY_SUMMARY_PREFIX) - 1) == 0;
}

int memory_compaction_split(const struct memory *mem, size_t max_history_bytes, int *out_split_idx) {
    if (out_split_idx) *out_split_idx = 0;
    if (!mem || !mem->history) return 0;
    int n = cJSON_GetArraySize(mem->history);
    if (n < 4) return 0;

    int count_exceeded = (mem->max_history_messages >= 6 && n >= mem->max_history_messages);
    size_t total_bytes = 0;
    if (max_history_bytes > 0) {
        for (int i = 0; i < n; i++) {
            total_bytes += message_content_bytes(cJSON_GetArrayItem(mem->history, i));
        }
    }
    int bytes_exceeded = (max_history_bytes > 0 && total_bytes >= max_history_bytes);
    if (!count_exceeded && !bytes_exceeded) return 0;

    int min_split = (count_exceeded && !bytes_exceeded) ? 4
                    : (message_is_summary(cJSON_GetArrayItem(mem->history, 0)) ? 4 : 2);
    int keep_target = mem->max_history_messages / 2;
    if (keep_target > 2) keep_target -= 2; /* reserve 2 messages for the summary pair */
    size_t bytes_keep_target = max_history_bytes / 2;

    int split_idx = -1;
    int last_user = -1;
    size_t prefix_bytes = 0;
    for (int i = 0; i < n; i++) {
        cJSON *msg = cJSON_GetArrayItem(mem->history, i);
        if (i >= min_split && role_is(msg, "user")) {
            last_user = i;
            size_t suffix_bytes = (total_bytes >= prefix_bytes) ? (total_bytes - prefix_bytes) : 0;
            int count_ok = !count_exceeded || (n - i <= keep_target);
            int bytes_ok = !bytes_exceeded || (suffix_bytes <= bytes_keep_target);
            if (count_ok && bytes_ok) {
                split_idx = i;
                break;
            }
        }
        prefix_bytes += message_content_bytes(msg);
    }
    if (split_idx < 0) split_idx = last_user;
    if (split_idx < min_split || split_idx >= n) return 0;
    if (out_split_idx) *out_split_idx = split_idx;
    return 1;
}

static size_t utf8_safe_prefix_len(const char *s, size_t len, size_t max_len) {
    if (len <= max_len) return len;
    size_t cut = max_len;
    if (cut > 0 && (((unsigned char)s[cut]) & 0xC0) == 0x80) {
        while (cut > 0 && (((unsigned char)s[cut - 1]) & 0xC0) == 0x80) {
            cut--;
        }
        if (cut > 0) cut--;
    }
    return cut;
}

static int append_bounded(char **buf, size_t *len, size_t *cap, size_t max_bytes,
                          const char *src, size_t n) {
    if (n == 0 || *len >= max_bytes) return 0;
    size_t avail = max_bytes - *len;
    if (n > avail) n = utf8_safe_prefix_len(src, n, avail);
    if (n == 0) return 0;
    if (*len + n + 1 > *cap) {
        size_t ncap = *cap ? *cap * 2 : 512;
        while (ncap < *len + n + 1) ncap *= 2;
        char *grown = (char *)realloc(*buf, ncap);
        if (!grown) return -1;
        *buf = grown;
        *cap = ncap;
    }
    memcpy(*buf + *len, src, n);
    *len += n;
    (*buf)[*len] = '\0';
    return 0;
}

char *memory_format_prefix(const struct memory *mem, int count, size_t max_bytes) {
    if (!mem || !mem->history || count <= 0) return NULL;
    int n = cJSON_GetArraySize(mem->history);
    if (count > n) count = n;
    if (max_bytes < 256) max_bytes = 256;

    char *buf = (char *)malloc(512);
    if (!buf) return NULL;
    buf[0] = '\0';
    size_t len = 0;
    size_t cap = 512;

    for (int i = 0; i < count && len < max_bytes; i++) {
        cJSON *msg = cJSON_GetArrayItem(mem->history, i);
        const cJSON *role = cJSON_GetObjectItemCaseSensitive(msg, "role");
        const cJSON *content = cJSON_GetObjectItemCaseSensitive(msg, "content");
        const cJSON *tcs = cJSON_GetObjectItemCaseSensitive(msg, "tool_calls");
        const char *rstr = (cJSON_IsString(role) && role->valuestring) ? role->valuestring : "unknown";

        if (append_bounded(&buf, &len, &cap, max_bytes, rstr, strlen(rstr)) != 0 ||
            append_bounded(&buf, &len, &cap, max_bytes, ": ", 2) != 0) {
            free(buf);
            return NULL;
        }
        if (cJSON_IsString(content) && content->valuestring && content->valuestring[0]) {
            size_t clen = utf8_safe_prefix_len(content->valuestring,
                                               strlen(content->valuestring), 2048);
            if (append_bounded(&buf, &len, &cap, max_bytes, content->valuestring, clen) != 0) {
                free(buf);
                return NULL;
            }
        } else if (cJSON_IsArray(tcs) && cJSON_GetArraySize(tcs) > 0) {
            static const char tag[] = "[tool_calls]";
            if (append_bounded(&buf, &len, &cap, max_bytes, tag, sizeof(tag) - 1) != 0) {
                free(buf);
                return NULL;
            }
        }
        if (append_bounded(&buf, &len, &cap, max_bytes, "\n", 1) != 0) {
            free(buf);
            return NULL;
        }
    }
    return buf;
}

int memory_apply_compaction(struct memory *mem, int split_idx, const char *summary,
                            size_t max_summary_bytes) {
    if (!mem || !mem->history || !summary || !summary[0]) return -1;
    int n = cJSON_GetArraySize(mem->history);
    if (split_idx < 2 || split_idx > n) return -1;

    size_t limit = max_summary_bytes;
    if (limit == 0 || limit > MEMORY_COMPACT_SUMMARY_MAX_BYTES) {
        limit = MEMORY_COMPACT_SUMMARY_MAX_BYTES;
    } else if (limit < 256) {
        limit = 256;
    }

    static const char prefix[] = MEMORY_SUMMARY_PREFIX;
    size_t plen = sizeof(prefix) - 1;
    size_t slen = utf8_safe_prefix_len(summary, strlen(summary), limit);
    if (slen == 0) return -1;
    char *ucontent = (char *)malloc(plen + slen + 1);
    if (!ucontent) return -1;
    memcpy(ucontent, prefix, plen);
    memcpy(ucontent + plen, summary, slen);
    ucontent[plen + slen] = '\0';

    cJSON *next = cJSON_CreateArray();
    cJSON *u = cJSON_CreateObject();
    cJSON *a = cJSON_CreateObject();
    if (!next || !u || !a) {
        free(ucontent);
        cJSON_Delete(next);
        cJSON_Delete(u);
        cJSON_Delete(a);
        return -1;
    }
    cJSON_AddStringToObject(u, "role", "user");
    cJSON_AddStringToObject(u, "content", ucontent);
    free(ucontent);
    cJSON_AddItemToArray(next, u);

    cJSON_AddStringToObject(a, "role", "assistant");
    cJSON_AddStringToObject(a, "content",
                            "Understood. I will use this summary as context for our conversation.");
    cJSON_AddItemToArray(next, a);

    for (int i = split_idx; i < n; i++) {
        cJSON *dup = cJSON_Duplicate(cJSON_GetArrayItem(mem->history, i), 1);
        if (!dup) {
            cJSON_Delete(next);
            return -1;
        }
        cJSON_AddItemToArray(next, dup);
    }

    cJSON *old_history = mem->history;
    mem->history = next;
    trim_history(mem->history, mem->max_history_messages);
    trim_history_bytes(mem->history);
    if (memory_compact(mem) != 0) {
        fprintf(stderr, "memory: failed to persist compacted history to %s\n", mem->path);
        cJSON_Delete(mem->history);
        mem->history = old_history;
        return -1;
    }
    cJSON_Delete(old_history);
    return 0;
}

int memory_emergency_drop(struct memory *mem) {
    if (!mem || !mem->history) return 0;
    int n = cJSON_GetArraySize(mem->history);
    if (n <= 0) return 0;

    int target = n / 2;
    if (target < 1) target = 1;
    int drop_idx = -1;
    for (int i = target; i < n; i++) {
        if (role_is(cJSON_GetArrayItem(mem->history, i), "user")) {
            drop_idx = i;
            break;
        }
    }
    if (drop_idx < 0) {
        for (int i = target - 1; i >= 1; i--) {
            if (role_is(cJSON_GetArrayItem(mem->history, i), "user")) {
                drop_idx = i;
                break;
            }
        }
    }
    if (drop_idx < 0) {
        /* Single oversized turn in history: clear all prior history so current turn can retry. */
        drop_idx = n;
    }
    cJSON *next = cJSON_CreateArray();
    if (!next) return 0;
    for (int i = drop_idx; i < n; i++) {
        cJSON *dup = cJSON_Duplicate(cJSON_GetArrayItem(mem->history, i), 1);
        if (!dup) {
            cJSON_Delete(next);
            return 0;
        }
        cJSON_AddItemToArray(next, dup);
    }
    cJSON *old_history = mem->history;
    mem->history = next;
    if (memory_compact(mem) != 0) {
        fprintf(stderr, "memory: failed to persist emergency drop to %s\n", mem->path);
        cJSON_Delete(mem->history);
        mem->history = old_history;
        return 0;
    }
    cJSON_Delete(old_history);
    return 1;
}
