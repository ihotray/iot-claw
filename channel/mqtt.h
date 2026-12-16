#ifndef CLAW_MQTT_H
#define CLAW_MQTT_H

#include "channel/channel.h"

struct channel *channel_create_mqtt(struct mg_mgr *mgr, const struct claw_config *cfg);

#endif
