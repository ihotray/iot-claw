#include "extension/cron.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdatomic.h>
#include <math.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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
    char channel[80];
    char peer[128];
    char cron_expr[64];
    int every_sec;
    time_t next_run;
};

static int parse_cron_field(const char *field, int min_v, int max_v, int is_dow, uint64_t *mask) {
    if (!field || !field[0] || !mask) return -1;
    uint64_t bits = 0;
    const char *p = field;
    for (;;) {
        int lo = min_v;
        int hi = max_v;
        int step = 1;
        if (*p == '*') {
            p++;
        } else {
            if (!isdigit((unsigned char)*p)) return -1;
            char *end = NULL;
            long v1 = strtol(p, &end, 10);
            if (end == p || v1 < min_v || v1 > (is_dow ? 7 : max_v)) return -1;
            lo = (int)v1;
            p = end;
            if (*p == '-') {
                p++;
                if (!isdigit((unsigned char)*p)) return -1;
                long v2 = strtol(p, &end, 10);
                if (end == p || v2 < min_v || v2 > (is_dow ? 7 : max_v)) return -1;
                hi = (int)v2;
                p = end;
                if (lo > hi) return -1;
            } else {
                hi = lo;
            }
        }
        if (*p == '/') {
            p++;
            if (!isdigit((unsigned char)*p)) return -1;
            char *end = NULL;
            long st = strtol(p, &end, 10);
            if (end == p || st < 1 || st > 60) return -1;
            step = (int)st;
            p = end;
        }
        for (int v = lo; v <= hi; v += step) {
            int bit = (is_dow && v == 7) ? 0 : v;
            if (bit < min_v || bit > max_v) return -1;
            bits |= (1ULL << bit);
        }
        if (*p == ',') {
            p++;
            if (!*p) return -1;
            continue;
        }
        if (*p != '\0') return -1;
        break;
    }
    if (bits == 0) return -1;
    *mask = bits;
    return 0;
}

time_t cron_expr_next(const char *expr, time_t after) {
    if (!expr || !expr[0]) return (time_t)-1;
    char copy[64];
    if (strlen(expr) >= sizeof(copy)) return (time_t)-1;
    snprintf(copy, sizeof(copy), "%s", expr);

    char *fields[5];
    int nf = 0;
    char *p = copy;
    while (*p && nf < 5) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        fields[nf++] = p;
        while (*p && !isspace((unsigned char)*p)) p++;
        if (*p) *p++ = '\0';
    }
    while (*p && isspace((unsigned char)*p)) p++;
    if (nf != 5 || *p != '\0') return (time_t)-1;

    uint64_t m_min = 0, m_hour = 0, m_dom = 0, m_mon = 0, m_dow = 0;
    if (parse_cron_field(fields[0], 0, 59, 0, &m_min) != 0 ||
        parse_cron_field(fields[1], 0, 23, 0, &m_hour) != 0 ||
        parse_cron_field(fields[2], 1, 31, 0, &m_dom) != 0 ||
        parse_cron_field(fields[3], 1, 12, 0, &m_mon) != 0 ||
        parse_cron_field(fields[4], 0, 6, 1, &m_dow) != 0) {
        return (time_t)-1;
    }
    int dom_wild = strcmp(fields[2], "*") == 0;
    int dow_wild = strcmp(fields[4], "*") == 0;

    struct tm after_tm;
    int have_after_tm = (localtime_r(&after, &after_tm) != NULL);

    time_t t, limit;
    if (after < 0 || __builtin_add_overflow(after, 60 - after % 60, &t)) return (time_t)-1;
    if (__builtin_add_overflow(after, 4 * 366 * 86400, &limit))
        limit = sizeof(time_t) == 4 ? INT32_MAX : INT64_MAX;
    while (t <= limit) {
        struct tm tm_v;
        if (!localtime_r(&t, &tm_v)) return (time_t)-1;
        if (!(m_mon & (1ULL << (tm_v.tm_mon + 1)))) {
            tm_v.tm_mon += 1;
            tm_v.tm_mday = 1;
            tm_v.tm_hour = 0;
            tm_v.tm_min = 0;
            tm_v.tm_sec = 0;
            tm_v.tm_isdst = -1;
            time_t nt = mktime(&tm_v);
            if (nt <= t) {
                if (__builtin_add_overflow(t, 86400, &t)) return (time_t)-1;
            } else t = nt;
            continue;
        }
        int dom_ok = (m_dom & (1ULL << tm_v.tm_mday)) != 0;
        int dow_ok = (m_dow & (1ULL << tm_v.tm_wday)) != 0;
        int day_ok = (!dom_wild && !dow_wild) ? (dom_ok || dow_ok) : (dom_ok && dow_ok);
        if (!day_ok) {
            tm_v.tm_mday += 1;
            tm_v.tm_hour = 0;
            tm_v.tm_min = 0;
            tm_v.tm_sec = 0;
            tm_v.tm_isdst = -1;
            time_t nt = mktime(&tm_v);
            if (nt <= t) {
                if (__builtin_add_overflow(t, 86400, &t)) return (time_t)-1;
            } else t = nt;
            continue;
        }
        if (!(m_hour & (1ULL << tm_v.tm_hour))) {
            tm_v.tm_hour += 1;
            tm_v.tm_min = 0;
            tm_v.tm_sec = 0;
            tm_v.tm_isdst = -1;
            time_t nt = mktime(&tm_v);
            if (nt <= t) {
                if (__builtin_add_overflow(t, 3600, &t)) return (time_t)-1;
            } else t = nt;
            continue;
        }
        if (!(m_min & (1ULL << tm_v.tm_min))) {
            if (__builtin_add_overflow(t, 60, &t)) return (time_t)-1;
            continue;
        }
        /* Avoid double-firing the same local wall-clock minute on DST fall-back. */
        if (have_after_tm && after_tm.tm_isdst > 0 && tm_v.tm_isdst == 0 &&
            tm_v.tm_year == after_tm.tm_year && tm_v.tm_mon == after_tm.tm_mon &&
            tm_v.tm_mday == after_tm.tm_mday && tm_v.tm_hour == after_tm.tm_hour &&
            tm_v.tm_min == after_tm.tm_min) {
            if (__builtin_add_overflow(t, 60, &t)) return (time_t)-1;
            continue;
        }
        return t;
    }
    return (time_t)-1;
}

