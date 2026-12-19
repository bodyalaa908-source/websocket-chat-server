/*
 * test_unit.c - unit tests for the pure modules and for the WebSocket frame
 * parser / room logic over REAL loopback sockets.
 *
 * Build + run (Windows):   cmake --build build --config Release
 *                          ctest --test-dir build -C Release --output-on-failure
 */
#include "base64.h"
#include "client.h"
#include "logger.h"
#include "message.h"
#include "platform.h"
#include "ratelimit.h"
#include "room.h"
#include "sha1.h"
#include "socket.h"
#include "websocket.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0;
static int g_failed = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        g_checks++;                                                          \
        if (!(cond)) {                                                       \
            g_failed++;                                                      \
            printf("    FAIL  %s:%d  %s\n", __FILE__, __LINE__, #cond);      \
        }                                                                    \
    } while (0)

#define RUN(fn)                                                              \
    do {                                                                     \
        printf("  %s\n", #fn);                                               \
        fn();                                                                \
    } while (0)

/* ======================================================================
 *  Helpers: loopback socket pair, frame builders, frame reader
 * ====================================================================== */

typedef struct { SOCKET a; SOCKET b; } pair_t;   /* a = "peer", b = "server side" */

static void make_pair(pair_t *p)
{
    struct sockaddr_in addr;
    int len = (int)sizeof addr;
    SOCKET l = net_listen(0, "127.0.0.1");        /* port 0 = let the OS choose */

    memset(&addr, 0, sizeof addr);
    getsockname(l, (struct sockaddr *)&addr, &len);
    p->a = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    connect(p->a, (struct sockaddr *)&addr, sizeof addr);
    p->b = accept(l, NULL, NULL);
    closesocket(l);
    net_set_nodelay(p->a);
    net_set_timeouts(p->b, 500, 2000);
    net_set_timeouts(p->a, 500, 2000);
}

static void close_pair(pair_t *p)
{
    closesocket(p->a);
    closesocket(p->b);
}

/* Builds a client->server frame (masked), like a real browser would. */
static size_t build_masked(uint8_t *out, int fin, int opcode, const void *payload,
                           size_t len, const uint8_t mask[4])
{
    size_t n = 0, i;
    const uint8_t *src = (const uint8_t *)payload;

    out[n++] = (uint8_t)((fin ? 0x80 : 0) | opcode);
    if (len < 126) {
        out[n++] = (uint8_t)(0x80 | len);
    } else if (len < 65536) {
        out[n++] = 0x80 | 126;
        out[n++] = (uint8_t)(len >> 8);
        out[n++] = (uint8_t)len;
    } else {
        out[n++] = 0x80 | 127;
        for (i = 0; i < 8; i++)
            out[n++] = (uint8_t)((uint64_t)len >> (56 - 8 * i));
    }
    memcpy(out + n, mask, 4);
    n += 4;
    for (i = 0; i < len; i++)
        out[n++] = src[i] ^ mask[i & 3];
    return n;
}

static const uint8_t MASK[4] = { 0x12, 0x34, 0x56, 0x78 };

/* Sends a well-formed masked frame from peer a. */
static void send_frame_a(pair_t *p, int fin, int opcode, const void *payload, size_t len)
{
    uint8_t buf[70000];
    size_t n = build_masked(buf, fin, opcode, payload, len, MASK);
    send_all(p->a, buf, n);
}

static ws_event_t read_event(pair_t *p, ws_reader_t *r)
{
    return ws_read_message(p->b, r);
}

/* Reads one UNMASKED server frame from `peer`. Returns payload length, -1 on timeout/close. */
static int read_server_frame(SOCKET peer, char *out, size_t cap, int *opcode)
{
    uint8_t h[2], ext[8];
    size_t len, i;

    if (recv_exact(peer, h, 2, 0) != NET_OK)
        return -1;
    if (opcode)
        *opcode = h[0] & 0x0F;
    len = h[1] & 0x7F;
    if (len == 126) {
        if (recv_exact(peer, ext, 2, 0) != NET_OK) return -1;
        len = ((size_t)ext[0] << 8) | ext[1];
    } else if (len == 127) {
        if (recv_exact(peer, ext, 8, 0) != NET_OK) return -1;
        len = 0;
        for (i = 0; i < 8; i++)
            len = (len << 8) | ext[i];
    }
    if (len + 1 > cap)
        return -1;
    if (len > 0 && recv_exact(peer, out, len, 0) != NET_OK)
        return -1;
    out[len] = '\0';
    return (int)len;
}

/* ======================================================================
 *  SHA-1, Base64, accept key
 * ====================================================================== */

static void hex(const uint8_t *d, size_t n, char *out)
{
    size_t i;
    for (i = 0; i < n; i++)
        sprintf(out + 2 * i, "%02x", d[i]);
}

static void check_sha1(const char *msg, const char *expected)
{
    uint8_t d[SHA1_DIGEST_SIZE];
    char h[41];
    sha1(msg, strlen(msg), d);
    hex(d, sizeof d, h);
    CHECK(strcmp(h, expected) == 0);
}

static void test_sha1(void)
{
    sha1_ctx ctx;
    uint8_t d[SHA1_DIGEST_SIZE];
    char h[41];
    int i;

    /* FIPS 180-1 test vectors */
    check_sha1("abc", "a9993e364706816aba3e25717850c26c9cd0d89d");
    check_sha1("", "da39a3ee5e6b4b0d3255bfef95601890afd80709");
    check_sha1("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
               "84983e441c3bd26ebaae4aa1f95129e5e54670f1");

    /* one million 'a', fed in odd-sized pieces (exercises block buffering) */
    sha1_init(&ctx);
    for (i = 0; i < 1000000 / 1000; i++) {
        char chunk[1000];
        memset(chunk, 'a', sizeof chunk);
        sha1_update(&ctx, chunk, 333);
        sha1_update(&ctx, chunk, 667);
    }
    sha1_final(&ctx, d);
    hex(d, sizeof d, h);
    CHECK(strcmp(h, "34aa973cd4c4daa4f61eeb2bdbad27316534016f") == 0);
}

static void check_b64(const char *in, const char *expected)
{
    char out[64];
    int n = base64_encode((const uint8_t *)in, strlen(in), out, sizeof out);
    CHECK(n == (int)strlen(expected));
    CHECK(strcmp(out, expected) == 0);
}

static void test_base64(void)
{
    char tiny[4];

    /* RFC 4648 section 10 */
    check_b64("", "");
    check_b64("f", "Zg==");
    check_b64("fo", "Zm8=");
    check_b64("foo", "Zm9v");
    check_b64("foob", "Zm9vYg==");
    check_b64("fooba", "Zm9vYmE=");
    check_b64("foobar", "Zm9vYmFy");
    CHECK(base64_encode((const uint8_t *)"foobar", 6, tiny, sizeof tiny) == -1);  /* too small */
}

static void test_accept_key(void)
{
    char out[40];
    /* The example from RFC 6455 section 1.3 */
    CHECK(ws_make_accept_key("dGhlIHNhbXBsZSBub25jZQ==", out, sizeof out) == 0);
    CHECK(strcmp(out, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") == 0);
}

/* ======================================================================
 *  UTF-8 and frame headers
 * ====================================================================== */

static int u8(const char *s) { return utf8_is_valid((const uint8_t *)s, strlen(s)); }

static void test_utf8(void)
{
    CHECK(u8("plain ascii"));
    CHECK(u8("caf\xC3\xA9"));                 /* e-acute          */
    CHECK(u8("\xE2\x82\xAC"));                /* euro sign        */
    CHECK(u8("\xF0\x9F\x98\x80"));            /* emoji            */
    CHECK(!u8("\xC0\xAF"));                   /* overlong '/'     */
    CHECK(!u8("\xED\xA0\x80"));               /* surrogate        */
    CHECK(!u8("\xF4\x90\x80\x80"));           /* > U+10FFFF       */
    CHECK(!u8("\xE2\x82"));                   /* truncated        */
    CHECK(!u8("\x80"));                       /* stray continuation */
    CHECK(!u8("\xFF"));
}

static void test_header_builder(void)
{
    uint8_t h[10];
    CHECK(ws_build_header(h, WS_OP_TEXT, 5) == 2 && h[0] == 0x81 && h[1] == 5);
    CHECK(ws_build_header(h, WS_OP_TEXT, 125) == 2 && h[1] == 125);
    CHECK(ws_build_header(h, WS_OP_TEXT, 126) == 4 && h[1] == 126 && h[2] == 0 && h[3] == 126);
    CHECK(ws_build_header(h, WS_OP_TEXT, 65535) == 4 && h[2] == 0xFF && h[3] == 0xFF);
    CHECK(ws_build_header(h, WS_OP_TEXT, 65536) == 10 && h[1] == 127 && h[7] == 1);
    CHECK(ws_build_header(h, WS_OP_CLOSE, 2) == 2 && h[0] == 0x88);
}

static void test_server_frame_bytes(void)
{
    pair_t p;
    uint8_t got[7];
    const uint8_t expect[7] = { 0x81, 0x05, 'H', 'e', 'l', 'l', 'o' };   /* RFC 6455 5.7 */

    make_pair(&p);
    CHECK(ws_send_frame(p.b, WS_OP_TEXT, "Hello", 5) == 0);
    CHECK(recv_exact(p.a, got, 7, 0) == NET_OK);
    CHECK(memcmp(got, expect, 7) == 0);
    close_pair(&p);
}

/* ======================================================================
 *  Frame reader (over loopback sockets)
 * ====================================================================== */

static void test_read_rfc_example(void)
{
    pair_t p;
    ws_reader_t r;
    /* RFC 6455 section 5.7: masked "Hello" with key 37 fa 21 3d */
    const uint8_t frame[] = { 0x81, 0x85, 0x37, 0xfa, 0x21, 0x3d, 0x7f, 0x9f, 0x4d, 0x51, 0x58 };

    memset(&r, 0, sizeof r);
    make_pair(&p);
    send_all(p.a, frame, sizeof frame);
    CHECK(read_event(&p, &r) == WS_EV_TEXT);
    CHECK(r.len == 5 && strcmp((char *)r.data, "Hello") == 0);
    close_pair(&p);
}

static void test_read_lengths(void)
{
    pair_t p;
    ws_reader_t r;
    static char big[WS_MAX_MESSAGE + 2];

    memset(&r, 0, sizeof r);
    memset(big, 'x', sizeof big);
    make_pair(&p);

    send_frame_a(&p, 1, WS_OP_TEXT, big, 125);                     /* 7-bit length  */
    CHECK(read_event(&p, &r) == WS_EV_TEXT && r.len == 125);
    send_frame_a(&p, 1, WS_OP_TEXT, big, 300);                     /* 16-bit length */
    CHECK(read_event(&p, &r) == WS_EV_TEXT && r.len == 300);
    send_frame_a(&p, 1, WS_OP_TEXT, big, WS_MAX_MESSAGE);          /* exactly the limit */
    CHECK(read_event(&p, &r) == WS_EV_TEXT && r.len == WS_MAX_MESSAGE);
    send_frame_a(&p, 1, WS_OP_TEXT, big, 0);                       /* empty */
    CHECK(read_event(&p, &r) == WS_EV_TEXT && r.len == 0);
    close_pair(&p);

    /* one byte over the limit -> 1009, and the payload is never read */
    make_pair(&p);
    send_frame_a(&p, 1, WS_OP_TEXT, big, WS_MAX_MESSAGE + 1);
    CHECK(read_event(&p, &r) == WS_EV_PROTOCOL_ERROR && r.close_code == WS_CLOSE_TOO_BIG);
    close_pair(&p);

    /* 64-bit length form announcing a huge frame (header only is sent) */
    make_pair(&p);
    {
        uint8_t h[14] = { 0x81, 0x80 | 127, 0, 0, 0, 0, 0x10, 0, 0, 0, 1, 2, 3, 4 };   /* 256 MiB */
        send_all(p.a, h, sizeof h);
        CHECK(read_event(&p, &r) == WS_EV_PROTOCOL_ERROR && r.close_code == WS_CLOSE_TOO_BIG);
    }
    close_pair(&p);
}

typedef struct { SOCKET s; const uint8_t *buf; size_t n; } trickle_t;

static DWORD WINAPI trickle_thread(LPVOID arg)
{
    trickle_t *t = (trickle_t *)arg;
    size_t i;
    for (i = 0; i < t->n; i++) {
        send_all(t->s, t->buf + i, 1);              /* ONE byte per send() */
        Sleep(2);
    }
    return 0;
}

static void test_read_partial_delivery(void)
{
    /* TCP may deliver a frame in tiny pieces: recv_exact must reassemble. */
    pair_t p;
    ws_reader_t r;
    uint8_t buf[600];
    char text[300];
    size_t n;
    trickle_t t;

    memset(&r, 0, sizeof r);
    memset(text, 'q', sizeof text);
    make_pair(&p);
    n = build_masked(buf, 1, WS_OP_TEXT, text, sizeof text, MASK);
    t.s = p.a; t.buf = buf; t.n = n;
    CreateThread(NULL, 0, trickle_thread, &t, 0, NULL);
    CHECK(read_event(&p, &r) == WS_EV_TEXT);
    CHECK(r.len == sizeof text && memcmp(r.data, text, sizeof text) == 0);
    Sleep(50);
    close_pair(&p);
}

static void test_read_fragmentation(void)
{
    pair_t p;
    ws_reader_t r;

    memset(&r, 0, sizeof r);
    make_pair(&p);

    /* "Hel" + PING in the middle + "lo": control frames may interleave. */
    send_frame_a(&p, 0, WS_OP_TEXT, "Hel", 3);
    send_frame_a(&p, 1, WS_OP_PING, "pp", 2);
    send_frame_a(&p, 1, WS_OP_CONT, "lo", 2);
    CHECK(read_event(&p, &r) == WS_EV_PING);
    CHECK(r.ctrl_len == 2 && memcmp(r.ctrl, "pp", 2) == 0);
    CHECK(read_event(&p, &r) == WS_EV_TEXT);
    CHECK(r.len == 5 && strcmp((char *)r.data, "Hello") == 0);

    /* three fragments */
    send_frame_a(&p, 0, WS_OP_TEXT, "a", 1);
    send_frame_a(&p, 0, WS_OP_CONT, "b", 1);
    send_frame_a(&p, 1, WS_OP_CONT, "c", 1);
    CHECK(read_event(&p, &r) == WS_EV_TEXT && strcmp((char *)r.data, "abc") == 0);

    /* fragments that together exceed the limit -> 1009 */
    {
        static char half[WS_MAX_MESSAGE / 2 + 1];
        memset(half, 'z', sizeof half);
        send_frame_a(&p, 0, WS_OP_TEXT, half, sizeof half);
        send_frame_a(&p, 1, WS_OP_CONT, half, sizeof half);
        CHECK(read_event(&p, &r) == WS_EV_PROTOCOL_ERROR && r.close_code == WS_CLOSE_TOO_BIG);
    }
    close_pair(&p);
}

static void expect_protocol_error(const uint8_t *bytes, size_t n, uint16_t code)
{
    pair_t p;
    ws_reader_t r;
    memset(&r, 0, sizeof r);
    make_pair(&p);
    send_all(p.a, bytes, n);
    CHECK(read_event(&p, &r) == WS_EV_PROTOCOL_ERROR);
    CHECK(r.close_code == code);
    close_pair(&p);
}

static void test_read_protocol_errors(void)
{
    pair_t p;
    ws_reader_t r;
    uint8_t buf[64];
    size_t n;

    memset(&r, 0, sizeof r);

    /* unmasked client frame (RFC 6455 5.1: MUST close with 1002) */
    {
        const uint8_t f[] = { 0x81, 0x02, 'h', 'i' };
        expect_protocol_error(f, sizeof f, WS_CLOSE_PROTOCOL);
    }
    /* RSV1 set without a negotiated extension */
    {
        const uint8_t f[] = { 0xC1, 0x80, 1, 2, 3, 4 };
        expect_protocol_error(f, sizeof f, WS_CLOSE_PROTOCOL);
    }
    /* reserved opcode 3 and 0xB */
    { const uint8_t f[] = { 0x83, 0x80, 1, 2, 3, 4 }; expect_protocol_error(f, sizeof f, WS_CLOSE_PROTOCOL); }
    { const uint8_t f[] = { 0x8B, 0x80, 1, 2, 3, 4 }; expect_protocol_error(f, sizeof f, WS_CLOSE_PROTOCOL); }
    /* fragmented control frame (FIN=0 ping) */
    { const uint8_t f[] = { 0x09, 0x80, 1, 2, 3, 4 }; expect_protocol_error(f, sizeof f, WS_CLOSE_PROTOCOL); }
    /* control frame longer than 125 bytes */
    { const uint8_t f[] = { 0x89, 0x80 | 126, 0, 126 }; expect_protocol_error(f, sizeof f, WS_CLOSE_PROTOCOL); }
    /* length not in the shortest form: 16-bit field holding 10 */
    { const uint8_t f[] = { 0x81, 0x80 | 126, 0, 10, 1, 2, 3, 4 }; expect_protocol_error(f, sizeof f, WS_CLOSE_PROTOCOL); }
    /* 64-bit length with the top bit set */
    { const uint8_t f[] = { 0x81, 0x80 | 127, 0x80, 0, 0, 0, 0, 0, 0, 0 }; expect_protocol_error(f, sizeof f, WS_CLOSE_PROTOCOL); }
    /* continuation frame without a start */
    {
        const uint8_t mask[4] = { 1, 2, 3, 4 };
        n = build_masked(buf, 1, WS_OP_CONT, "x", 1, mask);
        expect_protocol_error(buf, n, WS_CLOSE_PROTOCOL);
    }
    /* new data frame while a fragmented message is still open */
    make_pair(&p);
    send_frame_a(&p, 0, WS_OP_TEXT, "a", 1);
    send_frame_a(&p, 1, WS_OP_TEXT, "b", 1);
    CHECK(read_event(&p, &r) == WS_EV_PROTOCOL_ERROR && r.close_code == WS_CLOSE_PROTOCOL);
    close_pair(&p);
    /* invalid UTF-8 in a text frame -> 1007 */
    {
        const uint8_t mask[4] = { 9, 8, 7, 6 };
        n = build_masked(buf, 1, WS_OP_TEXT, "\xC0\xAF", 2, mask);
        expect_protocol_error(buf, n, WS_CLOSE_BAD_PAYLOAD);
    }
}

static void test_read_control_frames(void)
{
    pair_t p;
    ws_reader_t r;
    uint8_t body[8];

    memset(&r, 0, sizeof r);
    make_pair(&p);

    send_frame_a(&p, 1, WS_OP_PONG, "", 0);
    CHECK(read_event(&p, &r) == WS_EV_PONG);

    send_frame_a(&p, 1, WS_OP_BINARY, "\x01\x02", 2);
    CHECK(read_event(&p, &r) == WS_EV_BINARY);

    body[0] = 0x03; body[1] = 0xE8; memcpy(body + 2, "bye", 3);   /* 1000 + reason */
    send_frame_a(&p, 1, WS_OP_CLOSE, body, 5);
    CHECK(read_event(&p, &r) == WS_EV_CLOSE && r.close_code == 1000);

    send_frame_a(&p, 1, WS_OP_CLOSE, "", 0);                      /* no status */
    CHECK(read_event(&p, &r) == WS_EV_CLOSE && r.close_code == 1005);

    body[0] = 0x03; body[1] = 0xE7;                               /* 999: invalid */
    send_frame_a(&p, 1, WS_OP_CLOSE, body, 2);
    CHECK(read_event(&p, &r) == WS_EV_PROTOCOL_ERROR);

    send_frame_a(&p, 1, WS_OP_CLOSE, "\x03", 1);                  /* 1-byte payload */
    CHECK(read_event(&p, &r) == WS_EV_PROTOCOL_ERROR);
    close_pair(&p);
}

static void test_read_disconnects(void)
{
    pair_t p;
    ws_reader_t r;
    uint8_t buf[32];
    size_t n;

    memset(&r, 0, sizeof r);

    make_pair(&p);                                  /* clean close */
    closesocket(p.a);
    CHECK(read_event(&p, &r) == WS_EV_DISCONNECT);
    closesocket(p.b);

    make_pair(&p);                                  /* close in the MIDDLE of a frame */
    n = build_masked(buf, 1, WS_OP_TEXT, "truncated", 9, MASK);
    send_all(p.a, buf, n - 4);
    closesocket(p.a);
    CHECK(read_event(&p, &r) == WS_EV_DISCONNECT);
    closesocket(p.b);

    make_pair(&p);                                  /* nothing arrives: idle tick */
    net_set_timeouts(p.b, 100, 1000);
    CHECK(read_event(&p, &r) == WS_EV_IDLE);
    close_pair(&p);
}

/* ======================================================================
 *  Handshake
 * ====================================================================== */

static const char GOOD_REQ[] =
    "GET /chat HTTP/1.1\r\nHost: localhost:9001\r\nUpgrade: websocket\r\n"
    "Connection: keep-alive, Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
    "Sec-WebSocket-Version: 13\r\n\r\n";

static int handshake_with(const char *request, char *resp, size_t cap)
{
    pair_t p;
    int rc, n;

    make_pair(&p);
    send_all(p.a, request, strlen(request));
    rc = ws_handshake(p.b);
    net_set_timeouts(p.a, 200, 1000);
    n = recv(p.a, resp, (int)cap - 1, 0);
    resp[n > 0 ? n : 0] = '\0';
    close_pair(&p);
    return rc;
}

static void test_handshake(void)
{
    char resp[512];
    char big[WS_MAX_HEAD + 200];

    CHECK(handshake_with(GOOD_REQ, resp, sizeof resp) == 0);
    CHECK(strstr(resp, "HTTP/1.1 101 Switching Protocols") == resp);
    CHECK(strstr(resp, "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n") != NULL);
    CHECK(strstr(resp, "Upgrade: websocket") != NULL);

    /* header names and the Upgrade value are case-insensitive */
    CHECK(handshake_with("GET / HTTP/1.1\r\nupgrade: WebSocket\r\nCONNECTION: upgrade\r\n"
                         "sec-websocket-key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                         "sec-websocket-version: 13\r\n\r\n", resp, sizeof resp) == 0);

    /* missing Upgrade header */
    CHECK(handshake_with("GET / HTTP/1.1\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                         "Sec-WebSocket-Version: 13\r\n\r\n", resp, sizeof resp) == -1);
    CHECK(strstr(resp, "400 Bad Request") != NULL);

    /* wrong version -> 426 and the supported version is advertised */
    CHECK(handshake_with("GET / HTTP/1.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                         "Sec-WebSocket-Version: 8\r\n\r\n", resp, sizeof resp) == -1);
    CHECK(strstr(resp, "426") != NULL && strstr(resp, "Sec-WebSocket-Version: 13") != NULL);

    /* invalid key (wrong length) */
    CHECK(handshake_with("GET / HTTP/1.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Key: short\r\nSec-WebSocket-Version: 13\r\n\r\n",
                         resp, sizeof resp) == -1);

    /* not a GET */
    CHECK(handshake_with("POST / HTTP/1.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                         "Sec-WebSocket-Version: 13\r\n\r\n", resp, sizeof resp) == -1);
    CHECK(strstr(resp, "405") != NULL);

    /* HTTP/1.0 is refused */
    CHECK(handshake_with("GET / HTTP/1.0\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                         "Sec-WebSocket-Version: 13\r\n\r\n", resp, sizeof resp) == -1);

    /* header section larger than WS_MAX_HEAD is cut off */
    memset(big, 'A', sizeof big);
    memcpy(big, "GET / HTTP/1.1\r\nX-Junk: ", 24);
    big[sizeof big - 1] = '\0';
    CHECK(handshake_with(big, resp, sizeof resp) == -1);
}

/* ======================================================================
 *  JSON parser, builder, validators
 * ====================================================================== */

static int parse(const char *s, parsed_msg_t *m)
{
    return msg_parse(s, strlen(s), m);
}

static void test_json_parse(void)
{
    parsed_msg_t m;
    char longtext[TEXT_MAX + 50];
    char json[TEXT_MAX + 200];

    CHECK(parse("{\"type\":\"msg\",\"room\":\"general\",\"text\":\"hello\"}", &m) == PARSE_OK);
    CHECK(strcmp(m.type, "msg") == 0 && strcmp(m.room, "general") == 0 && strcmp(m.text, "hello") == 0);

    CHECK(parse("  { \"type\" : \"pm\" , \"to\" : \"sara\" }  ", &m) == PARSE_OK);   /* whitespace */
    CHECK(strcmp(m.type, "pm") == 0 && strcmp(m.to, "sara") == 0 && m.text[0] == '\0');

    CHECK(parse("{}", &m) == PARSE_OK && m.type[0] == '\0');
    CHECK(parse("{\"type\":\"x\",\"unknown\":\"skipped\",\"verylongunknownkeyname\":\"y\"}", &m) == PARSE_OK);

    /* escapes */
    CHECK(parse("{\"text\":\"a\\\"b\\\\c\\/d\\n\\t\"}", &m) == PARSE_OK);
    CHECK(strcmp(m.text, "a\"b\\c/d\n\t") == 0);
    CHECK(parse("{\"text\":\"caf\\u00e9\"}", &m) == PARSE_OK && strcmp(m.text, "caf\xC3\xA9") == 0);
    CHECK(parse("{\"text\":\"\\ud83d\\ude00\"}", &m) == PARSE_OK && strcmp(m.text, "\xF0\x9F\x98\x80") == 0);
    CHECK(parse("{\"text\":\"\xC3\xA9\"}", &m) == PARSE_OK);     /* raw UTF-8 passes through */

    /* malformed input must be rejected, never crash */
    CHECK(parse("", &m) == PARSE_BAD_JSON);
    CHECK(parse("hello", &m) == PARSE_BAD_JSON);
    CHECK(parse("[]", &m) == PARSE_BAD_JSON);
    CHECK(parse("{", &m) == PARSE_BAD_JSON);
    CHECK(parse("{\"type\"", &m) == PARSE_BAD_JSON);
    CHECK(parse("{\"type\":", &m) == PARSE_BAD_JSON);
    CHECK(parse("{\"type\":\"abc", &m) == PARSE_BAD_JSON);
    CHECK(parse("{\"type\":\"abc\"", &m) == PARSE_BAD_JSON);
    CHECK(parse("{\"type\":\"abc\",}", &m) == PARSE_BAD_JSON);
    CHECK(parse("{\"type\":\"abc\"} extra", &m) == PARSE_BAD_JSON);
    CHECK(parse("{\"type\":\"a\"}{\"type\":\"b\"}", &m) == PARSE_BAD_JSON);
    CHECK(parse("{'type':'msg'}", &m) == PARSE_BAD_JSON);
    CHECK(parse("{\"type\":5}", &m) == PARSE_BAD_JSON);                 /* number value */
    CHECK(parse("{\"type\":true}", &m) == PARSE_BAD_JSON);
    CHECK(parse("{\"type\":null}", &m) == PARSE_BAD_JSON);
    CHECK(parse("{\"type\":{\"a\":\"b\"}}", &m) == PARSE_BAD_JSON);     /* nested */
    CHECK(parse("{\"type\":[\"a\"]}", &m) == PARSE_BAD_JSON);
    CHECK(parse("{\"type\":\"a\",\"type\":\"b\"}", &m) == PARSE_BAD_JSON);   /* duplicate key */
    CHECK(parse("{\"text\":\"bad\\x\"}", &m) == PARSE_BAD_JSON);        /* unknown escape */
    CHECK(parse("{\"text\":\"\\u12\"}", &m) == PARSE_BAD_JSON);
    CHECK(parse("{\"text\":\"\\u0000\"}", &m) == PARSE_BAD_JSON);       /* NUL */
    CHECK(parse("{\"text\":\"\\ud83d\"}", &m) == PARSE_BAD_JSON);       /* lone high surrogate */
    CHECK(parse("{\"text\":\"\\ude00\"}", &m) == PARSE_BAD_JSON);       /* lone low surrogate */
    CHECK(parse("{\"text\":\"line\nbreak\"}", &m) == PARSE_BAD_JSON);   /* raw control char */
    CHECK(msg_parse("{\"type\":\"a\"\0}", 13, &m) == PARSE_BAD_JSON);   /* embedded NUL */

    /* field limits */
    memset(longtext, 'a', sizeof longtext);
    longtext[TEXT_MAX] = '\0';
    sprintf(json, "{\"text\":\"%s\"}", longtext);
    CHECK(parse(json, &m) == PARSE_OK && strlen(m.text) == TEXT_MAX);   /* exactly at the limit */
    longtext[TEXT_MAX + 1] = '\0';
    longtext[TEXT_MAX] = 'a';
    sprintf(json, "{\"text\":\"%s\"}", longtext);
    CHECK(parse(json, &m) == PARSE_TOO_LONG);                           /* one over */
    CHECK(parse("{\"user\":\"abcdefghijklmnopqrstuvwxyz\"}", &m) == PARSE_TOO_LONG);
    CHECK(parse("{\"type\":\"abcdefghijklmnopqrstuvwxyz\"}", &m) == PARSE_TOO_LONG);
}

static void test_json_build(void)
{
    char out[256], tiny[20];
    kv_t kv[3];
    int n;

    kv[0].key = "text"; kv[0].val = "he said \"hi\"\n\\ \x01"; kv[0].raw = 0;
    kv[1].key = "ts";   kv[1].val = "1700000000";            kv[1].raw = 1;
    n = msg_build(out, sizeof out, "msg", kv, 2);
    CHECK(n > 0);
    CHECK(strcmp(out, "{\"type\":\"msg\",\"text\":\"he said \\\"hi\\\"\\n\\\\ \\u0001\",\"ts\":1700000000}") == 0);

    /* output must be accepted back by our own parser */
    kv[0].key = "text"; kv[0].val = "a\"b\\c\n"; kv[0].raw = 0;
    n = msg_build(out, sizeof out, "msg", kv, 1);
    {
        parsed_msg_t m;
        CHECK(msg_parse(out, (size_t)n, &m) == PARSE_OK && strcmp(m.text, "a\"b\\c\n") == 0);
    }

    CHECK(msg_build(tiny, sizeof tiny, "msg", kv, 1) == -1);           /* does not fit */
    CHECK(msg_build(tiny, 0, "msg", kv, 1) == -1);
    kv[2].key = "x"; kv[2].val = "y"; kv[2].raw = 0;
    CHECK(msg_build(out, sizeof out, "event", NULL, 0) > 0);
}

static void test_validators(void)
{
    char s33[40];

    CHECK(valid_username("ali") && valid_username("Sara_99") && valid_username("abcdefghij0123456789"));
    CHECK(!valid_username("al") && !valid_username("") && !valid_username("abcdefghij01234567890"));
    CHECK(!valid_username("bad name") && !valid_username("bad-name") && !valid_username("a<b>c") && !valid_username("\xC3\xA9\xC3\xA9\xC3\xA9"));

    CHECK(valid_room("g") && valid_room("room_1"));
    memset(s33, 'r', 33); s33[33] = '\0';
    CHECK(!valid_room(s33) && !valid_room("") && !valid_room("a b") && !valid_room("a/b"));
    s33[32] = '\0';
    CHECK(valid_room(s33));

    CHECK(valid_text("hello") && valid_text("two\nlines\tand tab") && valid_text("\xF0\x9F\x98\x80"));
    CHECK(!valid_text("") && !valid_text("   ") && !valid_text("\n\t ") && !valid_text("bell\x07"));
    CHECK(!valid_text("esc\x1b[31m"));

    CHECK(str_ieq("Ali", "aLI") && !str_ieq("Ali", "Alie") && !str_ieq("a", "") && str_ieq("", ""));
}

/* ======================================================================
 *  Token bucket
 * ====================================================================== */

static void test_ratelimit(void)
{
    rate_limiter_t rl;
    int i, ok = 0;

    rl_init(&rl, 5.0, 1.0, 0.0);                /* burst 5, then 1 per second */
    for (i = 0; i < 10; i++)
        ok += rl_allow(&rl, 0.0);
    CHECK(ok == 5);                             /* burst allowed, rest denied */
    CHECK(!rl_allow(&rl, 0.5));                 /* only half a token so far   */
    CHECK(rl_allow(&rl, 1.0));                  /* one full token refilled    */
    CHECK(!rl_allow(&rl, 1.0));

    ok = 0;
    for (i = 0; i < 10; i++)                    /* a long pause refills only up to capacity */
        ok += rl_allow(&rl, 1000.0);
    CHECK(ok == 5);

    ok = 0;                                     /* sustained rate = refill rate */
    rl_init(&rl, 1.0, 2.0, 0.0);
    for (i = 0; i <= 100; i++)                  /* 10 s, a request every 0.1 s  */
        ok += rl_allow(&rl, i * 0.1);
    CHECK(ok >= 20 && ok <= 22);                /* ~2 per second -> about 21    */

    rl_init(&rl, 3.0, 1.0, 10.0);               /* clock going backwards must not add tokens */
    CHECK(rl_allow(&rl, 10.0) && rl_allow(&rl, 10.0) && rl_allow(&rl, 10.0));
    CHECK(!rl_allow(&rl, 5.0));
}

/* ======================================================================
 *  Rooms and message handling with fake clients (real sockets, no threads)
 * ====================================================================== */

typedef struct { client_t *c; SOCKET peer; } fake_t;

static fake_t make_fake(const char *name)
{
    pair_t p;
    fake_t f;
    make_pair(&p);
    f.c = client_create(p.b, "127.0.0.1");
    f.peer = p.a;
    snprintf(f.c->name, sizeof f.c->name, "%s", name);
    f.c->logged_in = 1;
    return f;
}

static void free_fake(fake_t *f)
{
    client_release(f->c);
    closesocket(f->peer);
}

/* Reads the next frame the server sent to this fake. */
static int next_msg(fake_t *f, char *out, size_t cap)
{
    return read_server_frame(f->peer, out, cap, NULL);
}

static int count_pending(fake_t *f)
{
    char buf[OUT_MAX];
    int n = 0;
    net_set_timeouts(f->peer, 50, 1000);
    while (read_server_frame(f->peer, buf, sizeof buf, NULL) >= 0)
        n++;
    net_set_timeouts(f->peer, 500, 1000);
    return n;
}

static void test_rooms_basic(void)
{
    fake_t a = make_fake("alice"), b = make_fake("bob");
    char buf[OUT_MAX];
    char list[256];

    CHECK(room_join(a.c, "Lobby") == ROOM_OK);
    CHECK(next_msg(&a, buf, sizeof buf) > 0 && strstr(buf, "\"event\":\"join\"") && strstr(buf, "alice"));

    CHECK(room_join(b.c, "lobby") == ROOM_OK);                  /* names ignore case */
    CHECK(next_msg(&a, buf, sizeof buf) > 0 && strstr(buf, "bob"));      /* alice is told */
    CHECK(next_msg(&b, buf, sizeof buf) > 0 && strstr(buf, "\"room\":\"Lobby\""));  /* canonical name */
    CHECK(room_join(b.c, "LOBBY") == ROOM_ERR_ALREADY_MEMBER);
    CHECK(room_count() == 1);

    CHECK(room_post(a.c, "lobby", "hi \"bob\"") == ROOM_OK);
    CHECK(next_msg(&a, buf, sizeof buf) > 0 && strstr(buf, "\"from\":\"alice\"") && strstr(buf, "hi \\\"bob\\\""));
    CHECK(next_msg(&b, buf, sizeof buf) > 0 && strstr(buf, "\"type\":\"msg\""));
    CHECK(room_post(a.c, "nowhere", "x") == ROOM_ERR_NOT_MEMBER);

    CHECK(room_users(a.c, "lobby", list, sizeof list) == ROOM_OK && strcmp(list, "alice,bob") == 0);
    room_list(list, sizeof list);
    CHECK(strcmp(list, "Lobby:2") == 0);

    CHECK(room_leave(b.c, "lobby") == ROOM_OK);
    CHECK(next_msg(&b, buf, sizeof buf) > 0 && strstr(buf, "\"event\":\"leave\""));   /* leaver gets it */
    CHECK(next_msg(&a, buf, sizeof buf) > 0 && strstr(buf, "\"event\":\"leave\""));
    CHECK(room_leave(b.c, "lobby") == ROOM_ERR_NOT_MEMBER);
    CHECK(room_post(b.c, "lobby", "x") == ROOM_ERR_NOT_MEMBER);
    CHECK(room_users(b.c, "lobby", list, sizeof list) == ROOM_ERR_NOT_MEMBER);

    room_leave_all(a.c);                                        /* empty room is deleted */
    CHECK(room_count() == 0);
    free_fake(&a);
    free_fake(&b);
}

static void test_room_history(void)
{
    fake_t a = make_fake("alice"), late = make_fake("latecomer");
    char buf[OUT_MAX], text[32];
    int i, got = 0, first_ok = 0, last_ok = 0;

    CHECK(room_join(a.c, "hist") == ROOM_OK);
    for (i = 1; i <= HISTORY_SIZE + 5; i++) {                   /* overflow the ring buffer */
        snprintf(text, sizeof text, "m%d", i);
        CHECK(room_post(a.c, "hist", text) == ROOM_OK);
    }
    CHECK(room_join(late.c, "hist") == ROOM_OK);

    /* the newcomer must get exactly the LAST HISTORY_SIZE messages, in order */
    for (i = 0; i < HISTORY_SIZE; i++) {
        if (next_msg(&late, buf, sizeof buf) <= 0)
            break;
        if (strstr(buf, "\"hist\":\"1\"") == NULL)
            break;
        snprintf(text, sizeof text, "\"text\":\"m%d\"", 6 + i);
        if (strstr(buf, text) == NULL)
            break;
        got++;
        if (i == 0) first_ok = 1;
        if (i == HISTORY_SIZE - 1) last_ok = 1;
    }
    CHECK(got == HISTORY_SIZE && first_ok && last_ok);
    CHECK(next_msg(&late, buf, sizeof buf) > 0 && strstr(buf, "\"event\":\"join\""));   /* then the join */

    room_leave_all(a.c);
    room_leave_all(late.c);
    CHECK(room_count() == 0);
    free_fake(&a);
    free_fake(&late);

    /* history disappears together with the empty room */
    {
        fake_t x = make_fake("xavier");
        CHECK(room_join(x.c, "hist") == ROOM_OK);
        CHECK(next_msg(&x, buf, sizeof buf) > 0 && strstr(buf, "\"event\":\"join\""));
        CHECK(count_pending(&x) == 0);
        room_leave_all(x.c);
        free_fake(&x);
    }
}

static void test_room_limits(void)
{
    fake_t a = make_fake("alice");
    char name[16];
    int i;
    fake_t many[MAX_ROOM_MEMBERS + 1];

    for (i = 0; i < MAX_CLIENT_ROOMS; i++) {
        snprintf(name, sizeof name, "r%d", i);
        CHECK(room_join(a.c, name) == ROOM_OK);
    }
    CHECK(room_join(a.c, "one_too_many") == ROOM_ERR_TOO_MANY_JOINED);
    room_leave_all(a.c);
    CHECK(room_count() == 0);
    free_fake(&a);

    for (i = 0; i <= MAX_ROOM_MEMBERS; i++) {
        snprintf(name, sizeof name, "user%d", i);
        many[i] = make_fake(name);
    }
    for (i = 0; i < MAX_ROOM_MEMBERS; i++)
        CHECK(room_join(many[i].c, "crowd") == ROOM_OK);
    CHECK(room_join(many[MAX_ROOM_MEMBERS].c, "crowd") == ROOM_ERR_ROOM_FULL);
    for (i = 0; i <= MAX_ROOM_MEMBERS; i++) {
        room_leave_all(many[i].c);
        free_fake(&many[i]);
    }
    CHECK(room_count() == 0);
}

static void test_message_handling(void)
{
    fake_t f = make_fake("temp");
    char buf[OUT_MAX];
    char text[TEXT_MAX + 100], json[TEXT_MAX + 200];
    int i, kicked = 0, limited = 0;

    f.c->logged_in = 0;
    f.c->name[0] = '\0';

    /* before login */
    {
        const char *early = "{\"type\":\"join\",\"room\":\"x\"}";
        msg_handle(f.c, early, strlen(early));
    }
    CHECK(next_msg(&f, buf, sizeof buf) > 0 && strstr(buf, "not_logged_in"));
    msg_handle(f.c, "garbage", 7);
    CHECK(next_msg(&f, buf, sizeof buf) > 0 && strstr(buf, "bad_request"));

    /* login validation */
    {
        const char *bad = "{\"type\":\"login\",\"user\":\"a b\"}";
        msg_handle(f.c, bad, strlen(bad));
        CHECK(next_msg(&f, buf, sizeof buf) > 0 && strstr(buf, "bad_request"));
    }
    {
        const char *ok = "{\"type\":\"login\",\"user\":\"zed\"}";
        msg_handle(f.c, ok, strlen(ok));
        CHECK(next_msg(&f, buf, sizeof buf) > 0 && strstr(buf, "login_ok"));
        msg_handle(f.c, ok, strlen(ok));
        CHECK(next_msg(&f, buf, sizeof buf) > 0 && strstr(buf, "already_logged_in"));
    }

    /* normal flow + validation after login */
    {
        const char *j = "{\"type\":\"join\",\"room\":\"dev\"}";
        msg_handle(f.c, j, strlen(j));
        CHECK(next_msg(&f, buf, sizeof buf) > 0 && strstr(buf, "\"event\":\"join\""));
    }
    {
        const char *m = "{\"type\":\"msg\",\"room\":\"dev\",\"text\":\"   \"}";
        msg_handle(f.c, m, strlen(m));
        CHECK(next_msg(&f, buf, sizeof buf) > 0 && strstr(buf, "bad_request"));
    }
    {
        const char *m = "{\"type\":\"msg\",\"room\":\"other\",\"text\":\"hi\"}";
        msg_handle(f.c, m, strlen(m));
        CHECK(next_msg(&f, buf, sizeof buf) > 0 && strstr(buf, "not_member"));
    }
    {
        const char *m = "{\"type\":\"nonsense\"}";
        msg_handle(f.c, m, strlen(m));
        CHECK(next_msg(&f, buf, sizeof buf) > 0 && strstr(buf, "Unknown message type"));
    }
    {   /* text over the 1000 byte limit */
        memset(text, 'a', sizeof text);
        text[TEXT_MAX + 1] = '\0';
        sprintf(json, "{\"type\":\"msg\",\"room\":\"dev\",\"text\":\"%s\"}", text);
        msg_handle(f.c, json, strlen(json));
        CHECK(next_msg(&f, buf, sizeof buf) > 0 && strstr(buf, "too_large"));
    }
    {   /* the bucket holds RATE_CAPACITY messages; the sixth burst of more is limited */
        const char *m = "{\"type\":\"rooms\"}";
        while (count_pending(&f) > 0) { }
        for (i = 0; i < 200; i++) {
            if (msg_handle(f.c, m, strlen(m)) == MSG_KICK) { kicked = 1; break; }
        }
        for (i = 0; i < 50; i++) {
            if (next_msg(&f, buf, sizeof buf) < 0) break;
            if (strstr(buf, "rate_limited")) limited++;
        }
        CHECK(kicked);                    /* persistent flooding ends in a kick  */
        CHECK(limited > 0);               /* and the client was warned first     */
    }

    room_leave_all(f.c);
    free_fake(&f);
}

/* ======================================================================
 *  main
 * ====================================================================== */

int main(void)
{
    printf("WebSocket chat server - unit tests\n");

    logger_init(NULL, LOG_ERROR);
    if (net_init() != 0) {
        printf("Winsock failed to start\n");
        return 2;
    }
    clients_init();
    rooms_init();

    RUN(test_sha1);
    RUN(test_base64);
    RUN(test_accept_key);
    RUN(test_utf8);
    RUN(test_header_builder);
    RUN(test_server_frame_bytes);
    RUN(test_read_rfc_example);
    RUN(test_read_lengths);
    RUN(test_read_partial_delivery);
    RUN(test_read_fragmentation);
    RUN(test_read_protocol_errors);
    RUN(test_read_control_frames);
    RUN(test_read_disconnects);
    RUN(test_handshake);
    RUN(test_json_parse);
    RUN(test_json_build);
    RUN(test_validators);
    RUN(test_ratelimit);
    RUN(test_rooms_basic);
    RUN(test_room_history);
    RUN(test_room_limits);
    RUN(test_message_handling);

    rooms_cleanup();
    clients_cleanup();
    net_cleanup();
    logger_close();

    printf("\n%d checks, %d failed\n", g_checks, g_failed);
    printf(g_failed == 0 ? "ALL TESTS PASSED\n" : "TESTS FAILED\n");
    return g_failed == 0 ? 0 : 1;
}
