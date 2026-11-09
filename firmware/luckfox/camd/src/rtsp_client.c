#include "rtsp_client.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#include "ws.h"   /* base64_decode */

#define KEEPALIVE_MS 25000
#define STALL_MS 5000
#define BACKOFF_MIN_MS 1000
#define BACKOFF_MAX_MS 5000

/* ---------- pure helpers ---------- */

static void copy(char *dst, size_t cap, const char *src) {   /* truncating strcpy */
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}


int rtsp_parse_url(const char *url, char *host, size_t host_cap, int *port) {
    if (strncmp(url, "rtsp://", 7) != 0) return -1;
    const char *h = url + 7;
    size_t hl = strcspn(h, ":/");
    if (hl == 0 || hl >= host_cap) return -1;
    memcpy(host, h, hl);
    host[hl] = '\0';
    struct in_addr tmp;
    if (inet_pton(AF_INET, host, &tmp) != 1) return -1;
    *port = 554;
    if (h[hl] == ':') {
        char *end;
        long p = strtol(h + hl + 1, &end, 10);
        if (p <= 0 || p > 65535 || (*end != '/' && *end != '\0')) return -1;
        *port = (int)p;
    }
    return 0;
}

static int hdr(const char *line, size_t n, const char *name, char *out, size_t cap) {
    size_t k = strlen(name);
    if (n <= k || strncasecmp(line, name, k) != 0 || line[k] != ':') return 0;
    k++;
    while (k < n && line[k] == ' ') k++;
    size_t v = n - k;
    if (v >= cap) v = cap - 1;
    memcpy(out, line + k, v);
    out[v] = '\0';
    return 1;
}

long rtsp_parse_response(const uint8_t *buf, size_t len, rtsp_resp_t *r) {
    const char *s = (const char *)buf;
    const char *hend = NULL;
    for (size_t i = 0; i + 3 < len; i++)
        if (s[i] == '\r' && s[i + 1] == '\n' && s[i + 2] == '\r' && s[i + 3] == '\n') { hend = s + i; break; }
    if (!hend) return len > 16384 ? -1 : 0;
    memset(r, 0, sizeof *r);
    if (len < 12 || strncmp(s, "RTSP/1.0 ", 9) != 0) return -1;
    r->status = atoi(s + 9);
    size_t clen = 0;
    /* the status line's '\n' can sit one byte past hend ("\r\n\r\n" with no headers) */
    const char *nl = memchr(s, '\n', (size_t)(hend - s) + 2);
    if (!nl) return -1;
    const char *line = nl + 1;
    char v[256];
    while (line < hend) {
        const char *eol = memchr(line, '\r', (size_t)(hend - line) + 1);
        size_t n = (size_t)(eol - line);
        if (hdr(line, n, "CSeq", v, sizeof v)) r->cseq = atoi(v);
        else if (hdr(line, n, "Session", v, sizeof v)) {
            v[strcspn(v, ";")] = '\0';
            copy(r->session, sizeof r->session, v);
        } else if (hdr(line, n, "Content-Base", v, sizeof v)) copy(r->content_base, sizeof r->content_base, v);
        else if (hdr(line, n, "Content-Length", v, sizeof v)) clen = (size_t)strtoul(v, NULL, 10);
        line = eol + 2;
    }
    size_t head = (size_t)(hend - s) + 4;
    if (clen > 16384) return -1;
    if (len < head + clen) return 0;
    r->body = s + head;
    r->body_len = clen;
    return (long)(head + clen);
}

int sdp_parse(const char *sdp, size_t len, const char *base_url, sdp_info_t *out) {
    memset(out, 0, sizeof *out);
    out->payload_type = -1;
    int in_video = 0;
    char control[256] = "";
    const char *p = sdp, *end = sdp + len;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        if (!eol) eol = end;
        size_t n = (size_t)(eol - p);
        if (n && p[n - 1] == '\r') n--;
        char line[600];
        if (n >= sizeof line) n = sizeof line - 1;
        memcpy(line, p, n);
        line[n] = '\0';
        if (!strncmp(line, "m=", 2)) {
            in_video = !strncmp(line, "m=video ", 8);
            if (in_video) {
                const char *last = strrchr(line, ' ');
                out->payload_type = last ? atoi(last + 1) : -1;
            }
        } else if (in_video && !strncmp(line, "a=control:", 10)) {
            copy(control, sizeof control, line + 10);
        } else if (in_video && !strncmp(line, "a=fmtp:", 7)) {
            const char *sp = strstr(line, "sprop-parameter-sets=");
            if (sp) {
                sp += 21;
                size_t k = strcspn(sp, "; ");
                if (k >= sizeof out->sprop) k = sizeof out->sprop - 1;
                memcpy(out->sprop, sp, k);
                out->sprop[k] = '\0';
            }
        }
        p = eol + 1;
    }
    if (out->payload_type < 0) return -1;
    if (!control[0] || !strcmp(control, "*")) {
        snprintf(out->control, sizeof out->control, "%s", base_url);
    } else if (!strncmp(control, "rtsp://", 7)) {
        snprintf(out->control, sizeof out->control, "%s", control);
    } else {
        size_t bl = strlen(base_url);
        const char *slash = (bl && base_url[bl - 1] == '/') ? "" : "/";
        snprintf(out->control, sizeof out->control, "%s%s%s", base_url, slash, control);
    }
    return 0;
}

