#include "websocket.h"
#include "base64.h"
#include "sha1.h"
#include "socket.h"

#include <stdio.h>
#include <string.h>

/* Fixed by RFC 6455 section 1.3. */
static const char WS_GUID[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

/* =====================================================================
 *  Opening handshake
 * ===================================================================== */

int ws_make_accept_key(const char *client_key, char *out, size_t out_size)
{
    char joined[128];
    uint8_t digest[SHA1_DIGEST_SIZE];
    int n = snprintf(joined, sizeof joined, "%s%s", client_key, WS_GUID);

    if (n < 0 || (size_t)n >= sizeof joined)
        return -1;
    sha1(joined, (size_t)n, digest);
    return base64_encode(digest, sizeof digest, out, out_size) < 0 ? -1 : 0;
}

static int lower(int c)
{
    return (c >= 'A' && c <= 'Z') ? c + 32 : c;
}

/* Case-insensitive compare of at most n chars (HTTP header names are
 * case-insensitive; _strnicmp is Windows-only, so we write our own). */
static int ci_equal_n(const char *a, const char *b, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        if (lower((unsigned char)a[i]) != lower((unsigned char)b[i]))
            return 0;
        if (a[i] == '\0')
            return 1;
    }
    return 1;
}

/* Reads the request up to and including the blank line. Reads ONE byte at a
 * time so we never swallow bytes that belong to the first WebSocket frame.
 * Returns the head length, or -1 (closed / timeout / too big). */
static int read_http_head(SOCKET s, char *buf, size_t cap)
{
    size_t n = 0;
    ULONGLONG deadline = GetTickCount64() + HANDSHAKE_TIMEOUT_MS;

    while (n + 1 < cap) {
        int r = recv(s, buf + n, 1, 0);
        if (r != 1)
            return -1;
        n++;
        if (n >= 4 && memcmp(buf + n - 4, "\r\n\r\n", 4) == 0) {
            buf[n] = '\0';
            return (int)n;
        }
        if (GetTickCount64() > deadline)      /* slow-loris protection */
            return -1;
    }
    return -1;                                /* head larger than WS_MAX_HEAD */
}

/* Finds header `name` in the request and copies its trimmed value to out.
 * Returns 1 if found. The first line (request line) is skipped. */
static int header_value(const char *head, const char *name, char *out, size_t out_size)
{
    size_t name_len = strlen(name);
    const char *line = strstr(head, "\r\n");

    while (line != NULL) {
        const char *start = line + 2;
        const char *eol = strstr(start, "\r\n");
        if (eol == NULL || eol == start)
            break;                            /* blank line = end of headers */
        if (ci_equal_n(start, name, name_len) && start[name_len] == ':') {
            const char *v = start + name_len + 1;
            size_t len;
            while (v < eol && (*v == ' ' || *v == '\t'))
                v++;
            len = (size_t)(eol - v);
            while (len > 0 && (v[len - 1] == ' ' || v[len - 1] == '\t'))
                len--;
            if (len >= out_size)
                return 0;
            memcpy(out, v, len);
            out[len] = '\0';
            return 1;
        }
        line = eol;
    }
    return 0;
}

/* "keep-alive, Upgrade" contains the token "upgrade"? (case-insensitive) */
static int has_token(const char *list, const char *token)
{
    size_t tlen = strlen(token);
    const char *p = list;

    while (*p) {
        const char *end;
        size_t len;
        while (*p == ' ' || *p == ',' || *p == '\t')
            p++;
        end = p;
        while (*end && *end != ',')
            end++;
        len = (size_t)(end - p);
        while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t'))
            len--;
        if (len == tlen && ci_equal_n(p, token, tlen))
            return 1;
        p = end;
    }
    return 0;
}

/* A valid key is the base64 of 16 random bytes: exactly 24 characters. */
static int key_looks_valid(const char *key)
{
    size_t i, n = strlen(key);
    if (n != 24 || key[22] != '=' || key[23] != '=')
        return 0;
    for (i = 0; i < 22; i++) {
        char c = key[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '+' || c == '/'))
            return 0;
    }
    return 1;
}

static void send_http_error(SOCKET s, const char *status, int add_version)
{
    char resp[256];
    int n = snprintf(resp, sizeof resp,
                     "HTTP/1.1 %s\r\n%sConnection: close\r\nContent-Length: 0\r\n\r\n",
                     status, add_version ? "Sec-WebSocket-Version: 13\r\n" : "");
    if (n > 0)
        send_all(s, resp, (size_t)n);
}

