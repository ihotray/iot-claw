#include "channel/tui.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define TUI_LINE_MAX 4096

struct tui_channel {
    struct channel ch;
    struct mg_mgr *mgr;
    struct mg_connection *conn;
    int sock_write_fd;
    int stop_pipe[2];
    pthread_t reader_tid;
    int reader_started;
    char line[TUI_LINE_MAX];
    size_t line_len;
    int discarding;
    int eof_notified;
    int streaming;
    int started;
    _Atomic int stopped;
};

static int tui_is_stopped(const struct tui_channel *t) {
    return t && atomic_load_explicit(&t->stopped, memory_order_relaxed) != 0;
}

static void tui_set_stopped(struct tui_channel *t, int stopped) {
    if (t) atomic_store_explicit(&t->stopped, stopped ? 1 : 0, memory_order_relaxed);
}

static void tui_prompt(struct tui_channel *t) {
    if (tui_is_stopped(t)) return;
    fputs("you> ", stdout);
    fflush(stdout);
}

static void tui_feed_bytes(struct tui_channel *t, const char *buf, size_t len) {
    for (size_t i = 0; i < len && !tui_is_stopped(t); i++) {
        char c = buf[i];
        if (c == '\n') {
            if (t->discarding) {
                t->discarding = 0;
                t->line_len = 0;
                continue;
            }
            t->line[t->line_len] = '\0';
            while (t->line_len > 0 &&
                   (t->line[t->line_len - 1] == '\r' || t->line[t->line_len - 1] == '\n')) {
                t->line[--t->line_len] = '\0';
            }
            if (t->line_len > 0 && t->ch.cb.on_message) {
                t->line_len = 0;
                t->ch.cb.on_message(&t->ch, t->line, t->ch.cb.ud);
            } else {
                t->line_len = 0;
            }
        } else if (t->discarding) {
            continue;
        } else if (t->line_len + 1 < sizeof(t->line)) {
            t->line[t->line_len++] = c;
        } else {
            t->line_len = 0;
            t->discarding = 1;
            fputs("error> input line too long\n", stdout);
            fflush(stdout);
            tui_prompt(t);
        }
    }
}

static void tui_sock_cb(struct mg_connection *c, int ev, void *ev_data) {
    (void)ev_data;
    struct tui_channel *t = (struct tui_channel *)c->fn_data;
    if (!t) return;

    switch (ev) {
        case MG_EV_READ:
            if (c->recv.len > 0) {
                tui_feed_bytes(t, (const char *)c->recv.buf, c->recv.len);
                mg_iobuf_del(&c->recv, 0, c->recv.len);
            }
            break;
        case MG_EV_CLOSE:
            if (c->recv.len > 0) {
                tui_feed_bytes(t, (const char *)c->recv.buf, c->recv.len);
                mg_iobuf_del(&c->recv, 0, c->recv.len);
            }
            t->conn = NULL;
            if (!tui_is_stopped(t) && !t->eof_notified) {
                t->eof_notified = 1;
                if (t->ch.cb.on_eof) t->ch.cb.on_eof(&t->ch, t->ch.cb.ud);
            }
            break;
        default:
            break;
    }
}

static int write_all(struct tui_channel *t, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len && !tui_is_stopped(t)) {
        ssize_t w = send(t->sock_write_fd, buf + off, len - off, MSG_NOSIGNAL);
        if (w > 0) {
            off += (size_t)w;
            continue;
        }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfds[2] = {
                {t->sock_write_fd, POLLOUT, 0},
                {t->stop_pipe[0], POLLIN, 0},
            };
            int pr = poll(pfds, 2, -1);
            if (pr < 0) {
                if (errno == EINTR) continue;
                return -1;
            }
            if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) return -1;
            continue;
        }
        return -1;
    }
    return off == len ? 0 : -1;
}

static void *tui_reader_main(void *arg) {
    struct tui_channel *t = (struct tui_channel *)arg;
    struct pollfd pfds[2];
    pfds[0].fd = STDIN_FILENO;
    pfds[0].events = POLLIN;
    pfds[1].fd = t->stop_pipe[0];
    pfds[1].events = POLLIN;

    char buf[512];
    for (;;) {
        if (tui_is_stopped(t)) break;
        pfds[0].revents = 0;
        pfds[1].revents = 0;
        int pr = poll(pfds, 2, -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            break;
        }
        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
            ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
            if (n == 0) break;
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
                break;
            }
            if (write_all(t, buf, (size_t)n) != 0) break;
        }
    }

    if (t->sock_write_fd >= 0) {
        close(t->sock_write_fd);
        t->sock_write_fd = -1;
    }
    return NULL;
}