/* ---------- client ---------- */

int rtsp_client_init(rtsp_client_t *c, const char *url, rtsp_rtp_fn on_rtp, rtsp_param_fn on_param, void *ctx) {
    memset(c, 0, sizeof *c);
    c->fd = -1;
    c->on_rtp = on_rtp;
    c->on_param = on_param;
    c->ctx = ctx;
    c->backoff_ms = BACKOFF_MIN_MS;
    if (strlen(url) >= sizeof c->url) return -1;
    strcpy(c->url, url);
    return rtsp_parse_url(url, c->host, sizeof c->host, &c->port);
}

void rtsp_client_close(rtsp_client_t *c, uint64_t now_ms) {
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->state = RTSP_IDLE;
    c->ilen = c->olen = c->ooff = 0;
    c->session[0] = '\0';
    c->retry_at_ms = now_ms + (uint64_t)c->backoff_ms;
    c->backoff_ms = c->backoff_ms * 2 > BACKOFF_MAX_MS ? BACKOFF_MAX_MS : c->backoff_ms * 2;
}

static void flush_out(rtsp_client_t *c, uint64_t now) {
    while (c->ooff < c->olen) {
        ssize_t w = send(c->fd, c->obuf + c->ooff, c->olen - c->ooff, MSG_NOSIGNAL);
        if (w > 0) { c->ooff += (size_t)w; continue; }
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
        rtsp_client_close(c, now);
        return;
    }
    c->ooff = c->olen = 0;
}

static void send_req(rtsp_client_t *c, const char *method, const char *url, const char *extra, uint64_t now) {
    c->cseq++;
    char sess[160] = "";
    if (c->session[0]) snprintf(sess, sizeof sess, "Session: %s\r\n", c->session);
    int n = snprintf(c->obuf + c->olen, sizeof c->obuf - c->olen,
                     "%s %s RTSP/1.0\r\nCSeq: %d\r\nUser-Agent: camd\r\n%s%s\r\n",
                     method, url, c->cseq, sess, extra ? extra : "");
    if (n < 0 || (size_t)n >= sizeof c->obuf - c->olen) { rtsp_client_close(c, now); return; }
    c->olen += (size_t)n;
    flush_out(c, now);
}

static void start_connect(rtsp_client_t *c, uint64_t now) {
    c->fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (c->fd < 0) { rtsp_client_close(c, now); return; }
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)c->port) };
    inet_pton(AF_INET, c->host, &a.sin_addr);
    int one = 1;
    setsockopt(c->fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    if (connect(c->fd, (struct sockaddr *)&a, sizeof a) == 0 || errno == EINPROGRESS) {
        c->state = RTSP_CONNECTING;
        c->last_rtp_ms = now;      /* connect + handshake share the stall timeout */
    } else {
        rtsp_client_close(c, now);
    }
}

