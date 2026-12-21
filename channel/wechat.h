#ifndef CLAW_WECHAT_H
#define CLAW_WECHAT_H

#include <signal.h>

#include "channel/channel.h"

struct wechat_login_result {
    char token[512];
    char base_url[256];
    char account_id[128];
};

struct wechat_qr_session;

typedef void (*wechat_qr_ready_fn)(void *ud, int ok, const char *qrcode,
                                   const char *qrcode_url, const char *err);
typedef void (*wechat_qr_confirmed_fn)(void *ud, const struct wechat_login_result *res);

struct channel *channel_create_wechat(struct mg_mgr *mgr, const struct claw_config *cfg);
int wechat_sync_buf_path(const char *state_dir, const char *account_id,
                         char *out, size_t out_cap);
int wechat_qr_login(const char *base_url, volatile sig_atomic_t *stop_flag,
                    struct wechat_login_result *out);
struct wechat_qr_session *wechat_qr_async_start(struct mg_mgr *mgr, const char *base_url,
                                                wechat_qr_ready_fn on_ready,
                                                wechat_qr_confirmed_fn on_confirmed,
                                                void *ud);
void wechat_qr_async_cancel(struct wechat_qr_session *sess);

#endif
