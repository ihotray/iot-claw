#ifndef CLAW_WECOM_H
#define CLAW_WECOM_H

#include "channel/channel.h"

struct channel *channel_create_wecom(struct mg_mgr *mgr, const struct claw_config *cfg);

#endif
