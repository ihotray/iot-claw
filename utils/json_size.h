#ifndef CLAW_JSON_SIZE_H
#define CLAW_JSON_SIZE_H

#include <stddef.h>

#include "utils/cJSON.h"

#define CLAW_JSON_SIZE_MAX_DEPTH 64U

static inline size_t json_escaped_len_bounded(const char *s, size_t limit) {
    size_t n = 0;
    if (!s) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        size_t add;
        if (*p == '"' || *p == '\\') add = 2;
        else if (*p < 0x20) add = 6;
        else add = 1;
        if (add > limit - n) return limit + 1;
        n += add;
    }
    return n;
}

/* Conservative upper-bound estimate of the serialized JSON byte length. */
static inline size_t json_measure_bounded(const cJSON *item, size_t limit, unsigned depth) {
    if (!item || depth > CLAW_JSON_SIZE_MAX_DEPTH) return limit + 1;
    size_t total = 0;
    int type = item->type & 0xFF;
    if (type == cJSON_NULL) return 4;
    if (type == cJSON_False) return 5;
    if (type == cJSON_True) return 4;
    if (type == cJSON_Number) return 32;
    if (type == cJSON_String || type == cJSON_Raw) {
        if (limit < 2) return limit + 1;
        size_t n = json_escaped_len_bounded(item->valuestring ? item->valuestring : "", limit);
        if (n > limit || n > limit - 2) return limit + 1;
        return n + 2;
    }
    if (type == cJSON_Array || type == cJSON_Object) {
        if (limit < 2) return limit + 1;
        total = 2;
        int first = 1;
        for (const cJSON *child = item->child; child; child = child->next) {
            if (!first) {
                if (total >= limit) return limit + 1;
                total++;
            }
            first = 0;
            if (type == cJSON_Object) {
                size_t klen = json_escaped_len_bounded(child->string ? child->string : "",
                                                       limit - total);
                if (klen > limit - total) return limit + 1;
                total += klen;
                if (limit - total < 3) return limit + 1;
                total += 3; /* quotes and ':' */
            }
            size_t part = json_measure_bounded(child, limit - total, depth + 1);
            if (part > limit - total) return limit + 1;
            total += part;
        }
        return total;
    }
    return limit + 1;
}

#endif