struct cron_store {
    pthread_mutex_t mu;
    char dir_path[640];
    char file_path[704];
    struct cron_job jobs[CRON_MAX_JOBS];
    size_t count;
    unsigned long next_seq;
    int save_dirty;
    int sync_dirty;
    int load_failed;
};

/* A completed rename is already visible. Retry the durability barrier without
 * rolling memory back to an older generation or dispatching the job again. */
static void sync_jobs_locked(struct cron_store *s) {
    if (fs_sync_parent(s->file_path) == 0 && fs_sync_parent(s->dir_path) == 0) {
        s->sync_dirty = 0;
    } else {
        if (!s->sync_dirty) MG_ERROR(("cron: directory sync failed, will retry"));
        s->sync_dirty = 1;
    }
}

static int save_jobs_locked(struct cron_store *s) {
    if (s->load_failed || fs_mkdir_p(s->dir_path) != 0) return -1;
    cJSON *arr = cJSON_CreateArray();
    if (!arr) return -1;
    for (size_t i = 0; i < s->count; i++) {
        cJSON *obj = cJSON_CreateObject();
        const struct cron_job *j = &s->jobs[i];
        if (!obj || !cJSON_AddStringToObject(obj, "id", j->id) ||
            !cJSON_AddStringToObject(obj, "name", j->name) ||
            !cJSON_AddStringToObject(obj, "prompt", j->prompt) ||
            !cJSON_AddStringToObject(obj, "channel", j->channel) ||
            (j->peer[0] && !cJSON_AddStringToObject(obj, "peer", j->peer)) ||
            (j->cron_expr[0] && !cJSON_AddStringToObject(obj, "cron_expr", j->cron_expr)) ||
            !cJSON_AddNumberToObject(obj, "every_sec", j->every_sec) ||
            !cJSON_AddNumberToObject(obj, "next_run", (double)j->next_run) ||
            !cJSON_AddItemToArray(arr, obj)) {
            cJSON_Delete(obj);
            cJSON_Delete(arr);
            return -1;
        }
    }
    char *json = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (!json) return -1;

    char tmp[768];
    snprintf(tmp, sizeof(tmp), "%s.tmp.XXXXXX", s->file_path);
    int fd = mkstemp(tmp);
    FILE *f = fd < 0 ? NULL : fdopen(fd, "wb");
    if (!f) {
        if (fd >= 0) { close(fd); unlink(tmp); }
        free(json);
        return -1;
    }
    size_t len = strlen(json);
    int ok = len < CRON_MAX_FILE_BYTES && (fwrite(json, 1, len, f) == len && fputc('\n', f) != EOF);
    if (fflush(f) != 0 || fsync(fd) != 0) ok = 0;
    if (fclose(f) != 0) ok = 0;
    free(json);
    if (!ok || rename(tmp, s->file_path) != 0) {
        unlink(tmp);
        return -1;
    }
    sync_jobs_locked(s);
    s->save_dirty = 0;
    return 0;
}

