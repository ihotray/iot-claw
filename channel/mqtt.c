#include "channel/mqtt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "utils/cJSON.h"
#include "utils/http_client.h"

#define MQTT_MAX_PAYLOAD_BYTES (32 * 1024)
#define MQTT_HERMIT_MAX_PACKET_BYTES (256 * 1024)
#define MQTT_CONNECT_TIMEOUT_MS 15000ULL

#define MQTT_HERMIT_CHUNK_SIZE 65536U
#define MQTT_HERMIT_MAX_CHUNKS 1024
#define MQTT_HERMIT_MAX_MSG_BYTES (16U * 1024U * 1024U)
#define MQTT_HERMIT_MAX_TOTAL_REASM_BYTES (16U * 1024U * 1024U)
#define MQTT_HERMIT_REASM_TIMEOUT_MS 300000ULL
#define MQTT_HERMIT_MAX_REASM_SLOTS 8

struct mqtt_reasm_slot {
    int in_use;
    char reply_topic[256];
    char session_id[128];
    int total_chunks;
    int received;
    size_t total_bytes;
    uint64_t created_ms;
    char **chunks;
    size_t *chunk_lens;
};

struct mqtt_channel {
    struct channel ch;
    struct mg_mgr *mgr;
    struct mqtt_config cfg;
    struct mg_connection *conn;
    struct mg_timer *timer;
    int active_keepalive;
    uint64_t connect_started;
    uint64_t connected_at_ms;
    uint64_t ping_active;
    uint64_t pong_active;
    char inbound_reply_topic[256];
    char task_reply_topic[256];
    char inbound_session_id[128];
    char task_session_id[128];
    char last_error[160];
    int connected;
    int ever_connected;
    int started;
    int stopped;
    int manual_disconnect;

    /* Hermit dynamic protocol fields */
    int hermit_mode;
    char hermit_broker[256];
    char hermit_agent_id[128];
    char hermit_prefix[128];
    char control_topic[256];
    char status_topic[256];
    int timeout_sec;
    char *tls_ca;
    size_t tls_ca_len;
    char *tls_cert;
    size_t tls_cert_len;
    char *tls_key;
    size_t tls_key_len;
    mqtt_connect_cb connect_cb;
    void *connect_cb_ud;
    struct mqtt_reasm_slot reasm[MQTT_HERMIT_MAX_REASM_SLOTS];
};

static void mqtt_fire_connect_cb(struct mqtt_channel *m, int ok, const char *err) {
    if (!m || !m->connect_cb) return;
    mqtt_connect_cb cb = m->connect_cb;
    void *ud = m->connect_cb_ud;
    m->connect_cb = NULL;
    m->connect_cb_ud = NULL;
    cb(ud, ok, err);
}

static void reasm_slot_free(struct mqtt_reasm_slot *s) {
    if (!s || !s->in_use) return;
    if (s->chunks) {
        for (int i = 0; i < s->total_chunks; i++) {
            free(s->chunks[i]);
        }
        free(s->chunks);
    }
    free(s->chunk_lens);
    memset(s, 0, sizeof(*s));
}

static void reasm_free_all(struct mqtt_channel *m) {
    if (!m) return;
    for (int i = 0; i < MQTT_HERMIT_MAX_REASM_SLOTS; i++) {
        reasm_slot_free(&m->reasm[i]);
    }
}

static void reasm_sweep_expired(struct mqtt_channel *m, uint64_t now) {
    if (!m) return;
    for (int i = 0; i < MQTT_HERMIT_MAX_REASM_SLOTS; i++) {
        struct mqtt_reasm_slot *s = &m->reasm[i];
        if (s->in_use && now > s->created_ms &&
            now - s->created_ms > MQTT_HERMIT_REASM_TIMEOUT_MS) {
            MG_WARN(("mqtt: dropping expired chunk session %s", s->session_id));
            reasm_slot_free(s);
        }
    }
}

