#include "test.h"
#include "ws.h"

static void hex(const uint8_t *d, size_t n, char *out) {
    for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", d[i]);
}

static void sha1_known_vectors(void) {
    uint8_t d[20]; char h[41];
    sha1((const uint8_t *)"abc", 3, d); hex(d, 20, h);
    CHECK_STR(h, "a9993e364706816aba3e25717850c26c9cd0d89d");
    sha1((const uint8_t *)"", 0, d); hex(d, 20, h);
    CHECK_STR(h, "da39a3ee5e6b4b0d3255bfef95601890afd80709");
    const char *two_blocks = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";  /* 56 bytes: padding spills */
    sha1((const uint8_t *)two_blocks, strlen(two_blocks), d); hex(d, 20, h);
    CHECK_STR(h, "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
}

static void base64_roundtrip(void) {
    char out[32];
    CHECK_EQ(base64_encode((const uint8_t *)"foobar", 6, out, sizeof out), 8);
    CHECK_STR(out, "Zm9vYmFy");
    base64_encode((const uint8_t *)"fooba", 5, out, sizeof out);
    CHECK_STR(out, "Zm9vYmE=");
    base64_encode((const uint8_t *)"foob", 4, out, sizeof out);
    CHECK_STR(out, "Zm9vYg==");
    uint8_t dec[16];
    CHECK_EQ(base64_decode("Zm9vYg==", 8, dec, sizeof dec), 4);
    CHECK_MEM(dec, "foob", 4);
    CHECK_EQ(base64_decode("Zm9v!", 5, dec, sizeof dec), -1);
    CHECK_EQ(base64_encode((const uint8_t *)"foobar", 6, out, 8), 0);   /* no room for NUL */
}

static void accept_key_matches_rfc6455(void) {
    char acc[29];
    ws_accept_key("dGhlIHNhbXBsZSBub25jZQ==", acc);
    CHECK_STR(acc, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
}

static void frame_header_lengths(void) {
    uint8_t h[10];
    CHECK_EQ(ws_frame_header(h, WS_BINARY, 125), 2);
    CHECK_EQ(h[0], 0x82); CHECK_EQ(h[1], 125);
    CHECK_EQ(ws_frame_header(h, WS_TEXT, 126), 4);
    CHECK_EQ(h[1], 126); CHECK_EQ(h[2], 0); CHECK_EQ(h[3], 126);
    CHECK_EQ(ws_frame_header(h, WS_BINARY, 70000), 10);
    CHECK_EQ(h[1], 127); CHECK_EQ(h[7], 0x01); CHECK_EQ(h[8], 0x11); CHECK_EQ(h[9], 0x70);
}

static void parses_masked_client_frame(void) {
    /* RFC 6455 5.7: masked "Hello" */
    uint8_t f1[] = { 0x81, 0x85, 0x37, 0xfa, 0x21, 0x3d, 0x7f, 0x9f, 0x4d, 0x51, 0x58 };
    ws_frame_t f;
    CHECK_EQ(ws_parse_frame(f1, 5, &f), 0);              /* incomplete */
    CHECK_EQ(ws_parse_frame(f1, sizeof f1, &f), (long)sizeof f1);
    CHECK_EQ(f.opcode, WS_TEXT);
    CHECK_EQ(f.fin, 1);
    CHECK_EQ(f.len, 5);
    CHECK_MEM(f.payload, "Hello", 5);
    uint8_t unmasked[] = { 0x81, 0x05, 'H', 'e', 'l', 'l', 'o' };
    CHECK_EQ(ws_parse_frame(unmasked, sizeof unmasked, &f), -1);
    uint8_t huge[] = { 0x82, 0xff, 0, 0, 0, 0, 0, 1, 0, 0 };
    CHECK_EQ(ws_parse_frame(huge, sizeof huge, &f), -1);
}

TEST_MAIN(RUN(sha1_known_vectors); RUN(base64_roundtrip); RUN(accept_key_matches_rfc6455);
          RUN(frame_header_lengths); RUN(parses_masked_client_frame))