static void load_jobs_locked(struct cron_store *s) {
    int fd = open(s->file_path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0 && errno == ENOENT) return;
    s->load_failed = 1; /* An unreadable or incomplete store must never be overwritten. */
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size > CRON_MAX_FILE_BYTES) {
        close(fd);
        return;
    }
    size_t sz = (size_t)st.st_size;
    char *buf = (char *)malloc(sz + 1);
    if (!buf) {
        close(fd);
        return;
    }
    size_t off = 0;
    while (off < sz) {
        ssize_t n = read(fd, buf + off, sz - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        off += (size_t)n;
    }
    close(fd);
    if (off != sz || memchr(buf, 0, sz)) {
        free(buf);
        return;
    }
    buf[sz] = '\0';

    cJSON *arr = cJSON_ParseWithLengthOpts(buf, sz + 1, NULL, 1);
    free(buf);
    if (!cJSON_IsArray(arr)) {
        cJSON_Delete(arr);
        return;
    }
    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, arr) {
        if (!cJSON_IsObject(item)) continue;
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(item, "id");
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(item, "name");
        const cJSON *prompt = cJSON_GetObjectItemCaseSensitive(item, "prompt");
        const cJSON *ch = cJSON_GetObjectItemCaseSensitive(item, "channel");
        const cJSON *peer = cJSON_GetObjectItemCaseSensitive(item, "peer");
        const cJSON *cexpr = cJSON_GetObjectItemCaseSensitive(item, "cron_expr");
        const cJSON *every = cJSON_GetObjectItemCaseSensitive(item, "every_sec");
        const cJSON *next_r = cJSON_GetObjectItemCaseSensitive(item, "next_run");
        if (!cJSON_IsString(id) || !id->valuestring || !id->valuestring[0] ||
            !cJSON_IsString(prompt) || !prompt->valuestring || !prompt->valuestring[0] ||
            !cJSON_IsString(ch) || !ch->valuestring[0] ||
            (peer && !cJSON_IsString(peer)) || (cexpr && !cJSON_IsString(cexpr)) ||
            !cJSON_IsNumber(next_r)) {
            continue;
        }
        if (strlen(id->valuestring) >= sizeof(s->jobs[0].id) ||
            strlen(prompt->valuestring) >= sizeof(s->jobs[0].prompt) ||
            (cJSON_IsString(name) && name->valuestring &&
             strlen(name->valuestring) >= sizeof(s->jobs[0].name)) ||
            (cJSON_IsString(ch) && ch->valuestring &&
             strlen(ch->valuestring) >= sizeof(s->jobs[0].channel)) ||
            (cJSON_IsString(peer) && peer->valuestring &&
             strlen(peer->valuestring) >= sizeof(s->jobs[0].peer)) ||
            (cJSON_IsString(cexpr) && cexpr->valuestring && cexpr->valuestring[0] &&
             strlen(cexpr->valuestring) >= sizeof(s->jobs[0].cron_expr))) {
            fprintf(stderr, "cron: skipping oversized job entry\n");
            continue;
        }
        double interval = every ? cJSON_GetNumberValue(every) : 0;
        double due = cJSON_GetNumberValue(next_r);
        if (!isfinite(interval) || floor(interval) != interval ||
            (interval != 0 && (interval < CRON_MIN_EVERY_SEC || interval > CRON_MAX_DELAY_SEC)) ||
            !isfinite(due) || due < 0 || floor(due) != due ||
            due >= (sizeof(time_t) == 4 ? 0x1p31 : 0x1p63)) continue;
        int duplicate = 0;
        for (size_t k = 0; k < s->count; k++)
            if (strcmp(id->valuestring, s->jobs[k].id) == 0) duplicate = 1;
        if (duplicate) continue;
        if (s->count >= CRON_MAX_JOBS) {
            s->count = 0;
            cJSON_Delete(arr);
            return;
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
        if (cJSON_IsString(cexpr) && cexpr->valuestring && cexpr->valuestring[0]) {
            snprintf(j->cron_expr, sizeof(j->cron_expr), "%s", cexpr->valuestring);
        }
        j->every_sec = (int)interval;
        j->next_run = (time_t)due;
        if (j->cron_expr[0]) {
            time_t now = time(NULL);
            /* Validate expression and forbid combining cron_expr with every_sec.
             * Preserve overdue next_run so missed calendar runs coalesce and fire once. */
            if (cron_expr_next(j->cron_expr, now) == (time_t)-1 || j->every_sec != 0) {
                s->count--;
                continue;
            }
        }

        if (strncmp(j->id, "job_", 4) == 0) {
            unsigned long seq = strtoul(j->id + 4, NULL, 10);
            if (seq < ULONG_MAX && seq >= s->next_seq) s->next_seq = seq + 1;
        }
    }
    s->load_failed = 0;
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
    if (store->save_dirty) (void)save_jobs_locked(store);
    if (store->sync_dirty) sync_jobs_locked(store);
    pthread_mutex_destroy(&store->mu);
    free(store);
}

