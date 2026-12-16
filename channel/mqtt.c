#include "channel/mqtt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "utils/cJSON.h"

#define MQTT_MAX_PAYLOAD_BYTES (32 * 1024)
#define MQTT_CONNECT_TIMEOUT_MS 15000ULL

struct mqtt_channel {
    struct channel ch;
    struct mg_mgr *mgr;
    struct mqtt_config cfg;
    struct mg_connection *conn;
    struct mg_timer *timer;
    int active_keepalive;
    uint64_t connect_started;
    uint64_t ping_active;
    uint64_t pong_active;
    char inbound_reply_topic[256];
    char task_reply_topic[256];
    int connected;
    int started;
    int stopped;
};

static int mqtt_topic_matches_filter(const char *filter, const char *topic) {
    if (!filter || !topic) return 0;
    const char *f = filter;
    const char *t = topic;
    while (*f) {
        if (*f == '#') return 1;
        if (*f == '/' && f[1] == '#' && f[2] == '\0' && *t == '\0') return 1;
        if (*f == '+') {
            while (*t && *t != '/') t++;
            f++;
            if (*f == '/' && f[1] == '#' && f[2] == '\0' && *t == '\0') return 1;
            if (*f == '/' && *t == '/') {
                f++;
                t++;
            }
            continue;
        }
        if (*t != *f) return 0;
        f++;
        t++;
    }
    return *t == '\0';
}

static int mqtt_valid_reply_topic(const struct mqtt_channel *m, const char *topic) {
    if (!topic || !topic[0] || strlen(topic) >= 256) return 0;
    if (topic[0] == '$') return 0;
    for (const char *p = topic; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20 || c == 0x7F || c == '#' || c == '+') return 0;
    }
    if (m && m->cfg.req_topic[0] && mqtt_topic_matches_filter(m->cfg.req_topic, topic)) {
        return 0;
    }
    return 1;
}

static void mqtt_ev_open_cb(struct mg_connection *c, struct mqtt_channel *m) {
    (void)c;
    (void)m;
    MG_INFO(("mqtt client connection created"));
}

static void mqtt_ev_connect_cb(struct mg_connection *c, struct mqtt_channel *m) {
    if (!c->is_tls) return;
    struct mg_tls_opts opts;
    memset(&opts, 0, sizeof(opts));
    opts.name = mg_url_host(m->cfg.url);
    //opts.skip_verification = true;
    mg_tls_init(c, &opts);
}

static void mqtt_ev_error_cb(struct mg_connection *c, void *ev_data) {
    MG_ERROR(("%lu %s", c->id, ev_data ? (const char *)ev_data : "mqtt error"));
    c->is_closing = 1;
}

static void mqtt_ev_poll_cb(struct mg_connection *c, struct mqtt_channel *m) {
    uint64_t now = mg_millis();
    if (!m->connected) {
        uint64_t timeout_ms = MQTT_CONNECT_TIMEOUT_MS;
        if (m->active_keepalive > 0) {
            uint64_t ka_ms = (uint64_t)m->active_keepalive * 1000ULL;
            if (ka_ms < timeout_ms) timeout_ms = ka_ms;
            if (timeout_ms < 2000ULL) timeout_ms = 2000ULL;
        }
        if (m->connect_started && now > m->connect_started &&
            now - m->connect_started > timeout_ms) {
            MG_INFO(("mqtt connect/CONNACK timeout"));
            c->is_closing = 1;
        }
        return;
    }
    if (m->active_keepalive <= 0) return;
    uint64_t limit_ms = (uint64_t)(m->active_keepalive + 3) * 1000ULL;
    if (m->pong_active && now > m->pong_active && now - m->pong_active > limit_ms) {
        MG_INFO(("mqtt client connection timeout"));
        c->is_closing = 1;
    }
}

static void mqtt_ev_close_cb(struct mqtt_channel *m) {
    MG_INFO(("mqtt client connection closed"));
    m->conn = NULL;
    m->connected = 0;
    m->connect_started = 0;
}

static void mqtt_ev_mqtt_open_cb(struct mg_connection *c, struct mqtt_channel *m, void *ev_data) {
    uint8_t ack = ev_data ? *(uint8_t *)ev_data : 1;
    if (ack != 0) return;

    m->connected = 1;
    m->connect_started = 0;
    uint64_t now = mg_millis();
    m->ping_active = now;
    m->pong_active = now;
    MG_INFO(("connected to mqtt server: %s", m->cfg.url));

    struct mg_mqtt_opts sub_opts;
    memset(&sub_opts, 0, sizeof(sub_opts));
    sub_opts.topic = mg_str(m->cfg.req_topic);
    sub_opts.qos = (uint8_t)m->cfg.qos;
    mg_mqtt_sub(c, &sub_opts);
    MG_INFO(("subscribed to %s", m->cfg.req_topic));
}