static int mqtt_valid_reply_topic(const struct mqtt_channel *m, const char *topic) {
    if (!topic || !topic[0] || strlen(topic) >= 256) return 0;
    if (topic[0] == '$') return 0;
    for (const char *p = topic; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20 || c == 0x7F || c == '#' || c == '+') return 0;
    }
    if (m && m->cfg.req_topic[0] && config_mqtt_topic_matches(m->cfg.req_topic, topic)) {
        return 0;
    }
    if (m && m->cfg.resp_topic[0]) {
        size_t rlen = strlen(m->cfg.resp_topic);
        while (rlen > 0 && m->cfg.resp_topic[rlen - 1] == '/') rlen--;
        if (rlen == 0 || strncmp(topic, m->cfg.resp_topic, rlen) != 0 ||
            (topic[rlen] != '\0' && topic[rlen] != '/')) {
            return 0;
        }
    }
    return 1;
}

static int mqtt_valid_hermit_client_id(const char *cid, size_t len) {
    if (!cid || len == 0 || len >= 128) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)cid[i];
        if (c < 0x20 || c == 0x7F || c == '/' || c == '+' || c == '#') return 0;
    }
    return 1;
}

static int mqtt_extract_hermit_client_id(const struct mqtt_channel *m,
                                         const struct mg_str *topic,
                                         char *out_client, size_t out_len) {
    if (!m || !topic || !topic->buf || !out_client || out_len == 0) return -1;
    char pfx[260];
    int pn = snprintf(pfx, sizeof(pfx), "%s/%s/", m->hermit_prefix, m->hermit_agent_id);
    if (pn < 0 || (size_t)pn >= sizeof(pfx)) return -1;
    static const char sfx[] = "/request";
    size_t plen = (size_t)pn;
    size_t slen = sizeof(sfx) - 1;
    if (topic->len <= plen + slen) return -1;
    if (memcmp(topic->buf, pfx, plen) != 0) return -1;
    if (memcmp(topic->buf + topic->len - slen, sfx, slen) != 0) return -1;

    const char *cid = topic->buf + plen;
    size_t clen = topic->len - plen - slen;
    if (clen >= out_len || !mqtt_valid_hermit_client_id(cid, clen)) return -1;
    memcpy(out_client, cid, clen);
    out_client[clen] = '\0';
    return 0;
}

static void mqtt_ev_open_cb(struct mg_connection *c, struct mqtt_channel *m) {
    (void)c;
    (void)m;
    MG_INFO(("mqtt client connection created"));
}

static void mqtt_ev_connect_cb(struct mg_connection *c, struct mqtt_channel *m) {
    if (!c->is_tls) return;
    if (m->tls_ca || m->tls_cert || m->tls_key) {
        http_client_tls_init_mtls(c, m->cfg.url,
                                  m->tls_ca, m->tls_ca_len,
                                  m->tls_cert, m->tls_cert_len,
                                  m->tls_key, m->tls_key_len);
    } else {
        http_client_tls_init(c, m->cfg.url);
    }
}

static void mqtt_ev_error_cb(struct mg_connection *c, struct mqtt_channel *m, void *ev_data) {
    const char *msg = ev_data ? (const char *)ev_data : "mqtt error";
    if (strstr(msg, "DNS timeout") != NULL) http_client_notify_dns_timeout();
    snprintf(m->last_error, sizeof(m->last_error), "%s", msg);
    MG_ERROR(("%lu %s", c->id, msg));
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
            snprintf(m->last_error, sizeof(m->last_error), "%s", "mqtt connect/CONNACK timeout");
            MG_WARN(("mqtt connect/CONNACK timeout"));
            c->is_closing = 1;
        }
        return;
    }
    if (m->active_keepalive <= 0) return;
    uint64_t limit_ms = (uint64_t)(m->active_keepalive + 3) * 1000ULL;
    if (m->pong_active && now > m->pong_active && now - m->pong_active > limit_ms) {
        MG_WARN(("mqtt client connection timeout"));
        c->is_closing = 1;
    }
}

static void mqtt_ev_close_cb(struct mqtt_channel *m) {
    MG_INFO(("mqtt client connection closed"));
    int was_connected = m->connected;
    m->conn = NULL;
    m->connected = 0;
    m->connect_started = 0;
    if (m->hermit_mode && !m->ever_connected) {
        m->manual_disconnect = 1;
    }
    if (!was_connected && m->connect_cb) {
        const char *err = m->last_error[0] ? m->last_error : "mqtt connection closed before CONNACK";
        mqtt_fire_connect_cb(m, 0, err);
    }
}

