#ifndef CLAW_WECHAT_H
#define CLAW_WECHAT_H

#include <signal.h>

#include "channel/channel.h"

struct wechat_login_result {
    char token[512];
    char base_url[256];
};

struct channel *channel_create_wechat(struct mg_mgr *mgr, const struct claw_config *cfg);
int wechat_qr_login(const char *base_url, volatile sig_atomic_t *stop_flag,
                    struct wechat_login_result *out);

#endif
