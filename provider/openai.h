#ifndef CLAW_OPENAI_H
#define CLAW_OPENAI_H

#include <stddef.h>

#include "config.h"
#include "provider/provider.h"
#include "utils/cJSON.h"
#include "utils/mongoose.h"

struct provider *provider_create_openai(struct mg_mgr *mgr, const struct claw_config *cfg);
int provider_openai_update(struct provider *base, const struct claw_config *cfg);

char *openai_chat_url(const char *api_base);
cJSON *openai_build_request(const char *model, const cJSON *messages, const cJSON *tools);
struct provider_result openai_parse_response(int http_status, const char *body, size_t body_len);

#endif
