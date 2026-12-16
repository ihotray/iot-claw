#ifndef CLAW_WECHAT_H
#define CLAW_WECHAT_H

#include "channel/channel.h"

struct channel *channel_create_wechat(struct mg_mgr *mgr, const struct claw_config *cfg);

#endif