int cron_store_peek_due(struct cron_store *store, time_t now, size_t *cursor, struct cron_due_job *out) {
    if (!store || !out) return 0;
    size_t start = cursor ? *cursor : 0;
    int found = 0;
    pthread_mutex_lock(&store->mu);
    if (store->save_dirty) {
        /* Retry persistence of already-dispatched in-memory state without re-triggering. */
        (void)save_jobs_locked(store);
    } else if (store->sync_dirty) {
        sync_jobs_locked(store);
    }
    for (size_t i = start; i < store->count; i++) {
        if (store->jobs[i].next_run <= now) {
            memset(out, 0, sizeof(*out));
            snprintf(out->id, sizeof(out->id), "%s", store->jobs[i].id);
            snprintf(out->name, sizeof(out->name), "%s", store->jobs[i].name);
            snprintf(out->prompt, sizeof(out->prompt), "%s", store->jobs[i].prompt);
            snprintf(out->channel, sizeof(out->channel), "%s", store->jobs[i].channel);
            snprintf(out->peer, sizeof(out->peer), "%s", store->jobs[i].peer);
            snprintf(out->cron_expr, sizeof(out->cron_expr), "%s", store->jobs[i].cron_expr);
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
    size_t idx = store->count;
    for (size_t i = 0; i < store->count; i++) {
        if (strcmp(store->jobs[i].id, id) == 0) {
            idx = i;
            break;
        }
    }
    if (idx >= store->count) {
        pthread_mutex_unlock(&store->mu);
        return -1;
    }

    size_t i = idx;
    if (store->jobs[i].cron_expr[0]) {
        time_t next = cron_expr_next(store->jobs[i].cron_expr, now);
        if (next == (time_t)-1) {
            if (i + 1 < store->count) {
                memmove(&store->jobs[i], &store->jobs[i + 1],
                        (store->count - i - 1) * sizeof(store->jobs[0]));
            }
            store->count--;
        } else {
            store->jobs[i].next_run = next;
        }
    } else if (store->jobs[i].every_sec > 0) {
        time_t next;
        int step = store->jobs[i].every_sec;
        if (__builtin_add_overflow(store->jobs[i].next_run, step, &next) ||
            (next <= now && __builtin_add_overflow(now, step, &next))) {
            /* No representable future occurrence. */
            store->jobs[i] = store->jobs[--store->count];
            goto persist;
        }
        store->jobs[i].next_run = next;
    } else {
        if (i + 1 < store->count) {
            memmove(&store->jobs[i], &store->jobs[i + 1],
                    (store->count - i - 1) * sizeof(store->jobs[0]));
        }
        store->count--;
    }
persist:
    rc = save_jobs_locked(store);
    /* Keep advanced/removed in-memory state even if persistence fails; retry via save_dirty. */
    if (rc != 0) store->save_dirty = 1;
    pthread_mutex_unlock(&store->mu);
    return rc;
}

static int cron_job_matches_scope(const struct cron_job *j, const char *channel, const char *peer) {
    if (channel && channel[0]) {
        if (strcmp(j->channel, channel) != 0) return 0;
    }
    if (peer && peer[0]) {
        if (strcmp(j->peer, peer) != 0) return 0;
    } else if (channel && channel[0]) {
        if (j->peer[0]) return 0;
    }
    return 1;
}

char *cron_store_format_list(struct cron_store *store, const char *channel, const char *peer) {
    if (!store || store->load_failed) return NULL;
    pthread_mutex_lock(&store->mu);
    size_t matched = 0;
    size_t cap = 64;
    for (size_t i = 0; i < store->count; i++) {
        const struct cron_job *j = &store->jobs[i];
        if (!cron_job_matches_scope(j, channel, peer)) continue;
        matched++;
        cap += strlen(j->id) + strlen(j->name) + strlen(j->prompt) +
               strlen(j->cron_expr) + 64;
    }
    char *out = (char *)malloc(cap);
    if (!out) {
        pthread_mutex_unlock(&store->mu);
        return NULL;
    }
    size_t len = (size_t)snprintf(out, cap, "Cron jobs (%zu):", matched);
    if (matched == 0) {
        snprintf(out + len, cap - len, " none");
        pthread_mutex_unlock(&store->mu);
        return out;
    }
    for (size_t i = 0; i < store->count; i++) {
        const struct cron_job *j = &store->jobs[i];
        if (!cron_job_matches_scope(j, channel, peer)) continue;
        char sched[96];
        if (j->cron_expr[0]) {
            snprintf(sched, sizeof(sched), "cron=%s", j->cron_expr);
        } else if (j->every_sec > 0) {
            snprintf(sched, sizeof(sched), "every=%ds", j->every_sec);
        } else {
            snprintf(sched, sizeof(sched), "once");
        }
        len += (size_t)snprintf(out + len, cap - len, "\n- %s (%s, %s): %s",
                                j->id, j->name, sched, j->prompt);
        if (len >= cap) break;
    }
    pthread_mutex_unlock(&store->mu);
    return out;
}

int cron_store_clear(struct cron_store *store, const char *channel, const char *peer) {
    if (!store || store->load_failed) return -1;
    pthread_mutex_lock(&store->mu);
    struct cron_job *backup = store->count ? (struct cron_job *)malloc(store->count * sizeof(*backup)) : NULL;
    if (store->count && !backup) {
        pthread_mutex_unlock(&store->mu);
        return -1;
    }
    if (backup) memcpy(backup, store->jobs, store->count * sizeof(*backup));
    size_t old_count = store->count;
    size_t kept = 0;
    for (size_t i = 0; i < store->count; i++) {
        if (!cron_job_matches_scope(&store->jobs[i], channel, peer)) {
            if (kept != i) store->jobs[kept] = store->jobs[i];
            kept++;
        }
    }
    size_t removed = store->count - kept;
    store->count = kept;
    int rc = (removed > 0) ? save_jobs_locked(store) : 0;
    if (rc != 0 && backup) {
        memcpy(store->jobs, backup, old_count * sizeof(*backup));
        store->count = old_count;
    }
    free(backup);
    pthread_mutex_unlock(&store->mu);
    MG_INFO(("cron: cleared %zu jobs (ch=%s peer=%s)",
             removed, channel ? channel : "*", peer ? peer : "-"));
    return rc;
}

int cron_store_clear_channel(struct cron_store *store, const char *channel) {
    if (!store || !channel || !channel[0]) return -1;
    pthread_mutex_lock(&store->mu);
    if (store->load_failed) {
        pthread_mutex_unlock(&store->mu);
        return -1;
    }
    struct cron_job *backup = store->count ? (struct cron_job *)malloc(store->count * sizeof(*backup)) : NULL;
    if (store->count && !backup) {
        pthread_mutex_unlock(&store->mu);
        return -1;
    }
    if (backup) memcpy(backup, store->jobs, store->count * sizeof(*backup));
    size_t old_count = store->count;
    size_t kept = 0;
    for (size_t i = 0; i < store->count; i++) {
        if (strcmp(store->jobs[i].channel, channel) != 0) {
            if (kept != i) store->jobs[kept] = store->jobs[i];
            kept++;
        }
    }
    size_t removed = store->count - kept;
    store->count = kept;
    int rc = (removed > 0) ? save_jobs_locked(store) : 0;
    if (rc != 0 && backup) {
        memcpy(store->jobs, backup, old_count * sizeof(*backup));
        store->count = old_count;
    }
    if (rc == 0 && store->sync_dirty) {
        sync_jobs_locked(store);
        if (store->sync_dirty) rc = -1;
    }
    free(backup);
    pthread_mutex_unlock(&store->mu);
    MG_INFO(("cron: cleared %zu jobs (ch=%s all-peers)", removed, channel));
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

    cJSON *cron_expr = cJSON_AddObjectToObject(props, "cron_expr");
    cJSON_AddStringToObject(cron_expr, "type", "string");
    cJSON_AddStringToObject(cron_expr, "description", "5-field cron expression in local time (e.g. '0 9 * * *')");

    cJSON *channel = cJSON_AddObjectToObject(props, "channel");
    cJSON_AddStringToObject(channel, "type", "string");
    cJSON_AddStringToObject(channel, "description", "Optional target channel name (wecom, wechat, mqtt, tui)");

    cJSON *peer = cJSON_AddObjectToObject(props, "peer");
    cJSON_AddStringToObject(peer, "type", "string");
    cJSON_AddStringToObject(peer, "description", "Optional peer/chat id");

    cJSON *req = cJSON_AddArrayToObject(params, "required");
    if (req) cJSON_AddItemToArray(req, cJSON_CreateString("action"));
    cJSON_AddFalseToObject(params, "additionalProperties");
    return params;
}

static char *execute_cron_tool(void *ctx, const char *args_json, int *is_error,
                               const _Atomic int *cancel) {
    struct cron_store *s = (struct cron_store *)ctx;
    /* load_failed is immutable after initialization. */
    if (!s || s->load_failed) {
        if (is_error) *is_error = 1;
        return tools_make_error_json("cron store unavailable: check cron/jobs.json");
    }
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
        const cJSON *ch_j = cJSON_GetObjectItemCaseSensitive(args, "channel");
        const cJSON *peer_j = cJSON_GetObjectItemCaseSensitive(args, "peer");
        const char *scope_ch = (cJSON_IsString(ch_j) && ch_j->valuestring) ? ch_j->valuestring : NULL;
        const char *scope_peer = (cJSON_IsString(peer_j) && peer_j->valuestring) ? peer_j->valuestring : NULL;
        cJSON *arr = cJSON_CreateArray();
        if (!arr) {
            cJSON_Delete(args);
            if (is_error) *is_error = 1;
            return tools_make_error_json("out of memory");
        }
        pthread_mutex_lock(&s->mu);
        for (size_t i = 0; i < s->count; i++) {
            if (!cron_job_matches_scope(&s->jobs[i], scope_ch, scope_peer)) continue;
            cJSON *obj = cJSON_CreateObject();
            if (!obj) continue;
            cJSON_AddStringToObject(obj, "id", s->jobs[i].id);
            cJSON_AddStringToObject(obj, "name", s->jobs[i].name);
            cJSON_AddStringToObject(obj, "prompt", s->jobs[i].prompt);
            if (s->jobs[i].channel[0]) cJSON_AddStringToObject(obj, "channel", s->jobs[i].channel);
            if (s->jobs[i].peer[0]) cJSON_AddStringToObject(obj, "peer", s->jobs[i].peer);
            if (s->jobs[i].cron_expr[0]) cJSON_AddStringToObject(obj, "cron_expr", s->jobs[i].cron_expr);
            cJSON_AddNumberToObject(obj, "every_sec", s->jobs[i].every_sec);
            cJSON_AddNumberToObject(obj, "next_run", (double)s->jobs[i].next_run);
            cJSON_AddItemToArray(arr, obj);
        }
        pthread_mutex_unlock(&s->mu);
        cJSON *res = cJSON_CreateObject();
        if (!res || !cJSON_AddItemToObject(res, "jobs", arr)) {
            cJSON_Delete(arr);
            cJSON_Delete(res);
            cJSON_Delete(args);
            if (is_error) *is_error = 1;
            return tools_make_error_json("out of memory");
        }
        char *out = cJSON_PrintUnformatted(res);
        cJSON_Delete(res);
        cJSON_Delete(args);
        if (is_error) *is_error = 0;
        return out ? out : tools_make_error_json("out of memory");
    }

    if (strcmp(action, "remove") == 0) {
        const cJSON *id_j = cJSON_GetObjectItemCaseSensitive(args, "id");
        const cJSON *ch_j = cJSON_GetObjectItemCaseSensitive(args, "channel");
        const cJSON *peer_j = cJSON_GetObjectItemCaseSensitive(args, "peer");
        const char *scope_ch = (cJSON_IsString(ch_j) && ch_j->valuestring) ? ch_j->valuestring : NULL;
        const char *scope_peer = (cJSON_IsString(peer_j) && peer_j->valuestring) ? peer_j->valuestring : NULL;
        if (!cJSON_IsString(id_j) || !id_j->valuestring || !id_j->valuestring[0]) {
            cJSON_Delete(args);
            if (is_error) *is_error = 1;
            return tools_make_error_json("cron remove requires 'id'");
        }
        int removed = 0;
        pthread_mutex_lock(&s->mu);
        for (size_t i = 0; i < s->count; i++) {
            if (strcmp(s->jobs[i].id, id_j->valuestring) == 0 &&
                cron_job_matches_scope(&s->jobs[i], scope_ch, scope_peer)) {
                struct cron_job removed_job = s->jobs[i];
                size_t old_count = s->count;
                if (i + 1 < s->count) {
                    memmove(&s->jobs[i], &s->jobs[i + 1],
                            (s->count - i - 1) * sizeof(s->jobs[0]));
                }
                s->count--;
                if (save_jobs_locked(s) != 0) {
                    if (s->count > i) {
                        memmove(&s->jobs[i + 1], &s->jobs[i],
                                (s->count - i) * sizeof(s->jobs[0]));
                    }
                    s->jobs[i] = removed_job;
                    s->count = old_count;
                    pthread_mutex_unlock(&s->mu);
                    cJSON_Delete(args);
                    if (is_error) *is_error = 1;
                    return tools_make_error_json("failed to save cron jobs");
                }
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
        const cJSON *cexpr_j = cJSON_GetObjectItemCaseSensitive(args, "cron_expr");
        const cJSON *ch_j = cJSON_GetObjectItemCaseSensitive(args, "channel");
        const cJSON *peer_j = cJSON_GetObjectItemCaseSensitive(args, "peer");

        if (!cJSON_IsString(prompt_j) || !prompt_j->valuestring || !prompt_j->valuestring[0]) {
            cJSON_Delete(args);
            if (is_error) *is_error = 1;
            return tools_make_error_json("cron add requires non-empty 'prompt'");
        }
        if (strlen(prompt_j->valuestring) >= sizeof(s->jobs[0].prompt)) {
            cJSON_Delete(args);
            if (is_error) *is_error = 1;
            return tools_make_error_json("cron prompt too long (max %zu bytes)",
                                         sizeof(s->jobs[0].prompt) - 1);
        }
        if (!cJSON_IsString(ch_j) || !ch_j->valuestring[0] ||
            (cexpr_j && (!cJSON_IsString(cexpr_j) || strlen(cexpr_j->valuestring) >= sizeof(s->jobs[0].cron_expr)))) {
            cJSON_Delete(args);
            if (is_error) *is_error = 1;
            return tools_make_error_json("invalid cron channel or expression");
        }
        if ((name_j && cJSON_IsString(name_j) && name_j->valuestring &&
             strlen(name_j->valuestring) >= sizeof(s->jobs[0].name)) ||
            (ch_j && cJSON_IsString(ch_j) && ch_j->valuestring &&
             strlen(ch_j->valuestring) >= sizeof(s->jobs[0].channel)) ||
            (peer_j && cJSON_IsString(peer_j) && peer_j->valuestring &&
             strlen(peer_j->valuestring) >= sizeof(s->jobs[0].peer))) {
            cJSON_Delete(args);
            if (is_error) *is_error = 1;
            return tools_make_error_json("cron name/channel/peer is too long");
        }
        const char *cexpr_str = (cJSON_IsString(cexpr_j) && cexpr_j->valuestring && cexpr_j->valuestring[0])
                                    ? cexpr_j->valuestring
                                    : NULL;
        int at_sec = 0;
        int every_sec = 0;
        time_t now = time(NULL);
        time_t first_run = (time_t)-1;
        if (cexpr_str) {
            first_run = cron_expr_next(cexpr_str, now);
            if (first_run == (time_t)-1) {
                cJSON_Delete(args);
                if (is_error) *is_error = 1;
                return tools_make_error_json("invalid cron_expr (expected 5 fields: min hour dom mon dow)");
            }
        } else {
            if (cJSON_IsNumber(at_j)) {
                double v = cJSON_GetNumberValue(at_j);
                if (floor(v) != v || !(v >= 1.0 && v <= (double)CRON_MAX_DELAY_SEC)) {
                    cJSON_Delete(args);
                    if (is_error) *is_error = 1;
                    return tools_make_error_json("at_sec out of range (1..%d)", CRON_MAX_DELAY_SEC);
                }
                at_sec = (int)v;
            }
            if (cJSON_IsNumber(every_j)) {
                double v = cJSON_GetNumberValue(every_j);
                if (floor(v) != v || !(v >= (double)CRON_MIN_EVERY_SEC && v <= (double)CRON_MAX_DELAY_SEC)) {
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
                return tools_make_error_json("cron add requires at_sec (>= 1), every_sec (>= %d), or cron_expr",
                                             CRON_MIN_EVERY_SEC);
            }
            if (__builtin_add_overflow(now, every_sec > 0 ? every_sec : at_sec, &first_run)) {
                cJSON_Delete(args);
                if (is_error) *is_error = 1;
                return tools_make_error_json("cron time overflow");
            }
        }

        char new_id[32];
        pthread_mutex_lock(&s->mu);
        if (cancel && atomic_load_explicit(cancel, memory_order_relaxed)) {
            pthread_mutex_unlock(&s->mu);
            cJSON_Delete(args);
            if (is_error) *is_error = 1;
            return tools_make_error_json("cron cancelled");
        }
        if (s->count >= CRON_MAX_JOBS) {
            pthread_mutex_unlock(&s->mu);
            cJSON_Delete(args);
            if (is_error) *is_error = 1;
            return tools_make_error_json("max cron jobs reached (%d)", CRON_MAX_JOBS);
        }
        int collision;
        do {
            snprintf(new_id, sizeof(new_id), "job_%lu", s->next_seq++);
            collision = 0;
            for (size_t i = 0; i < s->count; i++)
                if (strcmp(new_id, s->jobs[i].id) == 0) collision = 1;
        } while (collision);
        struct cron_job *j = &s->jobs[s->count++];
        memset(j, 0, sizeof(*j));
        snprintf(j->id, sizeof(j->id), "%s", new_id);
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
        if (cexpr_str) {
            snprintf(j->cron_expr, sizeof(j->cron_expr), "%s", cexpr_str);
        }
        j->every_sec = every_sec > 0 ? every_sec : 0;
        j->next_run = first_run;
        int saved = save_jobs_locked(s);
        if (saved != 0 && s->count > 0) {
            s->count--;
        }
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

    char *err = tools_make_error_json("unknown cron action: %s", action);
    cJSON_Delete(args);
    if (is_error) *is_error = 1;
    return err;
}

int cron_register_tool(struct tool_registry *reg, struct cron_store *store) {
    if (!reg || !store) return -1;
    cJSON *params = build_cron_parameters();
    if (!params) return -1;
    struct tool_def def = {
        .name = "cron",
        .description = "Schedule one-shot (at_sec), recurring (every_sec), or calendar (cron_expr like '0 9 * * *') prompts in workspace/cron/jobs.json.",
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
