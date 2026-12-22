#ifndef CLAW_GATEWAY_H
#define CLAW_GATEWAY_H

#include <stddef.h>

#include "channel/mqtt.h"
#include "channel/wechat.h"
#include "config.h"
#include "utils/mongoose.h"

struct gateway;

struct gateway_channel_status {
    const char *name;
    int running;
};

struct gateway_hooks {
    void *ud;
    struct claw_config *cfg;
    const char *config_path;
    int *config_sync_pending;
    const char *env_api_key;
    int orig_log_level;
    size_t (*list_channels)(void *ud, struct gateway_channel_status *out, size_t max_out);
    int (*on_model_updated)(void *ud, char *err, size_t errlen);
    int (*on_reload)(void *ud, char *err, size_t errlen);
    int (*on_wechat_confirmed)(void *ud, const struct wechat_login_result *res);
    int (*on_wechat_unbind)(void *ud, char *err, size_t errlen);
    int (*skill_loaded)(void *ud, const char *id);
    int (*on_skills_changed)(void *ud, const char *id, const char **body_status, char *err, size_t errlen);
    int (*on_prompt_changed)(void *ud);
    void (*on_security_changed)(void *ud);
    int (*on_mqtt_connect)(void *ud, const struct mqtt_hermit_opts *opts,
                           mqtt_connect_cb cb, void *cb_ud, char *err, size_t errlen);
};

struct gateway *gateway_create(struct mg_mgr *mgr, const struct gateway_hooks *hooks);
void gateway_destroy(struct gateway *gw);

#endif
