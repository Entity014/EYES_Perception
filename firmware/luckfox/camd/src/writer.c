#include "writer.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef enum { WR_OPEN, WR_DATA, WR_CLOSE } wr_op_t;

#define WR_PATH_MAX 256  /* incl. NUL */
#define WR_LINE_MAX 64   /* incl. NUL */

struct wr_msg {
    wr_op_t op;
    char path[WR_PATH_MAX];     /* OPEN: file; CLOSE: index */
    char dir[WR_PATH_MAX];      /* OPEN */
    char line[WR_LINE_MAX];     /* CLOSE */
    uint8_t *data;      /* OPEN: init copy; DATA: owned buffer */
    size_t len;
    wr_msg_t *next;
};

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int write_all(int fd, const uint8_t *p, size_t n) {
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static void fail(writer_t *w, int err) {
    pthread_mutex_lock(&w->mu);
    if (!w->error) w->error = err ? err : EIO;
    pthread_mutex_unlock(&w->mu);
}

static void *run(void *arg) {
    writer_t *w = arg;
    int fd = -1;
    uint64_t last_sync = 0;
    for (;;) {
        pthread_mutex_lock(&w->mu);
        while ((!w->head || w->hold) && !(w->stopping && !w->head)) pthread_cond_wait(&w->cv, &w->mu);
        if (!w->head) { pthread_mutex_unlock(&w->mu); break; }        /* stopping and drained */
        wr_msg_t *m = w->head;
        w->head = m->next;
        if (!w->head) w->tail = NULL;
        w->busy = 1;                                    /* DATA stays counted in queued until written */
        pthread_mutex_unlock(&w->mu);

        size_t wrote = 0;
        if (m->op == WR_OPEN) {
            if (fd >= 0) close(fd);
            if (mkdir(m->dir, 0755) != 0 && errno != EEXIST) { fail(w, errno); fd = -1; }
            else if ((fd = open(m->path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)) < 0) fail(w, errno);
            else if (write_all(fd, m->data, m->len) != 0) { fail(w, errno); close(fd); fd = -1; }
            else wrote = m->len;
            last_sync = mono_ms();
        } else if (m->op == WR_DATA) {
            if (fd >= 0) {
                if (write_all(fd, m->data, m->len) != 0) { fail(w, errno); close(fd); fd = -1; }
                else wrote = m->len;
                uint64_t now = mono_ms();
                if (fd >= 0 && now - last_sync >= w->sync_ms) {
                    if (fdatasync(fd) != 0) fail(w, errno);
                    last_sync = now;
                }
            }
        } else {                                        /* WR_CLOSE */
            if (fd >= 0) {
                if (fdatasync(fd) != 0) fail(w, errno);
                close(fd);
                fd = -1;
                int ifd = open(m->path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
                if (ifd < 0) {
                    if (errno != ENOENT) fail(w, errno);    /* ENOENT: the session was deleted meanwhile */
                } else if (write_all(ifd, (const uint8_t *)m->line, strlen(m->line)) != 0) {
                    fail(w, errno);
                }
                if (ifd >= 0) { fdatasync(ifd); close(ifd); }
            }
        }
        wr_op_t m_op = m->op;
        size_t m_len = m->len;
        free(m->data);
        free(m);

        pthread_mutex_lock(&w->mu);
        if (m_op == WR_DATA) w->queued -= m_len;
        w->written += wrote;
        w->busy = 0;
        pthread_cond_broadcast(&w->cv);                 /* wake writer_wait_idle */
        pthread_mutex_unlock(&w->mu);
    }
    if (fd >= 0) { fdatasync(fd); close(fd); }
    return NULL;
}

int writer_start(writer_t *w, size_t max_queued, unsigned sync_ms) {
    memset(w, 0, sizeof *w);
    w->max_queued = max_queued;
    w->sync_ms = sync_ms;
    pthread_mutex_init(&w->mu, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);   /* /api/time may step the wall clock */
    pthread_cond_init(&w->cv, &ca);
    pthread_condattr_destroy(&ca);
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, &old);            /* signals stay with the main thread */
    int rc = pthread_create(&w->thread, NULL, run, w);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (rc != 0) return -1;
    w->started = 1;
    return 0;
}

void writer_stop(writer_t *w) {
    if (!w->started) return;
    pthread_mutex_lock(&w->mu);
    w->stopping = 1;
    w->hold = 0;
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->mu);
    pthread_join(w->thread, NULL);
    pthread_mutex_destroy(&w->mu);
    pthread_cond_destroy(&w->cv);
    w->started = 0;
}