static void on_response(rtsp_client_t *c, const rtsp_resp_t *r, uint64_t now) {
    if (c->state == RTSP_PLAYING) return;                 /* keepalive answer */
    if (r->status != 200 || r->cseq != c->cseq) { rtsp_client_close(c, now); return; }
    switch (c->state) {
    case RTSP_OPTIONS:
        c->state = RTSP_DESCRIBE;
        send_req(c, "DESCRIBE", c->url, "Accept: application/sdp\r\n", now);
        break;
    case RTSP_DESCRIBE: {
        const char *base = r->content_base[0] ? r->content_base : c->url;
        if (sdp_parse(r->body, r->body_len, base, &c->sdp) != 0) { rtsp_client_close(c, now); return; }
        /* parameter sets announced in SDP (comma-separated base64) */
        char *save = NULL, tmp[sizeof c->sdp.sprop];
        snprintf(tmp, sizeof tmp, "%s", c->sdp.sprop);
        for (char *tok = strtok_r(tmp, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            uint8_t nal[256];
            long n = base64_decode(tok, strlen(tok), nal, sizeof nal);
            if (n > 0 && c->on_param) c->on_param(c->ctx, nal, (size_t)n);
        }
        c->state = RTSP_SETUP;
        send_req(c, "SETUP", c->sdp.control, "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n", now);
        break;
    }
    case RTSP_SETUP:
        if (!r->session[0]) { rtsp_client_close(c, now); return; }
        snprintf(c->session, sizeof c->session, "%s", r->session);
        c->state = RTSP_PLAY;
        send_req(c, "PLAY", c->url, "Range: npt=0.000-\r\n", now);
        break;
    case RTSP_PLAY:
        c->state = RTSP_PLAYING;
        c->generation++;
        c->backoff_ms = BACKOFF_MIN_MS;
        c->last_keepalive_ms = now;
        c->last_rtp_ms = now;
        break;
    default:
        break;
    }
}

static void process_input(rtsp_client_t *c, uint64_t now) {
    size_t off = 0;
    while (off < c->ilen && c->fd >= 0) {
        uint8_t *p = c->ibuf + off;
        size_t avail = c->ilen - off;
        if (p[0] == '$') {                                 /* interleaved binary data */
            if (avail < 4) break;
            size_t n = (size_t)((p[2] << 8) | p[3]);
            if (avail < 4 + n) break;
            if (p[1] == 0 && c->state == RTSP_PLAYING) {
                c->last_rtp_ms = now;
                c->on_rtp(c->ctx, p + 4, n);
            }
            off += 4 + n;
        } else if (avail >= 5 && memcmp(p, "RTSP/", 5) == 0) {
            rtsp_resp_t r;
            long used = rtsp_parse_response(p, avail, &r);
            if (used == 0) break;
            if (used < 0) { rtsp_client_close(c, now); return; }
            off += (size_t)used;
            int fd = c->fd;
            on_response(c, &r, now);
            if (c->fd != fd) return;                      /* closed: input buffer was reset */
        } else if (avail < 5) {
            break;
        } else {
            rtsp_client_close(c, now);                    /* out of sync */
            return;
        }
    }
    if (c->fd < 0) return;
    memmove(c->ibuf, c->ibuf + off, c->ilen - off);
    c->ilen -= off;
}

int rtsp_client_pollfd(const rtsp_client_t *c, struct pollfd *pfd) {
    if (c->fd < 0) return 0;
    pfd->fd = c->fd;
    pfd->events = POLLIN;
    if (c->state == RTSP_CONNECTING || c->ooff < c->olen) pfd->events |= POLLOUT;
    pfd->revents = 0;
    return 1;
}

void rtsp_client_handle(rtsp_client_t *c, short revents, uint64_t now) {
    if (c->fd < 0) return;
    if (c->state == RTSP_CONNECTING) {
        if (!(revents & (POLLOUT | POLLERR | POLLHUP))) return;
        int err = 0;
        socklen_t l = sizeof err;
        getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &err, &l);
        if (err) { rtsp_client_close(c, now); return; }
        c->state = RTSP_OPTIONS;
        send_req(c, "OPTIONS", c->url, NULL, now);
        return;
    }
    if (revents & (POLLERR | POLLNVAL)) { rtsp_client_close(c, now); return; }
    if (revents & POLLOUT) flush_out(c, now);
    if (c->fd >= 0 && (revents & (POLLIN | POLLHUP))) {
        ssize_t r = recv(c->fd, c->ibuf + c->ilen, sizeof c->ibuf - c->ilen, 0);
        if (r > 0) {
            c->ilen += (size_t)r;
            process_input(c, now);
            if (c->fd >= 0 && c->ilen == sizeof c->ibuf) rtsp_client_close(c, now);   /* frame too big */
        } else if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            rtsp_client_close(c, now);
        }
    }
}

void rtsp_client_tick(rtsp_client_t *c, uint64_t now) {
    if (c->state == RTSP_IDLE) {
        if (now >= c->retry_at_ms) start_connect(c, now);
        return;
    }
    if (now - c->last_rtp_ms > STALL_MS) { rtsp_client_close(c, now); return; }
    if (c->state == RTSP_PLAYING && now - c->last_keepalive_ms > KEEPALIVE_MS) {
        c->last_keepalive_ms = now;
        send_req(c, "OPTIONS", c->url, NULL, now);
    }
}
