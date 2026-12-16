#ifndef CLAW_TUI_H
#define CLAW_TUI_H

#include "channel/channel.h"

struct channel *channel_create_tui(struct mg_mgr *mgr, const struct claw_config *cfg);

#endif
