#include "provider/provider.h"

#include <stddef.h>

int provider_chat_async(struct provider *p, const cJSON *messages, const cJSON *tools,
                        provider_done_fn done, void *userdata) {
    if (!p || !p->ops || !p->ops->chat_async) return -1;
    return p->ops->chat_async(p, messages, tools, done, userdata);
}

void provider_destroy(struct provider *p) {
    if (p && p->ops && p->ops->destroy) p->ops->destroy(p);
}