int ws_handshake(SOCKET s)
{
    char head[WS_MAX_HEAD];
    char upgrade[32], connection[128], version[16], key[64], accept[40];
    char resp[256];
    int n;

    if (read_http_head(s, head, sizeof head) < 0)
        return -1;                                           /* no answer */

    if (strncmp(head, "GET ", 4) != 0) {
        send_http_error(s, "405 Method Not Allowed", 0);
        return -1;
    }
    {
        const char *eol = strstr(head, "\r\n");
        if (eol == NULL || (size_t)(eol - head) < 13 ||
            strncmp(eol - 9, " HTTP/1.1", 9) != 0) {
            send_http_error(s, "400 Bad Request", 0);
            return -1;
        }
    }
    if (!header_value(head, "Upgrade", upgrade, sizeof upgrade) ||
        !ci_equal_n(upgrade, "websocket", 10) ||
        !header_value(head, "Connection", connection, sizeof connection) ||
        !has_token(connection, "upgrade")) {
        send_http_error(s, "400 Bad Request", 0);
        return -1;
    }
    if (!header_value(head, "Sec-WebSocket-Version", version, sizeof version) ||
        strcmp(version, "13") != 0) {
        send_http_error(s, "426 Upgrade Required", 1);
        return -1;
    }
    if (!header_value(head, "Sec-WebSocket-Key", key, sizeof key) ||
        !key_looks_valid(key) || ws_make_accept_key(key, accept, sizeof accept) != 0) {
        send_http_error(s, "400 Bad Request", 0);
        return -1;
    }

    n = snprintf(resp, sizeof resp,
                 "HTTP/1.1 101 Switching Protocols\r\n"
                 "Upgrade: websocket\r\n"
                 "Connection: Upgrade\r\n"
                 "Sec-WebSocket-Accept: %s\r\n\r\n", accept);
    if (n < 0 || send_all(s, resp, (size_t)n) != 0)
        return -1;
    return 0;
}

/* =====================================================================
 *  UTF-8 validation
 * ===================================================================== */

