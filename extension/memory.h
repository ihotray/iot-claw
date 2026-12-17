#ifndef CLAW_MEMORY_H
#define CLAW_MEMORY_H

#include <stddef.h>

#include "utils/cJSON.h"

struct memory;

struct memory *memory_create(const char *sessions_dir, const char *session_key, int max_history_messages);
void memory_destroy(struct memory *mem);
const cJSON *memory_history(const struct memory *mem);
size_t memory_history_count(const struct memory *mem);
int memory_append_turn(struct memory *mem, const cJSON *turn_messages);
int memory_clear(struct memory *mem);
int memory_compaction_split(const struct memory *mem, size_t max_history_bytes, int *out_split_idx);
char *memory_format_prefix(const struct memory *mem, int count, size_t max_bytes);
int memory_apply_compaction(struct memory *mem, int split_idx, const char *summary,
                            size_t max_summary_bytes);
int memory_emergency_drop(struct memory *mem);

#endif
