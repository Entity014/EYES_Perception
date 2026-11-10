/* SD-card writer thread (spec §3, §5.2): the only code that blocks on the card.
 * The main loop queues OPEN / DATA / CLOSE messages; the thread performs them in order,
 * calls fdatasync every sync_ms while a file is open, and on CLOSE syncs, closes and appends
 * a line to the session index. Errors are latched and read with writer_error(); a CLOSE whose
 * session folder was deleted meanwhile (index ENOENT) is not an error. */
#pragma once
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

typedef struct wr_msg wr_msg_t;

typedef struct {
    pthread_t thread;
    pthread_mutex_t mu;
    pthread_cond_t cv;          /* work available / queue drained */
    wr_msg_t *head, *tail;
    size_t queued;              /* DATA bytes queued or being written (the in-flight buffer counts) */
    size_t max_queued;
    unsigned sync_ms;
    int busy;                   /* the thread is processing a message */
    int stopping;
    int hold;                   /* tests: pause processing */
    int error;                  /* first errno seen, 0 = none */
    uint64_t written;           /* bytes written to files */
    int started;
} writer_t;

int writer_start(writer_t *w, size_t max_queued, unsigned sync_ms);   /* 0 or -1 */
void writer_stop(writer_t *w);                                        /* drains the queue, joins */

/* Create dir if needed and start a new file with these first bytes. 0 or -1 (out of memory). */
int writer_open(writer_t *w, const char *dir, const char *path, const uint8_t *init, size_t len);
/* Queue bytes for the open file; takes ownership of data (malloc'd) on success.
 * Returns -1 without taking ownership if max_queued would be exceeded. */
int writer_write(writer_t *w, uint8_t *data, size_t len);
/* Sync and close the file, then append index_line to index_path. 0 or -1. */
int writer_close(writer_t *w, const char *index_path, const char *index_line);

int writer_error(writer_t *w);          /* errno of the first failure, 0 if none */
void writer_clear_error(writer_t *w);
/* DATA bytes not yet written: queued messages plus the buffer being written right now. */
size_t writer_queued(writer_t *w);
int writer_idle(writer_t *w);           /* 1 if nothing is queued and nothing is being processed */
void writer_wait_idle(writer_t *w);     /* block until every queued message is done */
/* Like writer_wait_idle, but gives up after timeout_ms. 0 = idle, -1 = still busy. */
int writer_wait_idle_ms(writer_t *w, unsigned timeout_ms);
void writer_hold(writer_t *w, int on);  /* tests only */
