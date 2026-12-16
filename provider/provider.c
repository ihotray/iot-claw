#include "provider/provider.h"

#include <stddef.h>

int provider_chat_async(struct provider *p, const cJSON *messages, const cJSON *tools,
                        provider_done_fn done, void *userdata) {
    if (!p || !p->ops || !p->ops->chat_async) return -1;
    return p->ops->chat_async(p, messages, tools, done, userdata);
}

int provider_chat_stream_async(struct provider *p, const cJSON *messages, const cJSON *tools,
                               provider_delta_fn on_delta, provider_done_fn done, void *userdata) {
    if (!p || !p->ops) return -1;
    if (on_delta && p->ops->chat_stream_async) {
        return p->ops->chat_stream_async(p, messages, tools, on_delta, done, userdata);
    }
    if (!p->ops->chat_async) return -1;
    return p->ops->chat_async(p, messages, tools, done, userdata);
}

void provider_cancel(struct provider *p, void *userdata) {
    if (p && p->ops && p->ops->cancel) p->ops->cancel(p, userdata);
}

void provider_destroy(struct provider *p) {
    if (p && p->ops && p->ops->destroy) p->ops->destroy(p);
}