static int tui_start(struct channel *ch) {
    struct tui_channel *t = (struct tui_channel *)ch->ctx;
    if (!t || t->started) return 0;

    int sv[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return -1;
    if (pipe(t->stop_pipe) != 0) {
        close(sv[0]);
        close(sv[1]);
        return -1;
    }

    int flags = fcntl(sv[1], F_GETFL, 0);
    if (flags >= 0) fcntl(sv[1], F_SETFL, flags | O_NONBLOCK);
    t->sock_write_fd = sv[1];
    t->conn = mg_wrapfd(t->mgr, sv[0], tui_sock_cb, t);
    if (!t->conn) {
        close(sv[0]);
        close(sv[1]);
        close(t->stop_pipe[0]);
        close(t->stop_pipe[1]);
        t->sock_write_fd = -1;
        t->stop_pipe[0] = t->stop_pipe[1] = -1;
        return -1;
    }

    tui_set_stopped(t, 0);
    if (pthread_create(&t->reader_tid, NULL, tui_reader_main, t) != 0) {
        t->conn->fn_data = NULL;
        t->conn->is_closing = 1;
        t->conn = NULL;
        close(t->sock_write_fd);
        t->sock_write_fd = -1;
        close(t->stop_pipe[0]);
        close(t->stop_pipe[1]);
        t->stop_pipe[0] = t->stop_pipe[1] = -1;
        return -1;
    }

    t->reader_started = 1;
    t->started = 1;
    fputs("iot-claw ready. Type /help for commands.\n", stdout);
    fflush(stdout);
    tui_prompt(t);
    return 0;
}

static void tui_stop(struct channel *ch) {
    struct tui_channel *t = (struct tui_channel *)ch->ctx;
    if (!t) return;
    tui_set_stopped(t, 1);
    if (t->conn) {
        t->conn->fn_data = NULL;
        t->conn->is_closing = 1;
        t->conn = NULL;
    }
    if (t->reader_started) {
        if (t->stop_pipe[1] >= 0) {
            char b = 1;
            ssize_t ignored = write(t->stop_pipe[1], &b, 1);
            (void)ignored;
        }
        pthread_join(t->reader_tid, NULL);
        t->reader_started = 0;
    }
    if (t->sock_write_fd >= 0) {
        close(t->sock_write_fd);
        t->sock_write_fd = -1;
    }
    if (t->stop_pipe[0] >= 0) {
        close(t->stop_pipe[0]);
        t->stop_pipe[0] = -1;
    }
    if (t->stop_pipe[1] >= 0) {
        close(t->stop_pipe[1]);
        t->stop_pipe[1] = -1;
    }
    t->started = 0;
}

static void tui_destroy(struct channel *ch) {
    struct tui_channel *t = (struct tui_channel *)ch->ctx;
    if (!t) return;
    tui_stop(ch);
    free(t);
}

static int tui_send(struct channel *ch, const char *text, int is_error) {
    struct tui_channel *t = (struct tui_channel *)ch->ctx;
    if (!t || tui_is_stopped(t)) return -1;
    if (t->streaming) {
        fputc('\n', stdout);
        t->streaming = 0;
    }
    fprintf(stdout, "%s> %s\n", is_error ? "error" : "assistant", text ? text : "");
    fflush(stdout);
    return 0;
}

static int tui_send_delta(struct channel *ch, const char *delta, size_t len) {
    struct tui_channel *t = (struct tui_channel *)ch->ctx;
    if (!t || tui_is_stopped(t)) return -1;
    if (!delta || len == 0) return 0;
    if (!t->streaming) {
        fputs("assistant> ", stdout);
        t->streaming = 1;
    }
    fwrite(delta, 1, len, stdout);
    fflush(stdout);
    return 0;
}

static void tui_send_end(struct channel *ch) {
    struct tui_channel *t = (struct tui_channel *)ch->ctx;
    if (!t || tui_is_stopped(t) || !t->streaming) return;
    fputc('\n', stdout);
    fflush(stdout);
    t->streaming = 0;
}

static void tui_prompt_op(struct channel *ch) {
    struct tui_channel *t = (struct tui_channel *)ch->ctx;
    if (t) tui_prompt(t);
}

static int tui_is_running(const struct channel *ch) {
    const struct tui_channel *t = (const struct tui_channel *)ch->ctx;
    return t && t->started && !tui_is_stopped((struct tui_channel *)t);
}

static const struct channel_ops s_tui_ops = {
    .name = "tui",
    .start = tui_start,
    .stop = tui_stop,
    .destroy = tui_destroy,
    .send = tui_send,
    .send_delta = tui_send_delta,
    .send_end = tui_send_end,
    .prompt = tui_prompt_op,
    .is_running = tui_is_running,
};

struct channel *channel_create_tui(struct mg_mgr *mgr, const struct claw_config *cfg) {
    (void)cfg;
    if (!mgr) return NULL;
    struct tui_channel *t = (struct tui_channel *)calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->mgr = mgr;
    t->sock_write_fd = -1;
    t->stop_pipe[0] = -1;
    t->stop_pipe[1] = -1;
    t->ch.ops = &s_tui_ops;
    t->ch.ctx = t;
    return &t->ch;
}