int utf8_is_valid(const uint8_t *s, size_t len)
{
    size_t i = 0;

    while (i < len) {
        uint8_t c = s[i];
        size_t extra;
        uint32_t cp;

        if (c < 0x80)                { i++; continue; }
        else if ((c & 0xE0) == 0xC0) { extra = 1; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { extra = 2; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { extra = 3; cp = c & 0x07; }
        else return 0;                           /* stray continuation / 0xF8+ */

        if (i + extra >= len)
            return 0;                            /* truncated sequence */
        {
            size_t k;
            for (k = 1; k <= extra; k++) {
                if ((s[i + k] & 0xC0) != 0x80)
                    return 0;
                cp = (cp << 6) | (s[i + k] & 0x3F);
            }
        }
        if ((extra == 1 && cp < 0x80) || (extra == 2 && cp < 0x800) ||
            (extra == 3 && cp < 0x10000))
            return 0;                            /* overlong encoding */
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            return 0;                            /* out of range / surrogate */
        i += extra + 1;
    }
    return 1;
}

/* =====================================================================
 *  Reading frames
 * ===================================================================== */

static ws_event_t protocol_error(ws_reader_t *r, uint16_t code)
{
    r->close_code = code;
    return WS_EV_PROTOCOL_ERROR;
}

static int is_valid_opcode(int op)
{
    return op == WS_OP_CONT || op == WS_OP_TEXT || op == WS_OP_BINARY ||
           op == WS_OP_CLOSE || op == WS_OP_PING || op == WS_OP_PONG;
}

/* Status codes a peer may legally put in a close frame. */
static int is_valid_close_code(unsigned c)
{
    return (c >= 1000 && c <= 1003) || (c >= 1007 && c <= 1011) ||
           (c >= 3000 && c <= 4999);
}

/* Reads the extended payload length. Returns 0 ok, 1 disconnect, 2 protocol. */
static int read_length(SOCKET s, unsigned len7, uint64_t *out)
{
    uint8_t ext[8];
    int i;

    if (len7 < 126) {
        *out = len7;
        return 0;
    }
    if (len7 == 126) {
        if (recv_exact(s, ext, 2, 0) != NET_OK)
            return 1;
        *out = ((uint64_t)ext[0] << 8) | ext[1];
        return *out < 126 ? 2 : 0;               /* must use the shortest form */
    }
    if (recv_exact(s, ext, 8, 0) != NET_OK)
        return 1;
    *out = 0;
    for (i = 0; i < 8; i++)
        *out = (*out << 8) | ext[i];
    if (*out >> 63)
        return 2;                                /* top bit must be zero */
    return *out < 65536 ? 2 : 0;
}

/* Handles a control frame whose payload is already unmasked in r->ctrl. */
static ws_event_t finish_control(ws_reader_t *r, int opcode)
{
    if (opcode == WS_OP_PING) return WS_EV_PING;
    if (opcode == WS_OP_PONG) return WS_EV_PONG;

    /* close frame */
    if (r->ctrl_len == 1)
        return protocol_error(r, WS_CLOSE_PROTOCOL);
    if (r->ctrl_len >= 2) {
        unsigned code = ((unsigned)r->ctrl[0] << 8) | r->ctrl[1];
        if (!is_valid_close_code(code))
            return protocol_error(r, WS_CLOSE_PROTOCOL);
        r->close_code = (uint16_t)code;
    } else {
        r->close_code = 1005;                    /* "no status received" */
    }
    return WS_EV_CLOSE;
}

ws_event_t ws_read_message(SOCKET s, ws_reader_t *r)
{
    for (;;) {
        uint8_t h[2], mask[4];
        int fin, opcode, is_control, st;
        unsigned len7;
        uint64_t len;
        uint8_t *dst;
        size_t i;

        st = recv_exact(s, h, 2, 1);             /* idle allowed: first byte */
        if (st == NET_IDLE)
            return WS_EV_IDLE;
        if (st != NET_OK)
            return WS_EV_DISCONNECT;

        fin = (h[0] & 0x80) != 0;
        opcode = h[0] & 0x0F;
        len7 = h[1] & 0x7F;
        is_control = (opcode & 0x08) != 0;

        if (h[0] & 0x70)                          /* RSV bits: no extensions negotiated */
            return protocol_error(r, WS_CLOSE_PROTOCOL);
        if (!(h[1] & 0x80))                       /* client frames MUST be masked */
            return protocol_error(r, WS_CLOSE_PROTOCOL);
        if (!is_valid_opcode(opcode))
            return protocol_error(r, WS_CLOSE_PROTOCOL);
        if (is_control && (!fin || len7 > 125))   /* control frames: no fragments, <=125 */
            return protocol_error(r, WS_CLOSE_PROTOCOL);

        st = read_length(s, len7, &len);
        if (st == 1) return WS_EV_DISCONNECT;
        if (st == 2) return protocol_error(r, WS_CLOSE_PROTOCOL);

        if (!is_control) {
            if (opcode == WS_OP_CONT && !r->in_fragment)
                return protocol_error(r, WS_CLOSE_PROTOCOL);
            if (opcode != WS_OP_CONT && r->in_fragment)
                return protocol_error(r, WS_CLOSE_PROTOCOL);
            {
                size_t already = (opcode == WS_OP_CONT) ? r->len : 0;
                /* Check BEFORE reading the payload: we never buffer more
                 * than WS_MAX_MESSAGE bytes, whatever the peer announces. */
                if (len > WS_MAX_MESSAGE || already + (size_t)len > WS_MAX_MESSAGE)
                    return protocol_error(r, WS_CLOSE_TOO_BIG);
            }
        }

        if (recv_exact(s, mask, 4, 0) != NET_OK)
            return WS_EV_DISCONNECT;

        if (is_control) {
            dst = r->ctrl;
            r->ctrl_len = (size_t)len;
        } else {
            if (opcode != WS_OP_CONT) {
                r->len = 0;                       /* a new message starts */
                r->frag_opcode = opcode;
            }
            dst = r->data + r->len;
        }

        if (recv_exact(s, dst, (size_t)len, 0) != NET_OK)
            return WS_EV_DISCONNECT;
        for (i = 0; i < (size_t)len; i++)         /* unmask: XOR with rotating key */
            dst[i] ^= mask[i & 3];

        if (is_control)
            return finish_control(r, opcode);

        r->len += (size_t)len;
        if (!fin) {                               /* more fragments to come */
            r->in_fragment = 1;
            continue;
        }
        r->in_fragment = 0;
        r->data[r->len] = '\0';                   /* convenient for text handling */
        if (r->frag_opcode == WS_OP_BINARY)
            return WS_EV_BINARY;
        if (!utf8_is_valid(r->data, r->len))
            return protocol_error(r, WS_CLOSE_BAD_PAYLOAD);
        return WS_EV_TEXT;
    }
}

/* =====================================================================
 *  Writing frames (server -> client: never masked)
 * ===================================================================== */

size_t ws_build_header(uint8_t hdr[10], int opcode, size_t payload_len)
{
    hdr[0] = (uint8_t)(0x80 | (opcode & 0x0F));   /* FIN=1 + opcode */
    if (payload_len < 126) {
        hdr[1] = (uint8_t)payload_len;
        return 2;
    }
    if (payload_len < 65536) {
        hdr[1] = 126;
        hdr[2] = (uint8_t)(payload_len >> 8);
        hdr[3] = (uint8_t)payload_len;
        return 4;
    }
    {
        int i;
        hdr[1] = 127;
        for (i = 0; i < 8; i++)
            hdr[2 + i] = (uint8_t)((uint64_t)payload_len >> (56 - 8 * i));
        return 10;
    }
}

int ws_send_frame(SOCKET s, int opcode, const void *payload, size_t len)
{
    uint8_t buf[10 + OUT_MAX];
    size_t hlen;

    if (len > OUT_MAX)
        return -1;
    hlen = ws_build_header(buf, opcode, len);
    if (len > 0)
        memcpy(buf + hlen, payload, len);
    /* header + payload in ONE send() so frames are never interleaved
     * (callers also hold the per-client send lock). */
    return send_all(s, buf, hlen + len);
}

int ws_send_close(SOCKET s, uint16_t code)
{
    uint8_t body[2];
    body[0] = (uint8_t)(code >> 8);
    body[1] = (uint8_t)code;
    return ws_send_frame(s, WS_OP_CLOSE, body, sizeof body);
}
