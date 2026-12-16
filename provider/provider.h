#ifndef CLAW_PROVIDER_H
#define CLAW_PROVIDER_H

#include <stddef.h>

#include "config.h"
#include "utils/cJSON.h"
#include "utils/mongoose.h"

struct provider;

typedef struct provider *(*provider_create_fn)(struct mg_mgr *mgr, const struct claw_config *cfg);

struct provider_result {
    cJSON *message;
    char *error;
};

typedef void (*provider_delta_fn)(void *userdata, const char *delta, size_t len);
typedef void (*provider_done_fn)(void *userdata, struct provider_result result);

struct provider_ops {
    const char *name;
    int (*chat_async)(struct provider *p, const cJSON *messages, const cJSON *tools,
                      provider_done_fn done, void *userdata);
    int (*chat_stream_async)(struct provider *p, const cJSON *messages, const cJSON *tools,
                             provider_delta_fn on_delta, provider_done_fn done, void *userdata);
    void (*cancel)(struct provider *p, void *userdata);
    void (*destroy)(struct provider *p);
};

struct provider {
    const struct provider_ops *ops;
    void *ctx;
};

int provider_chat_async(struct provider *p, const cJSON *messages, const cJSON *tools,
                        provider_done_fn done, void *userdata);
int provider_chat_stream_async(struct provider *p, const cJSON *messages, const cJSON *tools,
                               provider_delta_fn on_delta, provider_done_fn done, void *userdata);
void provider_cancel(struct provider *p, void *userdata);
void provider_destroy(struct provider *p);

#endif
