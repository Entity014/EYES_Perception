#include "test.h"
#include "rtsp_client.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

static const uint8_t SPS[] = {
    0x67, 0x64, 0x10, 0x28, 0xac, 0x1b, 0x1a, 0xa0, 0x78, 0x02, 0x27, 0xe5, 0x9b, 0x80, 0x80, 0x80,
    0xa0, 0x00, 0x00, 0x03, 0x00, 0x20, 0x00, 0x00, 0x07, 0x91, 0xe1, 0x10, 0x8d, 0x40,
};
static const uint8_t PPS[] = { 0x68, 0xef, 0x31, 0xb2, 0x1b };
#define SPROP "Z2QQKKwbGqB4Aiflm4CAgKAAAAMAIAAAB5HhEI1A,aO8xshs="

static void parses_urls(void) {
    char host[64]; int port;
    CHECK_EQ(rtsp_parse_url("rtsp://172.32.0.93:554/live/0", host, sizeof host, &port), 0);
    CHECK_STR(host, "172.32.0.93"); CHECK_EQ(port, 554);
    CHECK_EQ(rtsp_parse_url("rtsp://127.0.0.1/live/0", host, sizeof host, &port), 0);
    CHECK_EQ(port, 554);
    CHECK_EQ(rtsp_parse_url("rtsp://camera.local/live/0", host, sizeof host, &port), -1);   /* numeric only */
    CHECK_EQ(rtsp_parse_url("http://1.2.3.4/x", host, sizeof host, &port), -1);
    CHECK_EQ(rtsp_parse_url("rtsp://1.2.3.4:0/x", host, sizeof host, &port), -1);
}

static void parses_responses(void) {
    const char ok[] = "RTSP/1.0 200 OK\r\nCSeq: 3\r\nSession: 7A3F;timeout=60\r\n\r\n";
    rtsp_resp_t r;
    CHECK_EQ(rtsp_parse_response((const uint8_t *)ok, sizeof ok - 1, &r), (long)sizeof ok - 1);
    CHECK_EQ(r.status, 200); CHECK_EQ(r.cseq, 3); CHECK_STR(r.session, "7A3F");
    const char bare[] = "RTSP/1.0 200 OK\r\n\r\n";
    CHECK_EQ(rtsp_parse_response((const uint8_t *)bare, sizeof bare - 1, &r), (long)sizeof bare - 1);
    CHECK_EQ(r.status, 200); CHECK_EQ(r.cseq, 0); CHECK_STR(r.session, "");
    const char body[] = "RTSP/1.0 200 OK\r\nCSeq: 2\r\nContent-Base: rtsp://1.2.3.4/live/0/\r\nContent-Length: 4\r\n\r\nv=0\n";
    CHECK_EQ(rtsp_parse_response((const uint8_t *)body, sizeof body - 2, &r), 0);    /* body incomplete */
    CHECK_EQ(rtsp_parse_response((const uint8_t *)body, sizeof body - 1, &r), (long)sizeof body - 1);
    CHECK_STR(r.content_base, "rtsp://1.2.3.4/live/0/");
    CHECK_EQ(r.body_len, 4);
    CHECK_EQ(rtsp_parse_response((const uint8_t *)"HTTP/1.1 200 OK\r\n\r\n", 19, &r), -1);
}

static void parses_sdp(void) {
    const char sdp[] = "v=0\r\nm=audio 0 RTP/AVP 8\r\na=control:track2\r\n"
                       "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n"
                       "a=fmtp:96 packetization-mode=1; sprop-parameter-sets=" SPROP "; profile-level-id=641028\r\n"
                       "a=control:track1\r\n";
    sdp_info_t s;
    CHECK_EQ(sdp_parse(sdp, sizeof sdp - 1, "rtsp://1.2.3.4/live/0", &s), 0);
    CHECK_EQ(s.payload_type, 96);
    CHECK_STR(s.control, "rtsp://1.2.3.4/live/0/track1");
    CHECK_STR(s.sprop, SPROP);
    CHECK_EQ(sdp_parse(sdp, sizeof sdp - 1, "rtsp://1.2.3.4/live/0/", &s), 0);
    CHECK_STR(s.control, "rtsp://1.2.3.4/live/0/track1");
    const char abs[] = "m=video 0 RTP/AVP 97\na=control:rtsp://9.9.9.9/x/trackID=0\n";
    CHECK_EQ(sdp_parse(abs, sizeof abs - 1, "rtsp://1.2.3.4/live/0", &s), 0);
    CHECK_STR(s.control, "rtsp://9.9.9.9/x/trackID=0");
    CHECK_EQ(s.payload_type, 97);
    CHECK_EQ(sdp_parse("v=0\n", 4, "rtsp://1.2.3.4/", &s), -1);
}

/* ---- fake camera ---- */
typedef struct {
    int lfd, fd, port;
    char in[8192]; size_t ilen;
    char setup_url[300];
    int sent_media;
} fake_t;

static int params_seen, rtp_seen, rtp_bytes_ok;
static void on_param(void *ctx, const uint8_t *nal, size_t len) {
    (void)ctx;
    if ((len == sizeof SPS && !memcmp(nal, SPS, len)) || (len == sizeof PPS && !memcmp(nal, PPS, len))) params_seen++;
}
static void on_rtp(void *ctx, const uint8_t *pkt, size_t len) {
    (void)ctx;
    rtp_seen++;
    if (len == 16 && pkt[0] == 0x80 && pkt[15] == (uint8_t)rtp_seen) rtp_bytes_ok++;
}