static void mqtt_ev_mqtt_open_cb(struct mg_connection *c, struct mqtt_channel *m, void *ev_data) {
    uint8_t ack = ev_data ? *(uint8_t *)ev_data : 1;
    if (ack != 0) {
        snprintf(m->last_error, sizeof(m->last_error), "mqtt CONNACK error code %u", (unsigned)ack);
        if (m->hermit_mode && !m->ever_connected) {
            m->manual_disconnect = 1;
        }
        mqtt_fire_connect_cb(m, 0, m->last_error);
        return;
    }

    m->connected = 1;
    m->ever_connected = 1;
    m->connect_started = 0;
    m->last_error[0] = '\0';
    uint64_t now = mg_millis();
    m->connected_at_ms = now;
    m->ping_active = now;
    m->pong_active = now;
    MG_INFO(("connected to mqtt server: %s", m->cfg.url));

    struct mg_mqtt_opts sub_opts;
    memset(&sub_opts, 0, sizeof(sub_opts));
    sub_opts.topic = mg_str(m->cfg.req_topic);
    sub_opts.qos = (uint8_t)m->cfg.qos;
    mg_mqtt_sub(c, &sub_opts);
    MG_INFO(("subscribed to %s", m->cfg.req_topic));

    if (m->hermit_mode && m->control_topic[0]) {
        memset(&sub_opts, 0, sizeof(sub_opts));
        sub_opts.topic = mg_str(m->control_topic);
        sub_opts.qos = 1;
        mg_mqtt_sub(c, &sub_opts);
        MG_INFO(("subscribed to %s", m->control_topic));
    }

    mqtt_fire_connect_cb(m, 1, NULL);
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

static void mqtt_handle_control(struct mg_connection *c, struct mqtt_channel *m,
                                const char *payload, size_t len) {
    cJSON *root = cJSON_ParseWithLength(payload, len);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return;
    }
    const cJSON *act = cJSON_GetObjectItemCaseSensitive(root, "action");
    if (!cJSON_IsString(act) || !act->valuestring) {
        cJSON_Delete(root);
        return;
    }
    if (strcmp(act->valuestring, "disconnect") == 0) {
        MG_INFO(("mqtt: control action=disconnect"));
        m->manual_disconnect = 1;
        m->connected = 0;
        reasm_free_all(m);
        struct mg_mqtt_opts dopts;
        memset(&dopts, 0, sizeof(dopts));
        mg_mqtt_disconnect(c, &dopts);
        c->is_draining = 1;
    } else if (strcmp(act->valuestring, "reconnect") == 0) {
        MG_INFO(("mqtt: control action=reconnect"));
        m->manual_disconnect = 0;
        m->connected = 0;
        c->is_closing = 1;
    } else if (strcmp(act->valuestring, "status") == 0 && m->status_topic[0]) {
        uint64_t now = mg_millis();
        uint64_t uptime = (m->connected && now >= m->connected_at_ms)
                              ? (now - m->connected_at_ms) / 1000ULL
                              : 0ULL;
        cJSON *res = cJSON_CreateObject();
        if (res) {
            cJSON_AddStringToObject(res, "action", "status_response");
            cJSON_AddBoolToObject(res, "connected", m->connected ? 1 : 0);
            cJSON_AddStringToObject(res, "broker", m->hermit_broker);
            cJSON_AddStringToObject(res, "agent_id", m->hermit_agent_id);
            cJSON_AddNumberToObject(res, "uptime_seconds", (double)uptime);
            char *body = cJSON_PrintUnformatted(res);
            cJSON_Delete(res);
            if (body) {
                struct mg_mqtt_opts pub_opts;
                memset(&pub_opts, 0, sizeof(pub_opts));
                pub_opts.topic = mg_str(m->status_topic);
                pub_opts.message = mg_str(body);
                pub_opts.qos = 0;
                mg_mqtt_pub(c, &pub_opts);
                cJSON_free(body);
            }
        }
    }
    cJSON_Delete(root);
}

static void mqtt_dispatch_text(struct mqtt_channel *m, const char *peer, const char *text) {
    if (!m || !text || !text[0]) return;
    channel_set_inbound(&m->ch, peer);
    if (m->ch.cb.on_message) {
        m->ch.cb.on_message(&m->ch, text, m->ch.cb.ud);
    }
    channel_clear_inbound(&m->ch);
    m->inbound_reply_topic[0] = '\0';
    m->inbound_session_id[0] = '\0';
}

