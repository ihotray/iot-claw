#ifndef CLAW_MQTT_H
#define CLAW_MQTT_H

#include <stddef.h>

#include "channel/channel.h"

typedef void (*mqtt_connect_cb)(void *ud, int ok, const char *err);

struct mqtt_hermit_opts {
    char broker[256];       /* Original broker URI (e.g. tls://... or tcp://...) */
    char url[256];          /* Normalized Mongoose URI (mqtts://... or mqtt://...) */
    char agent_id[128];
    char username[128];
    char password[256];
    char topic_prefix[128]; /* Default "/hermit/diag", without trailing '/' */
    int qos;                /* 0 or 1 */
    int timeout_seconds;    /* 0 = no auto-disconnect */
    const char *tls_ca;     /* Optional PEM buffer (copied by channel_create_mqtt_hermit) */
    size_t tls_ca_len;
    const char *tls_cert;   /* Optional client cert PEM buffer */
    size_t tls_cert_len;
    const char *tls_key;    /* Optional client key PEM buffer */
    size_t tls_key_len;
};

struct channel *channel_create_mqtt(struct mg_mgr *mgr, const struct claw_config *cfg);
struct channel *channel_create_mqtt_hermit(struct mg_mgr *mgr, const struct mqtt_hermit_opts *opts,
                                           mqtt_connect_cb on_connect, void *on_connect_ud);
int channel_mqtt_is_idle_hermit(const struct channel *ch);

#endif
