#include "extension/tool_worker.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct job {
    unsigned long id;
    char channel[SHELL_DENY_PATTERN_MAX];
    char *name;
    char *args_json;
    tool_done_fn done;
    void *userdata;
    int is_error;
    char *result;
    _Atomic int cancel_requested;
    struct job *next;
    struct job *active_next;
};

struct tool_executor {
    struct mg_mgr *mgr;
    const struct tool_registry *reg;
    struct mg_connection *control_conn;
    unsigned long control_conn_id;
    int pipe_write_fd;

    pthread_t *workers;
    size_t worker_count;

    pthread_mutex_t mu;
    pthread_cond_t cv;
    struct job *work_head;
    struct job *work_tail;
    struct job *active_head;
    struct job *done_head;
    struct job *done_tail;
    unsigned long next_id;
    int shutting_down;
};

static int job_cancelled(const struct job *job) {
    return atomic_load_explicit(&job->cancel_requested, memory_order_relaxed) != 0;
}

static void job_mark_cancelled(struct job *job) {
    atomic_store_explicit(&job->cancel_requested, 1, memory_order_relaxed);
}

static void job_finish_for_shutdown(struct job *job) {
    if (!job) return;
    if (job->done) job->done(job->userdata, 1, "{\"error\":\"tool cancelled\"}");
    free(job->name);
    free(job->args_json);
    free(job->result);
    free(job);
}

static void drain_done_queue(struct tool_executor *ex) {
    pthread_mutex_lock(&ex->mu);
    struct job *list = ex->done_head;
    ex->done_head = ex->done_tail = NULL;
    pthread_mutex_unlock(&ex->mu);

    while (list) {
        struct job *next = list->next;
        if (list->done) {
            list->done(list->userdata, list->is_error, list->result ? list->result : "");
        }
        free(list->result);
        free(list);
        list = next;
    }
}

static void control_cb(struct mg_connection *c, int ev, void *ev_data) {
    (void)ev_data;
    struct tool_executor *ex = (struct tool_executor *)c->fn_data;
    if (!ex) return;
    if (ev == MG_EV_WAKEUP) {
        drain_done_queue(ex);
    }
}

static void active_list_remove(struct tool_executor *ex, struct job *job) {
    struct job **pp = &ex->active_head;
    while (*pp) {
        if (*pp == job) {
            *pp = job->active_next;
            job->active_next = NULL;
            return;
        }
        pp = &(*pp)->active_next;
    }
}

static void *worker_main(void *arg) {
    struct tool_executor *ex = (struct tool_executor *)arg;

    for (;;) {
        pthread_mutex_lock(&ex->mu);
        while (!ex->work_head && !ex->shutting_down) {
            pthread_cond_wait(&ex->cv, &ex->mu);
        }
        if (!ex->work_head && ex->shutting_down) {
            pthread_mutex_unlock(&ex->mu);
            break;
        }
        struct job *job = ex->work_head;
        ex->work_head = job->next;
        if (!ex->work_head) ex->work_tail = NULL;
        job->next = NULL;
        job->active_next = ex->active_head;
        ex->active_head = job;
        pthread_mutex_unlock(&ex->mu);

        int is_error = 0;
        char *result = NULL;
        if (job_cancelled(job)) {
            result = strdup("{\"error\":\"tool cancelled\"}");
            is_error = 1;
        } else {
            result = tools_execute_channel(ex->reg, job->channel, job->name, job->args_json,
                                                   &is_error, &job->cancel_requested);
        }
        if (!result) {
            result = strdup("{\"error\":\"tool execution failed\"}");
            is_error = 1;
        }
        free(job->name);
        job->name = NULL;
        free(job->args_json);
        job->args_json = NULL;
        job->result = result;
        job->is_error = is_error;

        pthread_mutex_lock(&ex->mu);
        active_list_remove(ex, job);
        job->next = NULL;
        if (ex->done_tail) {
            ex->done_tail->next = job;
        } else {
            ex->done_head = job;
        }
        ex->done_tail = job;
        unsigned long id = job->id;
        int notify = !ex->shutting_down;
        pthread_mutex_unlock(&ex->mu);

        if (notify) {
            mg_wakeup(ex->mgr, ex->control_conn_id, &id, sizeof(id));
        }
    }
    return NULL;
}

