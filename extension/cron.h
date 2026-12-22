#ifndef CLAW_CRON_H
#define CLAW_CRON_H

#include <stddef.h>
#include <time.h>

#include "extension/tools.h"

#define CRON_MAX_JOBS 32

struct cron_store;

struct cron_due_job {
    char id[32];
    char name[64];
    char prompt[1024];
    char channel[80];
    char peer[128];
    char cron_expr[64];
    int every_sec;
};

struct cron_store *cron_store_create(const char *workspace);
void cron_store_destroy(struct cron_store *store);
int cron_register_tool(struct tool_registry *reg, struct cron_store *store);
time_t cron_expr_next(const char *expr, time_t after);

/* Peek next due job (next_run <= now) starting at *cursor. Advances *cursor past match. Returns 1 if found. */
int cron_store_peek_due(struct cron_store *store, time_t now, size_t *cursor, struct cron_due_job *out);
/* Mark a previously peeked due job as dispatched (deletes one-shot or advances recurring). */
int cron_store_mark_dispatched(struct cron_store *store, const char *id, time_t now);
char *cron_store_format_list(struct cron_store *store, const char *channel, const char *peer);
int cron_store_clear(struct cron_store *store, const char *channel, const char *peer);
int cron_store_clear_channel(struct cron_store *store, const char *channel);

#endif