static void mqtt_apply_server_keepalive(struct mqtt_channel *m, struct mg_mqtt_message *mm) {
    struct mg_mqtt_prop prop;
    size_t ofs = 0;
    while ((ofs = mg_mqtt_next_prop(mm, &prop, ofs)) > 0) {
        if (prop.id == MQTT_PROP_SERVER_KEEP_ALIVE) {
            m->active_keepalive = (int)prop.iv;
            uint64_t now = mg_millis();
            m->ping_active = now;
            m->pong_active = now;
            MG_INFO(("mqtt server keepalive: %d s", m->active_keepalive));
            break;
        }
    }
}

static void mqtt_ev_mqtt_cmd_cb(struct mqtt_channel *m, void *ev_data) {
    struct mg_mqtt_message *mm = (struct mg_mqtt_message *)ev_data;
    if (!mm) return;
    if (mm->cmd == MQTT_CMD_CONNACK && mm->ack == 0) {
        mqtt_apply_server_keepalive(m, mm);
    } else if (mm->cmd == MQTT_CMD_PINGRESP) {
        m->pong_active = mg_millis();
    }
}

static void mqtt_ev_mqtt_msg_cb(struct mqtt_channel *m, void *ev_data) {
    struct mg_mqtt_message *mm = (struct mg_mqtt_message *)ev_data;
    if (!mm || mm->data.len == 0 || m->stopped) return;
    if (mm->data.len > MQTT_MAX_PAYLOAD_BYTES) {
        MG_ERROR(("mqtt: dropping oversized payload (%zu bytes)", mm->data.len));
        return;
    }

    MG_DEBUG(("received %.*s <- %.*s",
              (int)mm->data.len, mm->data.buf,
              (int)mm->topic.len, mm->topic.buf));

    char *payload = (char *)malloc(mm->data.len + 1);
    if (!payload) return;
    memcpy(payload, mm->data.buf, mm->data.len);
    payload[mm->data.len] = '\0';

    snprintf(m->inbound_reply_topic, sizeof(m->inbound_reply_topic), "%s", m->cfg.resp_topic);
    const char *peer = NULL;
    const char *text = payload;
    cJSON *root = NULL;

    if (payload[0] == '{') {
        root = cJSON_ParseWithLength(payload, mm->data.len);
        if (cJSON_IsObject(root)) {
            cJSON *msg = cJSON_GetObjectItemCaseSensitive(root, "prompt");
            if (!cJSON_IsString(msg)) msg = cJSON_GetObjectItemCaseSensitive(root, "text");
            if (cJSON_IsString(msg) && msg->valuestring) {
                cJSON *rt = cJSON_GetObjectItemCaseSensitive(root, "reply_topic");
                if (cJSON_IsString(rt) && rt->valuestring && rt->valuestring[0]) {
                    if (!mqtt_valid_reply_topic(m, rt->valuestring)) {
                        MG_ERROR(("mqtt: invalid reply_topic dropped"));
                        cJSON_Delete(root);
                        free(payload);
                        return;
                    }
                    snprintf(m->inbound_reply_topic, sizeof(m->inbound_reply_topic), "%s", rt->valuestring);
                    peer = m->inbound_reply_topic;
                }
                text = msg->valuestring;
            } else {
                /* Valid JSON object without prompt/text: treat the payload as plain text. */
                cJSON_Delete(root);
                root = NULL;
            }
        } else {
            /* Invalid JSON or non-object: treat the payload as plain text. */
            cJSON_Delete(root);
            root = NULL;
        }
    }

    if (text[0] != '\0') {
        channel_set_inbound(&m->ch, peer);
        if (m->ch.cb.on_message) {
            m->ch.cb.on_message(&m->ch, text, m->ch.cb.ud);
        }
        channel_clear_inbound(&m->ch);
    }
    cJSON_Delete(root);
    free(payload);
}

static void mqtt_cb(struct mg_connection *c, int ev, void *ev_data) {
    struct mqtt_channel *m = (struct mqtt_channel *)c->fn_data;
    if (!m) return;

    switch (ev) {
        case MG_EV_OPEN:
            mqtt_ev_open_cb(c, m);
            break;
        case MG_EV_CONNECT:
            mqtt_ev_connect_cb(c, m);
            break;
        case MG_EV_ERROR:
            mqtt_ev_error_cb(c, ev_data);
            break;
        case MG_EV_MQTT_OPEN:
            mqtt_ev_mqtt_open_cb(c, m, ev_data);
            break;
        case MG_EV_MQTT_CMD:
            mqtt_ev_mqtt_cmd_cb(m, ev_data);
            break;
        case MG_EV_MQTT_MSG:
            mqtt_ev_mqtt_msg_cb(m, ev_data);
            break;
        case MG_EV_POLL:
            mqtt_ev_poll_cb(c, m);
            break;
        case MG_EV_CLOSE:
            mqtt_ev_close_cb(m);
            break;
        default:
            break;
    }
}