static void fake_start(fake_t *f) {
    memset(f, 0, sizeof *f);
    f->fd = -1;
    f->lfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int one = 1;
    setsockopt(f->lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    bind(f->lfd, (struct sockaddr *)&a, sizeof a);
    listen(f->lfd, 4);
    socklen_t l = sizeof a;
    getsockname(f->lfd, (struct sockaddr *)&a, &l);
    f->port = ntohs(a.sin_port);
}

static void fake_reply(fake_t *f, const char *req) {
    char method[16] = "", url[300] = "";
    sscanf(req, "%15s %299s", method, url);
    int cseq = 0;
    const char *cs = strstr(req, "CSeq: ");
    if (cs) cseq = atoi(cs + 6);
    char out[2048];
    int n;
    if (!strcmp(method, "DESCRIBE")) {
        char sdp[600];
        int sl = snprintf(sdp, sizeof sdp,
                          "v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=live\r\nt=0 0\r\nm=video 0 RTP/AVP 96\r\n"
                          "a=rtpmap:96 H264/90000\r\na=fmtp:96 packetization-mode=1;sprop-parameter-sets=" SPROP "\r\n"
                          "a=control:track1\r\n");
        n = snprintf(out, sizeof out,
                     "RTSP/1.0 200 OK\r\nCSeq: %d\r\nContent-Base: rtsp://127.0.0.1:%d/live/0/\r\n"
                     "Content-Type: application/sdp\r\nContent-Length: %d\r\n\r\n%s", cseq, f->port, sl, sdp);
    } else if (!strcmp(method, "SETUP")) {
        snprintf(f->setup_url, sizeof f->setup_url, "%s", url);
        n = snprintf(out, sizeof out, "RTSP/1.0 200 OK\r\nCSeq: %d\r\nSession: 12345678;timeout=60\r\n"
                     "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n", cseq);
    } else {
        n = snprintf(out, sizeof out, "RTSP/1.0 200 OK\r\nCSeq: %d\r\nPublic: OPTIONS, DESCRIBE, SETUP, PLAY\r\n\r\n", cseq);
    }
    send(f->fd, out, (size_t)n, MSG_NOSIGNAL);
    if (!strcmp(method, "PLAY")) {
        for (int i = 1; i <= 3; i++) {             /* three RTP packets + one RTCP in between */
            uint8_t pkt[20] = { '$', 0, 0, 16, 0x80, 96, 0, (uint8_t)i };
            pkt[19] = (uint8_t)i;
            send(f->fd, pkt, sizeof pkt, MSG_NOSIGNAL);
            uint8_t rtcp[12] = { '$', 1, 0, 8, 0x80, 200, 0, 1 };
            send(f->fd, rtcp, sizeof rtcp, MSG_NOSIGNAL);
        }
        f->sent_media = 1;
    }
}

static void fake_step(fake_t *f) {
    if (f->fd < 0) {
        f->fd = accept(f->lfd, NULL, NULL);
        if (f->fd >= 0) { fcntl(f->fd, F_SETFL, O_NONBLOCK); f->ilen = 0; }
        return;
    }
    ssize_t r = recv(f->fd, f->in + f->ilen, sizeof f->in - 1 - f->ilen, 0);
    if (r <= 0) return;
    f->ilen += (size_t)r;
    f->in[f->ilen] = '\0';
    char *end;
    while ((end = strstr(f->in, "\r\n\r\n")) != NULL) {
        *end = '\0';
        fake_reply(f, f->in);
        size_t used = (size_t)(end + 4 - f->in);
        memmove(f->in, end + 4, f->ilen - used + 1);
        f->ilen -= used;
    }
}

static void run(rtsp_client_t *c, fake_t *f, uint64_t *now, int rounds) {
    for (int i = 0; i < rounds; i++) {
        rtsp_client_tick(c, *now);
        struct pollfd p;
        if (rtsp_client_pollfd(c, &p) && poll(&p, 1, 2) > 0) rtsp_client_handle(c, p.revents, *now);
        fake_step(f);
        *now += 1;
    }
}

static void plays_and_reconnects(void) {
    fake_t f;
    fake_start(&f);
    char url[64];
    snprintf(url, sizeof url, "rtsp://127.0.0.1:%d/live/0", f.port);
    rtsp_client_t *c = malloc(sizeof *c);
    CHECK_EQ(rtsp_client_init(c, url, on_rtp, on_param, NULL), 0);
    uint64_t now = 1000;
    run(c, &f, &now, 300);
    CHECK_EQ(c->state, RTSP_PLAYING);
    CHECK_EQ(c->generation, 1);
    CHECK_STR(c->session, "12345678");
    char want[96];
    snprintf(want, sizeof want, "rtsp://127.0.0.1:%d/live/0/track1", f.port);
    CHECK_STR(f.setup_url, want);
    CHECK_EQ(params_seen, 2);
    CHECK_EQ(rtp_seen, 3);
    CHECK_EQ(rtp_bytes_ok, 3);

    /* camera drops the connection: client backs off, then comes back */
    close(f.fd); f.fd = -1;
    run(c, &f, &now, 50);
    CHECK_EQ(c->state, RTSP_IDLE);
    now += 1000;
    rtp_seen = 0; rtp_bytes_ok = 0;
    run(c, &f, &now, 300);
    CHECK_EQ(c->state, RTSP_PLAYING);
    CHECK_EQ(c->generation, 2);
    CHECK_EQ(rtp_seen, 3);

    /* stream stalls: no RTP for > 5 s -> reconnect cycle */
    now += 6000;
    rtsp_client_tick(c, now);
    CHECK_EQ(c->state, RTSP_IDLE);

    rtsp_client_close(c, now);
    close(f.fd); close(f.lfd);
    free(c);
}

TEST_MAIN(RUN(parses_urls); RUN(parses_responses); RUN(parses_sdp); RUN(plays_and_reconnects))
