/*
 * websocket.h - RFC 6455: opening handshake and frame encoding/decoding.
 *
 * This module knows NOTHING about chat, rooms or users. It only turns a TCP
 * byte stream into WebSocket messages and back.
 */
#ifndef WEBSOCKET_H
#define WEBSOCKET_H

#include "config.h"
#include "platform.h"
#include <stddef.h>
#include <stdint.h>

/* Opcodes (RFC 6455, section 5.2). */
#define WS_OP_CONT    0x0
#define WS_OP_TEXT    0x1
#define WS_OP_BINARY  0x2
#define WS_OP_CLOSE   0x8
#define WS_OP_PING    0x9
#define WS_OP_PONG    0xA

/* Close status codes (RFC 6455, section 7.4.1). */
#define WS_CLOSE_NORMAL       1000
#define WS_CLOSE_GOING_AWAY   1001
#define WS_CLOSE_PROTOCOL     1002
#define WS_CLOSE_UNSUPPORTED  1003
#define WS_CLOSE_BAD_PAYLOAD  1007
#define WS_CLOSE_POLICY       1008
#define WS_CLOSE_TOO_BIG      1009

/* What ws_read_message() reports to its caller. */
typedef enum {
    WS_EV_TEXT,            /* a complete text message is in r->data        */
    WS_EV_BINARY,          /* a complete binary message (we reject these)  */
    WS_EV_PING,            /* r->ctrl holds the ping payload               */
    WS_EV_PONG,
    WS_EV_CLOSE,           /* r->close_code holds the peer's status code   */
    WS_EV_IDLE,            /* nothing arrived during one receive timeout   */
    WS_EV_DISCONNECT,      /* TCP closed or failed                         */
    WS_EV_PROTOCOL_ERROR   /* r->close_code = code we must answer with     */
} ws_event_t;

/*
 * Per-connection reader state. It lives across calls because a message may
 * be split into several frames (fragmentation) and control frames (ping...)
 * may arrive in the middle of it.
 */
typedef struct {
    uint8_t  data[WS_MAX_MESSAGE + 1];   /* reassembled message (+ NUL)    */
    size_t   len;                        /* bytes currently in data        */
    int      in_fragment;                /* 1 while a fragmented message is open */
    int      frag_opcode;                /* TEXT or BINARY of that message */
    uint8_t  ctrl[125];                  /* payload of the last control frame */
    size_t   ctrl_len;
    uint16_t close_code;
} ws_reader_t;

/* ---------- opening handshake ---------- */

/* Reads the HTTP upgrade request and answers it. 0 = ok, -1 = rejected. */
int ws_handshake(SOCKET s);

/* Sec-WebSocket-Accept = base64(sha1(key + GUID)). Used by tests too. */
int ws_make_accept_key(const char *client_key, char *out, size_t out_size);

/* ---------- frames ---------- */

/* Blocks until one event happens (see ws_event_t). */
ws_event_t ws_read_message(SOCKET s, ws_reader_t *r);

/* Builds a server->client frame header (never masked). Returns 2, 4 or 10. */
size_t ws_build_header(uint8_t hdr[10], int opcode, size_t payload_len);

/* Sends one complete frame (FIN=1). 0 = ok, -1 = error. */
int ws_send_frame(SOCKET s, int opcode, const void *payload, size_t len);

/* Sends a close frame with a 2-byte status code. */
int ws_send_close(SOCKET s, uint16_t code);

/* True if the bytes are well-formed UTF-8 (required for text frames). */
int utf8_is_valid(const uint8_t *s, size_t len);

#endif /* WEBSOCKET_H */
