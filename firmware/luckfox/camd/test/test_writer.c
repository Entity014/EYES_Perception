#include "test.h"
#include "writer.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static char tmp[64];

static size_t file_size(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 ? (size_t)st.st_size : (size_t)-1;
}

static uint8_t *dup_bytes(const char *s) {
    uint8_t *b = malloc(strlen(s));
    memcpy(b, s, strlen(s));
    return b;
}

static void writes_file_and_index(void) {
    writer_t w;
    CHECK_EQ(writer_start(&w, 1 << 20, 5000), 0);
    char dir[128], file[160], idx[160];
    snprintf(dir, sizeof dir, "%s/s1", tmp);
    snprintf(file, sizeof file, "%s/001.mp4", dir);
    snprintf(idx, sizeof idx, "%s/index", dir);
    CHECK_EQ(writer_open(&w, dir, file, (const uint8_t *)"INIT", 4), 0);
    CHECK_EQ(writer_write(&w, dup_bytes("hello "), 6), 0);
    CHECK_EQ(writer_write(&w, dup_bytes("world"), 5), 0);
    CHECK_EQ(writer_close(&w, idx, "001 1500\n"), 0);
    writer_wait_idle(&w);
    CHECK_EQ(writer_error(&w), 0);
    CHECK_EQ(w.written, 15);
    FILE *f = fopen(file, "rb");
    char buf[32] = { 0 };
    CHECK(f && fread(buf, 1, sizeof buf, f) == 15);
    if (f) fclose(f);
    CHECK_STR(buf, "INIThello world");
    f = fopen(idx, "r");
    char line[32] = { 0 };
    CHECK(f && fgets(line, sizeof line, f));
    if (f) fclose(f);
    CHECK_STR(line, "001 1500\n");
    writer_stop(&w);
    unlink(file); unlink(idx); rmdir(dir);
}

static void bounded_queue_rejects_without_taking_ownership(void) {
    writer_t w;
    writer_start(&w, 10, 5000);
    char dir[128], file[160];
    snprintf(dir, sizeof dir, "%s/s2", tmp);
    snprintf(file, sizeof file, "%s/001.mp4", dir);
    writer_hold(&w, 1);                                 /* simulate a stalled card */
    writer_open(&w, dir, file, (const uint8_t *)"I", 1);
    uint8_t *a = dup_bytes("12345678");
    uint8_t *b = dup_bytes("abcdef");
    CHECK_EQ(writer_write(&w, a, 8), 0);
    CHECK_EQ(writer_queued(&w), 8);
    CHECK_EQ(writer_write(&w, b, 6), -1);               /* 8 + 6 > 10: caller still owns b */
    free(b);
    writer_hold(&w, 0);
    writer_wait_idle(&w);
    CHECK_EQ(writer_queued(&w), 0);
    CHECK_EQ(file_size(file), 9);
    writer_stop(&w);
    unlink(file); rmdir(dir);
}

static void latches_errors(void) {
    writer_t w;
    writer_start(&w, 1 << 20, 5000);
    writer_open(&w, "/proc/camd-no-such-dir", "/proc/camd-no-such-dir/001.mp4", (const uint8_t *)"I", 1);
    writer_write(&w, dup_bytes("x"), 1);                /* dropped: no open file */
    writer_wait_idle(&w);
    CHECK(writer_error(&w) != 0);
    CHECK_EQ(w.written, 0);
    writer_clear_error(&w);
    CHECK_EQ(writer_error(&w), 0);
    writer_stop(&w);
}

static void stop_drains_queue(void) {
    writer_t w;
    writer_start(&w, 1 << 20, 0);                       /* sync after every write */
    char dir[128], file[160];
    snprintf(dir, sizeof dir, "%s/s3", tmp);
    snprintf(file, sizeof file, "%s/001.mp4", dir);
    writer_open(&w, dir, file, (const uint8_t *)"I", 1);
    for (int i = 0; i < 100; i++) writer_write(&w, dup_bytes("0123456789"), 10);
    writer_stop(&w);                                    /* returns only after everything is on disk */
    CHECK_EQ(file_size(file), 1001);
    unlink(file); rmdir(dir);
}

static int popped(writer_t *w) {
    pthread_mutex_lock(&w->mu);
    int p = w->head == NULL && w->busy;
    pthread_mutex_unlock(&w->mu);
    return p;
}

/* M2: the buffer being written still counts against max_queued. A FIFO nobody reads stalls the write. */
static void in_flight_bytes_stay_queued(void) {
    char dir[128], fifo[160];
    snprintf(dir, sizeof dir, "%s/s4", tmp);
    snprintf(fifo, sizeof fifo, "%s/001.mp4", dir);
    mkdir(dir, 0755);
    CHECK_EQ(mkfifo(fifo, 0644), 0);
    int rd = open(fifo, O_RDONLY | O_NONBLOCK);         /* lets the writer's open() succeed */
    writer_t w;
    size_t big = 256 * 1024;                            /* larger than the pipe: write() blocks */
    writer_start(&w, big, 5000);
    writer_open(&w, dir, fifo, (const uint8_t *)"I", 1);
    uint8_t *data = calloc(1, big);
    CHECK_EQ(writer_write(&w, data, big), 0);
    for (int i = 0; i < 2000 && !popped(&w); i++) usleep(1000);
    usleep(20000);
    CHECK(popped(&w));                                  /* the DATA message is in flight */
    CHECK_EQ(writer_queued(&w), big);
    CHECK(!writer_idle(&w));
    uint8_t *more = dup_bytes("x");
    CHECK_EQ(writer_write(&w, more, 1), -1);            /* bound includes the in-flight buffer */
    free(more);
    uint8_t sink[65536];
    int fl = fcntl(rd, F_GETFL);
    fcntl(rd, F_SETFL, fl & ~O_NONBLOCK);
    size_t got = 0;
    while (got < big + 1) { ssize_t k = read(rd, sink, sizeof sink); if (k <= 0) break; got += (size_t)k; }
    writer_wait_idle(&w);
    CHECK_EQ(got, big + 1);
    CHECK_EQ(writer_queued(&w), 0);
    CHECK(writer_idle(&w));
    writer_stop(&w);
    close(rd);
    unlink(fifo); rmdir(dir);
}

static void long_paths_are_refused(void) {
    writer_t w;
    writer_start(&w, 1 << 20, 5000);
    char longp[301], line[80];
    memset(longp, 'p', sizeof longp - 1);
    longp[sizeof longp - 1] = '\0';
    CHECK_EQ(writer_open(&w, tmp, longp, (const uint8_t *)"I", 1), -1);       /* 300-char path: refused, not truncated */
    CHECK_EQ(writer_open(&w, longp, "/tmp/x.mp4", (const uint8_t *)"I", 1), -1);
    CHECK_EQ(writer_queued(&w), 0);
    memset(line, '1', sizeof line - 1);
    line[sizeof line - 1] = '\0';
    CHECK_EQ(writer_close(&w, "/tmp/camd-index", line), -1);                  /* 79-char index line: refused */
    writer_wait_idle(&w);
    CHECK_EQ(writer_error(&w), 0);
    writer_stop(&w);
}

TEST_MAIN(snprintf(tmp, sizeof tmp, "/tmp/camd-writer-XXXXXX"); if (!mkdtemp(tmp)) return 1;
          RUN(writes_file_and_index); RUN(bounded_queue_rejects_without_taking_ownership);
          RUN(latches_errors); RUN(stop_drains_queue); RUN(in_flight_bytes_stay_queued); RUN(long_paths_are_refused); rmdir(tmp))
