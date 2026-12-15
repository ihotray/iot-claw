#ifndef CLAW_OPENAI_H
#define CLAW_OPENAI_H

#include <stddef.h>

#include "config.h"
#include "provider/provider.h"
#include "utils/cJSON.h"
#include "utils/mongoose.h"

struct openai_provider;

struct openai_result {
    cJSON *message;
    char *error;
};

typedef void (*openai_done_fn)(void *userdata, struct openai_result result);

struct provider *provider_create_openai(struct mg_mgr *mgr, const struct claw_config *cfg);

struct openai_provider *openai_create(struct mg_mgr *mgr, const struct claw_config *cfg);
void openai_destroy(struct openai_provider *p);
int openai_chat_async(struct openai_provider *p, const cJSON *messages, const cJSON *tools,
                      openai_done_fn done, void *userdata);
char *openai_chat_url(const char *api_base);
cJSON *openai_build_request(const char *model, const cJSON *messages, const cJSON *tools);
struct openai_result openai_parse_response(int http_status, const char *body, size_t body_len);

#endif
