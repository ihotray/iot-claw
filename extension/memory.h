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

#endif