static void push(writer_t *w, wr_msg_t *m) {
    m->next = NULL;
    if (w->tail) w->tail->next = m; else w->head = m;
    w->tail = m;
    pthread_cond_broadcast(&w->cv);
}

int writer_open(writer_t *w, const char *dir, const char *path, const uint8_t *init, size_t len) {
    if (strlen(dir) >= WR_PATH_MAX || strlen(path) >= WR_PATH_MAX) return -1;     /* refuse, never truncate */
    wr_msg_t *m = calloc(1, sizeof *m);
    if (!m || !(m->data = malloc(len ? len : 1))) { free(m); return -1; }
    m->op = WR_OPEN;
    snprintf(m->dir, sizeof m->dir, "%s", dir);
    snprintf(m->path, sizeof m->path, "%s", path);
    memcpy(m->data, init, len);
    m->len = len;
    pthread_mutex_lock(&w->mu);
    push(w, m);
    pthread_mutex_unlock(&w->mu);
    return 0;
}

int writer_write(writer_t *w, uint8_t *data, size_t len) {
    pthread_mutex_lock(&w->mu);
    if (w->queued + len > w->max_queued) { pthread_mutex_unlock(&w->mu); return -1; }
    wr_msg_t *m = calloc(1, sizeof *m);
    if (!m) { pthread_mutex_unlock(&w->mu); return -1; }
    m->op = WR_DATA;
    m->data = data;
    m->len = len;
    w->queued += len;
    push(w, m);
    pthread_mutex_unlock(&w->mu);
    return 0;
}

int writer_close(writer_t *w, const char *index_path, const char *index_line) {
    if (strlen(index_path) >= WR_PATH_MAX || strlen(index_line) >= WR_LINE_MAX) return -1;
    wr_msg_t *m = calloc(1, sizeof *m);
    if (!m) return -1;
    m->op = WR_CLOSE;
    snprintf(m->path, sizeof m->path, "%s", index_path);
    snprintf(m->line, sizeof m->line, "%s", index_line);
    pthread_mutex_lock(&w->mu);
    push(w, m);
    pthread_mutex_unlock(&w->mu);
    return 0;
}

int writer_error(writer_t *w) {
    pthread_mutex_lock(&w->mu);
    int e = w->error;
    pthread_mutex_unlock(&w->mu);
    return e;
}

void writer_clear_error(writer_t *w) {
    pthread_mutex_lock(&w->mu);
    w->error = 0;
    pthread_mutex_unlock(&w->mu);
}

size_t writer_queued(writer_t *w) {
    pthread_mutex_lock(&w->mu);
    size_t q = w->queued;
    pthread_mutex_unlock(&w->mu);
    return q;
}

int writer_idle(writer_t *w) {
    pthread_mutex_lock(&w->mu);
    int idle = !w->head && !w->busy;
    pthread_mutex_unlock(&w->mu);
    return idle;
}

void writer_wait_idle(writer_t *w) {
    pthread_mutex_lock(&w->mu);
    while (w->head || w->busy) pthread_cond_wait(&w->cv, &w->mu);
    pthread_mutex_unlock(&w->mu);
}

int writer_wait_idle_ms(writer_t *w, unsigned timeout_ms) {
    struct timespec dl;
    clock_gettime(CLOCK_MONOTONIC, &dl);
    dl.tv_sec += timeout_ms / 1000u;
    dl.tv_nsec += (long)(timeout_ms % 1000u) * 1000000L;
    if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&w->mu);
    int rc = 0;
    while (w->head || w->busy) {
        if (pthread_cond_timedwait(&w->cv, &w->mu, &dl) == ETIMEDOUT) {
            rc = (w->head || w->busy) ? -1 : 0;
            break;
        }
    }
    pthread_mutex_unlock(&w->mu);
    return rc;
}

void writer_hold(writer_t *w, int on) {
    pthread_mutex_lock(&w->mu);
    w->hold = on;
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->mu);
}