static void mqtt_handle_hermit_chunk(struct mqtt_channel *m, const cJSON *root,
                                     const char *reply_topic, const char *peer) {
    const cJSON *sid_j = cJSON_GetObjectItemCaseSensitive(root, "session_id");
    const cJSON *text_j = cJSON_GetObjectItemCaseSensitive(root, "text");
    const cJSON *total_j = cJSON_GetObjectItemCaseSensitive(root, "total_chunks");
    const cJSON *idx_j = cJSON_GetObjectItemCaseSensitive(root, "chunk_index");
    if (!cJSON_IsString(sid_j) || !sid_j->valuestring || !sid_j->valuestring[0] ||
        strlen(sid_j->valuestring) >= sizeof(m->inbound_session_id) ||
        !cJSON_IsString(text_j) || !text_j->valuestring ||
        !cJSON_IsNumber(total_j) || !cJSON_IsNumber(idx_j)) {
        return;
    }
    double tv = total_j->valuedouble;
    double iv = idx_j->valuedouble;
    if (!(tv >= 1.0 && tv <= (double)MQTT_HERMIT_MAX_CHUNKS) ||
        !(iv >= 0.0 && iv < tv)) {
        return;
    }
    int total = (int)tv;
    int idx = (int)iv;
    if ((double)total != tv || (double)idx != iv) return;

    uint64_t now = mg_millis();
    reasm_sweep_expired(m, now);

    const char *sid = sid_j->valuestring;
    struct mqtt_reasm_slot *slot = NULL;
    struct mqtt_reasm_slot *free_slot = NULL;
    struct mqtt_reasm_slot *oldest = NULL;
    for (int i = 0; i < MQTT_HERMIT_MAX_REASM_SLOTS; i++) {
        struct mqtt_reasm_slot *s = &m->reasm[i];
        if (s->in_use) {
            if (strcmp(s->session_id, sid) == 0 && strcmp(s->reply_topic, reply_topic) == 0) {
                slot = s;
                break;
            }
            if (!oldest || s->created_ms < oldest->created_ms) oldest = s;
        } else if (!free_slot) {
            free_slot = s;
        }
    }

    if (!slot) {
        slot = free_slot ? free_slot : oldest;
        if (!slot) return;
        if (slot->in_use) reasm_slot_free(slot);
        slot->chunks = (char **)calloc((size_t)total, sizeof(char *));
        slot->chunk_lens = (size_t *)calloc((size_t)total, sizeof(size_t));
        if (!slot->chunks || !slot->chunk_lens) {
            free(slot->chunks);
            free(slot->chunk_lens);
            memset(slot, 0, sizeof(*slot));
            return;
        }
        slot->in_use = 1;
        snprintf(slot->reply_topic, sizeof(slot->reply_topic), "%s", reply_topic);
        snprintf(slot->session_id, sizeof(slot->session_id), "%s", sid);
        slot->total_chunks = total;
        slot->received = 0;
        slot->total_bytes = 0;
        slot->created_ms = now;
    } else if (slot->total_chunks != total) {
        MG_ERROR(("mqtt: mismatched total_chunks for session %s, dropping", sid));
        reasm_slot_free(slot);
        return;
    }

    size_t clen = strlen(text_j->valuestring);
    if (slot->chunks[idx] != NULL) {
        /* Duplicate chunk index: ignore cleanly without double-counting. */
        return;
    }
    size_t all_bytes = 0;
    for (int i = 0; i < MQTT_HERMIT_MAX_REASM_SLOTS; i++) {
        if (m->reasm[i].in_use) all_bytes += m->reasm[i].total_bytes;
    }
    if (clen > MQTT_HERMIT_MAX_MSG_BYTES ||
        slot->total_bytes + clen > MQTT_HERMIT_MAX_MSG_BYTES ||
        all_bytes + clen > MQTT_HERMIT_MAX_TOTAL_REASM_BYTES) {
        MG_ERROR(("mqtt: reassembled message exceeds 16MB limit for session %s, dropping", sid));
        reasm_slot_free(slot);
        return;
    }

    char *copy = (char *)malloc(clen + 1);
    if (!copy) {
        reasm_slot_free(slot);
        return;
    }
    memcpy(copy, text_j->valuestring, clen + 1);
    slot->chunks[idx] = copy;
    slot->chunk_lens[idx] = clen;
    slot->total_bytes += clen;
    slot->received++;

    if (slot->received < slot->total_chunks) return;

    char *assembled = (char *)malloc(slot->total_bytes + 1);
    if (!assembled) {
        reasm_slot_free(slot);
        return;
    }
    size_t off = 0;
    for (int i = 0; i < slot->total_chunks; i++) {
        if (slot->chunks[i] && slot->chunk_lens[i] > 0) {
            memcpy(assembled + off, slot->chunks[i], slot->chunk_lens[i]);
            off += slot->chunk_lens[i];
        }
    }
    assembled[off] = '\0';
    snprintf(m->inbound_reply_topic, sizeof(m->inbound_reply_topic), "%s", slot->reply_topic);
    snprintf(m->inbound_session_id, sizeof(m->inbound_session_id), "%s", slot->session_id);
    reasm_slot_free(slot);

    mqtt_dispatch_text(m, peer, assembled);
    free(assembled);
}

