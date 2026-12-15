#include "channel/tui.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TUI_LINE_MAX 4096

struct tui_channel {
    struct channel ch;
    struct mg_mgr *mgr;
    struct mg_timer *timer;
    char line[TUI_LINE_MAX];
    size_t line_len;
    int discarding;
    int eof_notified;
    int started;
    int stopped;
};

static void tui_prompt(struct tui_channel *t) {
    if (t->stopped) return;
    fputs("you> ", stdout);
    fflush(stdout);
}

static void tui_tick(void *arg) {
    struct tui_channel *t = (struct tui_channel *)arg;
    if (!t || t->stopped || t->eof_notified) return;

    struct pollfd pfd;
    pfd.fd = STDIN_FILENO;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr = poll(&pfd, 1, 0);
    if (pr <= 0) return;

    char buf[512];
    ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
    if (n == 0) {
        t->eof_notified = 1;
        if (t->ch.cb.on_eof) t->ch.cb.on_eof(&t->ch, t->ch.cb.ud);
        return;
    }
    if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) return;
        t->eof_notified = 1;
        if (t->ch.cb.on_eof) t->ch.cb.on_eof(&t->ch, t->ch.cb.ud);
        return;
    }

    for (ssize_t i = 0; i < n; i++) {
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

static int tui_start(struct channel *ch) {
    struct tui_channel *t = (struct tui_channel *)ch->ctx;
    if (!t || t->started) return 0;
    t->started = 1;
    t->stopped = 0;
    fputs("iot-claw ready. Type /help for commands.\n", stdout);
    fflush(stdout);
    tui_prompt(t);
    t->timer = mg_timer_add(t->mgr, 50, MG_TIMER_REPEAT, tui_tick, t);
    return t->timer ? 0 : -1;
}

static void tui_stop(struct channel *ch) {
    struct tui_channel *t = (struct tui_channel *)ch->ctx;
    if (!t) return;
    t->stopped = 1;
    if (t->timer) {
        mg_timer_free(&t->mgr->timers, t->timer);
        t->timer = NULL;
    }
}

static int tui_send(struct channel *ch, const char *text, int is_error) {
    struct tui_channel *t = (struct tui_channel *)ch->ctx;
    if (!t) return -1;
    fprintf(stdout, "%s> %s\n", is_error ? "error" : "assistant", text ? text : "");
    fflush(stdout);
    return 0;
}

static void tui_prompt_op(struct channel *ch) {
    struct tui_channel *t = (struct tui_channel *)ch->ctx;
    if (t) tui_prompt(t);
}

static const struct channel_ops s_tui_ops = {
    .name = "tui",
    .start = tui_start,
    .stop = tui_stop,
    .send = tui_send,
    .prompt = tui_prompt_op,
};

struct channel *channel_create_tui(struct mg_mgr *mgr) {
    if (!mgr) return NULL;
    struct tui_channel *t = (struct tui_channel *)calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->mgr = mgr;
    t->ch.ops = &s_tui_ops;
    t->ch.ctx = t;
    return &t->ch;
}