struct tool_executor *tool_executor_create_with_threads(struct mg_mgr *mgr,
                                                        const struct tool_registry *reg,
                                                        size_t num_threads) {
    if (!mgr || !reg) return NULL;
    if (num_threads == 0) num_threads = 1;

    struct tool_executor *ex = (struct tool_executor *)calloc(1, sizeof(*ex));
    if (!ex) return NULL;
    if (!mg_wakeup_init(mgr)) {
        free(ex);
        return NULL;
    }
    int fds[2];
    if (pipe(fds) != 0) {
        free(ex);
        return NULL;
    }
    if (pthread_mutex_init(&ex->mu, NULL) != 0) {
        close(fds[0]);
        close(fds[1]);
        free(ex);
        return NULL;
    }
    if (pthread_cond_init(&ex->cv, NULL) != 0) {
        pthread_mutex_destroy(&ex->mu);
        close(fds[0]);
        close(fds[1]);
        free(ex);
        return NULL;
    }

    ex->mgr = mgr;
    ex->reg = reg;
    ex->pipe_write_fd = fds[1];
    ex->control_conn = mg_wrapfd(mgr, fds[0], control_cb, ex);
    if (!ex->control_conn) {
        close(fds[0]);
        close(fds[1]);
        pthread_cond_destroy(&ex->cv);
        pthread_mutex_destroy(&ex->mu);
        free(ex);
        return NULL;
    }
    ex->control_conn_id = ex->control_conn->id;

    ex->workers = (pthread_t *)calloc(num_threads, sizeof(pthread_t));
    if (!ex->workers) {
        tool_executor_destroy(ex);
        return NULL;
    }
    for (size_t i = 0; i < num_threads; i++) {
        if (pthread_create(&ex->workers[i], NULL, worker_main, ex) != 0) {
            tool_executor_destroy(ex);
            return NULL;
        }
        ex->worker_count++;
    }
    return ex;
}

struct tool_executor *tool_executor_create(struct mg_mgr *mgr, const struct tool_registry *reg) {
    return tool_executor_create_with_threads(mgr, reg, TOOL_EXECUTOR_DEFAULT_THREADS);
}

void tool_executor_destroy(struct tool_executor *ex) {
    if (!ex) return;

    pthread_mutex_lock(&ex->mu);
    ex->shutting_down = 1;
    struct job *queued = ex->work_head;
    ex->work_head = ex->work_tail = NULL;
    for (struct job *j = ex->active_head; j; j = j->active_next) {
        job_mark_cancelled(j);
    }
    pthread_cond_broadcast(&ex->cv);
    pthread_mutex_unlock(&ex->mu);

    for (size_t i = 0; i < ex->worker_count; i++) {
        pthread_join(ex->workers[i], NULL);
    }
    free(ex->workers);

    while (queued) {
        struct job *next = queued->next;
        job_finish_for_shutdown(queued);
        queued = next;
    }

    struct job *left = ex->done_head;
    ex->done_head = ex->done_tail = NULL;
    while (left) {
        struct job *next = left->next;
        job_finish_for_shutdown(left);
        left = next;
    }
    struct job *active = ex->active_head;
    ex->active_head = NULL;
    while (active) {
        struct job *next = active->active_next;
        job_finish_for_shutdown(active);
        active = next;
    }

    if (ex->control_conn) {
        ex->control_conn->fn_data = NULL;
    }
    if (ex->pipe_write_fd >= 0) {
        close(ex->pipe_write_fd);
        ex->pipe_write_fd = -1;
    }
    pthread_cond_destroy(&ex->cv);
    pthread_mutex_destroy(&ex->mu);
    free(ex);
}

int tool_executor_run_ex(struct tool_executor *ex, const char *name, const char *args_json,
                         tool_done_fn done, void *userdata, unsigned long *out_id) {
    return tool_executor_run_channel(ex, NULL, name, args_json, done, userdata, out_id);
}

int tool_executor_run_channel(struct tool_executor *ex, const char *channel, const char *name,
                              const char *args_json, tool_done_fn done, void *userdata,
                              unsigned long *out_id) {
    if (out_id) *out_id = 0;
    if (channel && strlen(channel) >= SHELL_DENY_PATTERN_MAX) return -1;
    if (!ex || !name || !tools_has(ex->reg, name)) return -1;
    struct job *job = (struct job *)calloc(1, sizeof(*job));
    if (!job) return -1;
    if (channel) strcpy(job->channel, channel);
    job->name = strdup(name);
    job->args_json = strdup(args_json ? args_json : "");
    job->done = done;
    job->userdata = userdata;
    if (!job->name || !job->args_json) {
        free(job->name);
        free(job->args_json);
        free(job);
        return -1;
    }

    pthread_mutex_lock(&ex->mu);
    if (ex->shutting_down) {
        pthread_mutex_unlock(&ex->mu);
        free(job->name);
        free(job->args_json);
        free(job);
        return -1;
    }
    job->id = ++ex->next_id;
    if (ex->work_tail) {
        ex->work_tail->next = job;
    } else {
        ex->work_head = job;
    }
    ex->work_tail = job;
    if (out_id) *out_id = job->id;
    pthread_cond_signal(&ex->cv);
    pthread_mutex_unlock(&ex->mu);
    return 0;
}

int tool_executor_run(struct tool_executor *ex, const char *name, const char *args_json,
                      tool_done_fn done, void *userdata) {
    return tool_executor_run_ex(ex, name, args_json, done, userdata, NULL);
}

void tool_executor_cancel(struct tool_executor *ex, unsigned long job_id) {
    if (!ex || !job_id) return;
    pthread_mutex_lock(&ex->mu);
    for (struct job *j = ex->work_head; j; j = j->next) {
        if (j->id == job_id) {
            job_mark_cancelled(j);
            break;
        }
    }
    for (struct job *j = ex->active_head; j; j = j->active_next) {
        if (j->id == job_id) {
            job_mark_cancelled(j);
            break;
        }
    }
    pthread_mutex_unlock(&ex->mu);
}
