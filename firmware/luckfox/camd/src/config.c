#include "config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void cfg_defaults(cfg_t *c) {
    memset(c, 0, sizeof *c);
    snprintf(c->rtsp_url, sizeof c->rtsp_url, "rtsp://127.0.0.1:554/live/0");
    c->http_port = 80;
    snprintf(c->rec_dir, sizeof c->rec_dir, "/rec");
    c->segment_sec = 300;
    c->min_free_mb = 200;
    c->max_used_mb = 4500;
}

static int set_int(int *dst, const char *v, int lo, int hi) {
    char *end;
    long n = strtol(v, &end, 10);
    if (*v == '\0' || *end != '\0' || n < lo || n > hi) return -1;
    *dst = (int)n;
    return 0;
}

static int set_str(char *dst, size_t cap, const char *v) {
    if (strlen(v) >= cap) return -1;
    strcpy(dst, v);
    return 0;
}

int cfg_set(cfg_t *c, const char *kv) {
    const char *eq = strchr(kv, '=');
    if (!eq) return -1;
    size_t klen = (size_t)(eq - kv);
    const char *v = eq + 1;
#define KEY(name) (klen == sizeof(name) - 1 && strncmp(kv, name, klen) == 0)
    if (KEY("rtsp_url")) return set_str(c->rtsp_url, sizeof c->rtsp_url, v);
    if (KEY("http_port")) return set_int(&c->http_port, v, 1, 65535);
    if (KEY("web_dir")) return set_str(c->web_dir, sizeof c->web_dir, v);
    if (KEY("rec_dir")) return strlen(v) > CFG_REC_DIR_MAX ? -1 : set_str(c->rec_dir, sizeof c->rec_dir, v);
    if (KEY("segment_sec")) return set_int(&c->segment_sec, v, 10, 3600);
    if (KEY("min_free_mb")) return set_int(&c->min_free_mb, v, 0, 1 << 20);
    if (KEY("max_used_mb")) return set_int(&c->max_used_mb, v, 1, 1 << 20);
#undef KEY
    return -1;
}

int cfg_parse(cfg_t *c, const char *text) {
    int lineno = 0;
    const char *p = text;
    while (*p) {
        lineno++;
        const char *nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) : strlen(p);
        char line[600];
        if (n >= sizeof line) return lineno;
        memcpy(line, p, n);
        line[n] = '\0';
        /* trim */
        char *s = line, *e = line + n;
        while (*s && isspace((unsigned char)*s)) s++;
        while (e > s && isspace((unsigned char)e[-1])) *--e = '\0';
        if (*s && *s != '#' && cfg_set(c, s) != 0) return lineno;
        p = nl ? nl + 1 : p + n;
    }
    return 0;
}

int cfg_load(cfg_t *c, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = '\0';
    return cfg_parse(c, buf);
}
