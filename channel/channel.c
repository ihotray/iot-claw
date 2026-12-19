#include "channel/channel.h"

#include <stddef.h>

void channel_set_callbacks(struct channel *ch, struct channel_callbacks cb) {
    if (ch) ch->cb = cb;
}

int channel_start(struct channel *ch) {
    if (!ch || !ch->ops || !ch->ops->start) return -1;
    return ch->ops->start(ch);
}

void channel_stop(struct channel *ch) {
    if (ch && ch->ops && ch->ops->stop) ch->ops->stop(ch);
}

void channel_destroy(struct channel *ch) {
    if (!ch) return;
    channel_stop(ch);
    if (ch->ops && ch->ops->destroy) ch->ops->destroy(ch);
}

int channel_send(struct channel *ch, const char *text, int is_error) {
    if (!ch || !ch->ops || !ch->ops->send) return -1;
    return ch->ops->send(ch, text, is_error);
}

int channel_supports_stream(const struct channel *ch) {
    return ch && ch->ops && ch->ops->send_delta != NULL;
}

int channel_send_delta(struct channel *ch, const char *delta, size_t len) {
    if (!ch || !ch->ops || !ch->ops->send_delta) return -1;
    return ch->ops->send_delta(ch, delta, len);
}

void channel_send_end(struct channel *ch) {
    if (ch && ch->ops && ch->ops->send_end) ch->ops->send_end(ch);
}

void channel_prompt(struct channel *ch) {
    if (ch && ch->ops && ch->ops->prompt) ch->ops->prompt(ch);
}

void channel_set_inbound(struct channel *ch, const char *peer) {
    if (!ch) return;
    ch->inbound_peer = peer;
    ch->in_inbound = 1;
}

void channel_clear_inbound(struct channel *ch) {
    if (!ch) return;
    ch->inbound_peer = NULL;
    ch->in_inbound = 0;
}

void channel_bind_turn(struct channel *ch) {
    if (ch && ch->ops && ch->ops->bind_turn) ch->ops->bind_turn(ch);
}

void channel_unbind_turn(struct channel *ch) {
    if (ch && ch->ops && ch->ops->unbind_turn) ch->ops->unbind_turn(ch);
}

int channel_is_running(const struct channel *ch) {
    if (!ch || !ch->ops) return 0;
    if (ch->ops->is_running) return ch->ops->is_running(ch);
    return 1;
}
