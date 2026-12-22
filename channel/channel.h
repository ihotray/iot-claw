#ifndef CLAW_CHANNEL_H
#define CLAW_CHANNEL_H

#include "config.h"
#include "utils/mongoose.h"

struct channel;

typedef struct channel *(*channel_create_fn)(struct mg_mgr *mgr, const struct claw_config *cfg);

struct channel_callbacks {
    void (*on_message)(struct channel *ch, const char *text, void *ud);
    void (*on_eof)(struct channel *ch, void *ud);
    void *ud;
};

struct channel_ops {
    const char *name;
    int (*start)(struct channel *ch);
    void (*stop)(struct channel *ch);
    void (*destroy)(struct channel *ch);
    int (*send)(struct channel *ch, const char *text, int is_error);
    int (*send_delta)(struct channel *ch, const char *delta, size_t len);
    void (*send_end)(struct channel *ch);
    void (*prompt)(struct channel *ch);
    void (*bind_turn)(struct channel *ch);
    void (*unbind_turn)(struct channel *ch);
    int (*is_running)(const struct channel *ch);
};

struct channel {
    const struct channel_ops *ops;
    void *ctx;
    struct channel_callbacks cb;
    const char *inbound_peer;
    int in_inbound;
    char scope[80]; /* Immutable routing identity, including remote account. */
};

void channel_set_callbacks(struct channel *ch, struct channel_callbacks cb);
int channel_start(struct channel *ch);
void channel_stop(struct channel *ch);
void channel_destroy(struct channel *ch);
int channel_send(struct channel *ch, const char *text, int is_error);
int channel_supports_stream(const struct channel *ch);
int channel_send_delta(struct channel *ch, const char *delta, size_t len);
void channel_send_end(struct channel *ch);
void channel_prompt(struct channel *ch);
void channel_set_inbound(struct channel *ch, const char *peer);
void channel_clear_inbound(struct channel *ch);
void channel_bind_turn(struct channel *ch);
void channel_unbind_turn(struct channel *ch);
int channel_is_running(const struct channel *ch);

#endif