static void mqtt_ev_mqtt_msg_cb(struct mg_connection *c, struct mqtt_channel *m, void *ev_data) {
    struct mg_mqtt_message *mm = (struct mg_mqtt_message *)ev_data;
    if (!mm || mm->data.len == 0 || m->stopped || m->manual_disconnect) return;
    size_t max_pkt = m->hermit_mode ? MQTT_HERMIT_MAX_PACKET_BYTES : MQTT_MAX_PAYLOAD_BYTES;
    if (mm->data.len > max_pkt) {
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

    if (m->hermit_mode) {
        if (m->control_topic[0] &&
            mm->topic.len == strlen(m->control_topic) &&
            memcmp(mm->topic.buf, m->control_topic, mm->topic.len) == 0) {
            mqtt_handle_control(c, m, payload, mm->data.len);
            free(payload);
            return;
        }
        char client_id[128];
        if (mqtt_extract_hermit_client_id(m, &mm->topic, client_id, sizeof(client_id)) != 0) {
            free(payload);
            return;
        }
        int rn = snprintf(m->inbound_reply_topic, sizeof(m->inbound_reply_topic),
                          "%s/%s/%s/response", m->hermit_prefix, m->hermit_agent_id, client_id);
        if (rn < 0 || (size_t)rn >= sizeof(m->inbound_reply_topic)) {
            free(payload);
            return;
        }
        m->inbound_session_id[0] = '\0';

        cJSON *root = cJSON_ParseWithLength(payload, mm->data.len);
        if (cJSON_IsObject(root)) {
            const cJSON *type_j = cJSON_GetObjectItemCaseSensitive(root, "type");
            const char *type = (cJSON_IsString(type_j) && type_j->valuestring)
                                   ? type_j->valuestring
                                   : "message";
            if (strcmp(type, "chunk") == 0) {
                mqtt_handle_hermit_chunk(m, root, m->inbound_reply_topic, client_id);
            } else {
                const cJSON *msg = cJSON_GetObjectItemCaseSensitive(root, "text");
                if (!cJSON_IsString(msg)) msg = cJSON_GetObjectItemCaseSensitive(root, "prompt");
                const cJSON *sid = cJSON_GetObjectItemCaseSensitive(root, "session_id");
                if (cJSON_IsString(sid) && sid->valuestring &&
                    strlen(sid->valuestring) < sizeof(m->inbound_session_id)) {
                    snprintf(m->inbound_session_id, sizeof(m->inbound_session_id), "%s", sid->valuestring);
                }
                if (cJSON_IsString(msg) && msg->valuestring && msg->valuestring[0]) {
                    mqtt_dispatch_text(m, client_id, msg->valuestring);
                }
            }
            cJSON_Delete(root);
        } else {
            cJSON_Delete(root);
            mqtt_dispatch_text(m, client_id, payload);
        }
        free(payload);
        return;
    }

    /* Classic iot-claw MQTT mode */
    snprintf(m->inbound_reply_topic, sizeof(m->inbound_reply_topic), "%s", m->cfg.resp_topic);
    m->inbound_session_id[0] = '\0';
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

    mqtt_dispatch_text(m, peer, text);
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
            mqtt_ev_error_cb(c, m, ev_data);
            break;
        case MG_EV_MQTT_OPEN:
            mqtt_ev_mqtt_open_cb(c, m, ev_data);
            break;
        case MG_EV_MQTT_CMD:
            mqtt_ev_mqtt_cmd_cb(m, ev_data);
            break;
        case MG_EV_MQTT_MSG:
            mqtt_ev_mqtt_msg_cb(c, m, ev_data);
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

    if (m->hermit_mode) {
        reasm_sweep_expired(m, now);
        if (m->timeout_sec > 0 && m->connected && m->connected_at_ms > 0 &&
            now > m->connected_at_ms &&
            now - m->connected_at_ms >= (uint64_t)m->timeout_sec * 1000ULL) {
            MG_INFO(("mqtt: session timeout (%ds) reached, disconnecting", m->timeout_sec));
            m->manual_disconnect = 1;
            m->connected = 0;
            reasm_free_all(m);
            if (m->conn) {
                struct mg_mqtt_opts dopts;
                memset(&dopts, 0, sizeof(dopts));
                mg_mqtt_disconnect(m->conn, &dopts);
                m->conn->is_draining = 1;
            }
            return;
        }
    }
    if (m->manual_disconnect) return;

    if (m->conn == NULL) {
        struct mg_mqtt_opts opts;
        memset(&opts, 0, sizeof(opts));
        opts.clean = true;
        opts.version = 5;
        opts.keepalive = (uint16_t)m->cfg.keepalive;
        if (m->cfg.client_id[0]) opts.client_id = mg_str(m->cfg.client_id);
        if (m->cfg.username[0]) opts.user = mg_str(m->cfg.username);
        if (m->cfg.password[0]) opts.pass = mg_str(m->cfg.password);

        m->active_keepalive = m->cfg.keepalive;
        m->conn = mg_mqtt_connect(m->mgr, m->cfg.url, &opts, mqtt_cb, m);
        m->connect_started = m->conn ? now : 0;
        m->ping_active = now;
        m->pong_active = now;
        if (!m->conn) {
            if (m->hermit_mode && !m->ever_connected) {
                m->manual_disconnect = 1;
            }
            if (m->connect_cb) {
                mqtt_fire_connect_cb(m, 0, "mg_mqtt_connect failed");
            }
        }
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
    reasm_free_all(m);
    mqtt_fire_connect_cb(m, 0, "mqtt channel stopped");
    m->started = 0;
}

static void mqtt_destroy(struct channel *ch) {
    struct mqtt_channel *m = (struct mqtt_channel *)ch->ctx;
    if (!m) return;
    mqtt_stop(ch);
    free(m->tls_ca);
    free(m->tls_cert);
    free(m->tls_key);
    free(m);
}

static size_t utf8_safe_chunk_len(const char *s, size_t rem, size_t max_len) {
    if (rem <= max_len) return rem;
    size_t n = max_len;
    /* Back up at most 3 bytes if we landed on a UTF-8 continuation byte (10xxxxxx). */
    size_t back = 0;
    while (n > 1 && back < 3 && (((unsigned char)s[n]) & 0xC0) == 0x80) {
        n--;
        back++;
    }
    return n;
}

static int mqtt_send_hermit(struct mqtt_channel *m, const char *topic,
                            const char *sid, const char *text) {
    const char *msg = text ? text : "";
    size_t len = strlen(msg);
    if (len <= MQTT_HERMIT_CHUNK_SIZE) {
        cJSON *obj = cJSON_CreateObject();
        if (!obj) return -1;
        cJSON_AddStringToObject(obj, "type", "message");
        cJSON_AddStringToObject(obj, "text", msg);
        if (sid && sid[0]) cJSON_AddStringToObject(obj, "session_id", sid);
        char *body = cJSON_PrintUnformatted(obj);
        cJSON_Delete(obj);
        if (!body) return -1;
        struct mg_mqtt_opts pub_opts;
        memset(&pub_opts, 0, sizeof(pub_opts));
        pub_opts.topic = mg_str(topic);
        pub_opts.message = mg_str(body);
        pub_opts.qos = (uint8_t)m->cfg.qos;
        mg_mqtt_pub(m->conn, &pub_opts);
        cJSON_free(body);
        return 0;
    }

    char gen_sid[48];
    const char *use_sid = sid;
    if (!use_sid || !use_sid[0]) {
        char rnd[25];
        mg_random_str(rnd, sizeof(rnd));
        snprintf(gen_sid, sizeof(gen_sid), "resp-%s", rnd);
        use_sid = gen_sid;
    }

    int total = 0;
    size_t off = 0;
    while (off < len) {
        off += utf8_safe_chunk_len(msg + off, len - off, MQTT_HERMIT_CHUNK_SIZE);
        total++;
    }

    char *slice = (char *)malloc(MQTT_HERMIT_CHUNK_SIZE + 1);
    if (!slice) return -1;
    off = 0;
    for (int idx = 0; idx < total && off < len; idx++) {
        size_t clen = utf8_safe_chunk_len(msg + off, len - off, MQTT_HERMIT_CHUNK_SIZE);
        memcpy(slice, msg + off, clen);
        slice[clen] = '\0';
        off += clen;

        cJSON *obj = cJSON_CreateObject();
        if (!obj) {
            free(slice);
            return -1;
        }
        cJSON_AddStringToObject(obj, "type", "chunk");
        cJSON_AddStringToObject(obj, "text", slice);
        cJSON_AddStringToObject(obj, "session_id", use_sid);
        cJSON_AddNumberToObject(obj, "total_chunks", total);
        cJSON_AddNumberToObject(obj, "chunk_index", idx);
        cJSON_AddNumberToObject(obj, "chunk_size", (double)MQTT_HERMIT_CHUNK_SIZE);
        char *body = cJSON_PrintUnformatted(obj);
        cJSON_Delete(obj);
        if (!body) {
            free(slice);
            return -1;
        }
        struct mg_mqtt_opts pub_opts;
        memset(&pub_opts, 0, sizeof(pub_opts));
        pub_opts.topic = mg_str(topic);
        pub_opts.message = mg_str(body);
        pub_opts.qos = (uint8_t)m->cfg.qos;
        mg_mqtt_pub(m->conn, &pub_opts);
        cJSON_free(body);
    }
    free(slice);
    return 0;
}

static int mqtt_send(struct channel *ch, const char *text, int is_error) {
    (void)is_error;
    struct mqtt_channel *m = (struct mqtt_channel *)ch->ctx;
    if (!m || m->stopped || !m->conn || !m->connected) return -1;

    const char *topic = m->cfg.resp_topic;
    const char *sid = "";
    if (ch->in_inbound && m->inbound_reply_topic[0]) {
        topic = m->inbound_reply_topic;
        sid = m->inbound_session_id;
    } else if (m->task_reply_topic[0]) {
        topic = m->task_reply_topic;
        sid = m->task_session_id;
    }
    if (!topic || !topic[0]) return -1;

    if (m->hermit_mode) {
        return mqtt_send_hermit(m, topic, sid, text);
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
    if (ch->in_inbound && m->inbound_reply_topic[0]) {
        snprintf(m->task_reply_topic, sizeof(m->task_reply_topic), "%s", m->inbound_reply_topic);
        snprintf(m->task_session_id, sizeof(m->task_session_id), "%s", m->inbound_session_id);
        return;
    }
    m->task_reply_topic[0] = '\0';
    m->task_session_id[0] = '\0';
    const char *peer = ch->inbound_peer;
    if (peer && peer[0]) {
        if (m->hermit_mode) {
            if (mqtt_valid_hermit_client_id(peer, strlen(peer))) {
                int n = snprintf(m->task_reply_topic, sizeof(m->task_reply_topic),
                                 "%s/%s/%s/response", m->hermit_prefix, m->hermit_agent_id,
                                 peer);
                if (n < 0 || (size_t)n >= sizeof(m->task_reply_topic)) {
                    m->task_reply_topic[0] = '\0';
                }
            }
            return;
        }
        if (mqtt_valid_reply_topic(m, peer)) {
            snprintf(m->task_reply_topic, sizeof(m->task_reply_topic), "%s", peer);
            return;
        }
    }
    if (!m->hermit_mode) {
        snprintf(m->task_reply_topic, sizeof(m->task_reply_topic), "%s", m->cfg.resp_topic);
    }
}

static int mqtt_is_running(const struct channel *ch) {
    const struct mqtt_channel *m = (const struct mqtt_channel *)ch->ctx;
    return m && m->connected && !m->stopped;
}

static const struct channel_ops s_mqtt_ops;

int channel_mqtt_is_idle_hermit(const struct channel *ch) {
    if (!ch || ch->ops != &s_mqtt_ops || !ch->ctx) return 0;
    const struct mqtt_channel *m = (const struct mqtt_channel *)ch->ctx;
    return m->hermit_mode && m->manual_disconnect;
}

static const struct channel_ops s_mqtt_ops = {
    .name = "mqtt",
    .start = mqtt_start,
    .stop = mqtt_stop,
    .destroy = mqtt_destroy,
    .send = mqtt_send,
    .prompt = NULL,
    .bind_turn = mqtt_bind_turn,
    .is_running = mqtt_is_running,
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

static char *dup_pem_buf(const char *src, size_t len) {
    if (!src || len == 0) return NULL;
    char *copy = (char *)malloc(len + 1);
    if (!copy) return NULL;
    memcpy(copy, src, len);
    copy[len] = '\0';
    return copy;
}

struct channel *channel_create_mqtt_hermit(struct mg_mgr *mgr, const struct mqtt_hermit_opts *opts,
                                           mqtt_connect_cb on_connect, void *on_connect_ud) {
    if (!mgr || !opts || !opts->url[0] || !opts->agent_id[0]) return NULL;
    struct mqtt_channel *m = (struct mqtt_channel *)calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->mgr = mgr;
    m->hermit_mode = 1;
    m->timeout_sec = opts->timeout_seconds;
    m->connect_cb = on_connect;
    m->connect_cb_ud = on_connect_ud;

    snprintf(m->hermit_broker, sizeof(m->hermit_broker), "%s",
             opts->broker[0] ? opts->broker : opts->url);
    snprintf(m->hermit_agent_id, sizeof(m->hermit_agent_id), "%s", opts->agent_id);
    snprintf(m->hermit_prefix, sizeof(m->hermit_prefix), "%s",
             opts->topic_prefix[0] ? opts->topic_prefix : "/hermit/diag");

    snprintf(m->cfg.url, sizeof(m->cfg.url), "%s", opts->url);
    int cid_n = snprintf(m->cfg.client_id, sizeof(m->cfg.client_id), "hermit-%.120s", opts->agent_id);
    if (cid_n < 0 || (size_t)cid_n >= sizeof(m->cfg.client_id)) {
        free(m);
        return NULL;
    }
    snprintf(m->cfg.username, sizeof(m->cfg.username), "%s", opts->username);
    snprintf(m->cfg.password, sizeof(m->cfg.password), "%s", opts->password);
    m->cfg.qos = (opts->qos == 0) ? 0 : 1;
    m->cfg.keepalive = 60;
    m->active_keepalive = m->cfg.keepalive;

    int rn = snprintf(m->cfg.req_topic, sizeof(m->cfg.req_topic), "%s/%s/+/request",
                      m->hermit_prefix, m->hermit_agent_id);
    int cn = snprintf(m->control_topic, sizeof(m->control_topic), "%s/%s/control",
                      m->hermit_prefix, m->hermit_agent_id);
    int sn = snprintf(m->status_topic, sizeof(m->status_topic), "%s/%s/status",
                      m->hermit_prefix, m->hermit_agent_id);
    if (rn < 0 || (size_t)rn >= sizeof(m->cfg.req_topic) ||
        cn < 0 || (size_t)cn >= sizeof(m->control_topic) ||
        sn < 0 || (size_t)sn >= sizeof(m->status_topic)) {
        free(m);
        return NULL;
    }

    if (opts->tls_ca && opts->tls_ca_len > 0) {
        m->tls_ca = dup_pem_buf(opts->tls_ca, opts->tls_ca_len);
        if (!m->tls_ca) goto oom;
        m->tls_ca_len = opts->tls_ca_len;
    }
    if (opts->tls_cert && opts->tls_cert_len > 0) {
        m->tls_cert = dup_pem_buf(opts->tls_cert, opts->tls_cert_len);
        if (!m->tls_cert) goto oom;
        m->tls_cert_len = opts->tls_cert_len;
    }
    if (opts->tls_key && opts->tls_key_len > 0) {
        m->tls_key = dup_pem_buf(opts->tls_key, opts->tls_key_len);
        if (!m->tls_key) goto oom;
        m->tls_key_len = opts->tls_key_len;
    }

    m->ch.ops = &s_mqtt_ops;
    m->ch.ctx = m;
    return &m->ch;

oom:
    free(m->tls_ca);
    free(m->tls_cert);
    free(m->tls_key);
    free(m);
    return NULL;
}