static void timer_mqtt_fn(void *arg) {
    struct mqtt_channel *m = (struct mqtt_channel *)arg;
    if (!m || m->stopped) return;
    uint64_t now = mg_millis();

    if (m->conn == NULL) {
        struct mg_mqtt_opts opts;
        memset(&opts, 0, sizeof(opts));
        opts.clean = true;
        opts.version = 5;
        opts.qos = (uint8_t)m->cfg.qos;
        opts.keepalive = (uint16_t)m->cfg.keepalive;
        if (m->cfg.client_id[0]) opts.client_id = mg_str(m->cfg.client_id);
        if (m->cfg.username[0]) opts.user = mg_str(m->cfg.username);
        if (m->cfg.password[0]) opts.pass = mg_str(m->cfg.password);

        m->active_keepalive = m->cfg.keepalive;
        m->conn = mg_mqtt_connect(m->mgr, m->cfg.url, &opts, mqtt_cb, m);
        m->connect_started = m->conn ? now : 0;
        m->ping_active = now;
        m->pong_active = now;
    } else if (m->connected && m->active_keepalive > 0) {
        if (now < m->ping_active) {
            MG_INFO(("system time loopback"));
            m->ping_active = now;
            m->pong_active = now;
        }
        if (now - m->ping_active >= (uint64_t)m->active_keepalive * 1000ULL) {
            mg_mqtt_ping(m->conn);
            m->ping_active = now;
        }
    }
}

static int mqtt_start(struct channel *ch) {
    struct mqtt_channel *m = (struct mqtt_channel *)ch->ctx;
    if (!m || m->started) return 0;
    m->stopped = 0;
    m->started = 1;
    m->timer = mg_timer_add(m->mgr, 1000, MG_TIMER_REPEAT | MG_TIMER_RUN_NOW, timer_mqtt_fn, m);
    if (!m->timer) {
        m->started = 0;
        return -1;
    }
    return 0;
}

static void mqtt_stop(struct channel *ch) {
    struct mqtt_channel *m = (struct mqtt_channel *)ch->ctx;
    if (!m) return;
    m->stopped = 1;
    m->connected = 0;
    if (m->timer) {
        mg_timer_free(&m->mgr->timers, m->timer);
        mg_free(m->timer);
        m->timer = NULL;
    }
    if (m->conn) {
        m->conn->fn_data = NULL;
        m->conn->is_closing = 1;
        m->conn = NULL;
    }
    m->started = 0;
}

static void mqtt_destroy(struct channel *ch) {
    struct mqtt_channel *m = (struct mqtt_channel *)ch->ctx;
    if (!m) return;
    mqtt_stop(ch);
    free(m);
}

static int mqtt_send(struct channel *ch, const char *text, int is_error) {
    (void)is_error;
    struct mqtt_channel *m = (struct mqtt_channel *)ch->ctx;
    if (!m || m->stopped || !m->conn || !m->connected) return -1;

    const char *topic = m->cfg.resp_topic;
    if (ch->in_inbound && m->inbound_reply_topic[0]) {
        topic = m->inbound_reply_topic;
    } else if (m->task_reply_topic[0]) {
        topic = m->task_reply_topic;
    }
    struct mg_mqtt_opts pub_opts;
    memset(&pub_opts, 0, sizeof(pub_opts));
    pub_opts.topic = mg_str(topic);
    pub_opts.message = mg_str(text ? text : "");
    pub_opts.qos = (uint8_t)m->cfg.qos;
    mg_mqtt_pub(m->conn, &pub_opts);
    return 0;
}

static void mqtt_bind_turn(struct channel *ch) {
    struct mqtt_channel *m = (struct mqtt_channel *)ch->ctx;
    if (!m) return;
    if (m->inbound_reply_topic[0]) {
        snprintf(m->task_reply_topic, sizeof(m->task_reply_topic), "%s", m->inbound_reply_topic);
    } else {
        snprintf(m->task_reply_topic, sizeof(m->task_reply_topic), "%s", m->cfg.resp_topic);
    }
}

static const struct channel_ops s_mqtt_ops = {
    .name = "mqtt",
    .start = mqtt_start,
    .stop = mqtt_stop,
    .destroy = mqtt_destroy,
    .send = mqtt_send,
    .prompt = NULL,
    .bind_turn = mqtt_bind_turn,
};

struct channel *channel_create_mqtt(struct mg_mgr *mgr, const struct claw_config *cfg) {
    if (!mgr || !cfg || !cfg->mqtt.url[0]) return NULL;
    struct mqtt_channel *m = (struct mqtt_channel *)calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->mgr = mgr;
    m->cfg = cfg->mqtt;
    if (m->cfg.client_id[0] == '\0') {
        char rnd[25];
        mg_random_str(rnd, sizeof(rnd));
        snprintf(m->cfg.client_id, sizeof(m->cfg.client_id), "iot-claw-%s", rnd);
    }
    m->active_keepalive = cfg->mqtt.keepalive;
    snprintf(m->inbound_reply_topic, sizeof(m->inbound_reply_topic), "%s", cfg->mqtt.resp_topic);
    snprintf(m->task_reply_topic, sizeof(m->task_reply_topic), "%s", cfg->mqtt.resp_topic);
    m->ch.ops = &s_mqtt_ops;
    m->ch.ctx = m;
    return &m->ch;
}
