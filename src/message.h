/*
 * message.h - the chat protocol: parsing, validation, JSON building and the
 * command dispatcher.
 *
 * Incoming messages are FLAT JSON objects whose values are all strings:
 *     {"type":"msg","room":"general","text":"hello"}
 * A strict mini-parser for exactly this shape is smaller, safer and easier
 * to explain than a general JSON library.
 */
#ifndef MESSAGE_H
#define MESSAGE_H

#include "client.h"
#include "config.h"
#include <stddef.h>

/* ---------- parsing ---------- */

typedef struct {
    char type[16];
    char user[USERNAME_MAX + 1];
    char room[ROOM_MAX + 1];
    char to[USERNAME_MAX + 1];
    char text[TEXT_MAX + 1];
} parsed_msg_t;

#define PARSE_OK        0
#define PARSE_BAD_JSON  1    /* syntax error, non-string value, duplicate key... */
#define PARSE_TOO_LONG  2    /* a known field is longer than its limit           */

/* Fills *out (unknown keys are skipped, missing ones stay empty). */
int msg_parse(const char *json, size_t len, parsed_msg_t *out);

/* Case-insensitive ASCII string equality (usernames and rooms ignore case). */
int str_ieq(const char *a, const char *b);

/* ---------- validation (1 = valid) ---------- */
int valid_username(const char *s);   /* 3-20 chars of [A-Za-z0-9_]              */
int valid_room(const char *s);       /* 1-32 chars of [A-Za-z0-9_]              */
int valid_text(const char *s);       /* 1-TEXT_MAX bytes, not blank, no controls */

/* ---------- building outgoing JSON ---------- */

typedef struct {
    const char *key;
    const char *val;
    int         raw;    /* 1 = emit val unquoted (a number) */
} kv_t;

/* Writes {"type":"<type>", key:val, ...} into out. Strings are escaped.
 * Returns the length, or -1 if it does not fit in cap bytes. */
int msg_build(char *out, size_t cap, const char *type, const kv_t *kv, size_t n);

/* ---------- command dispatcher ---------- */

#define MSG_OK    0
#define MSG_KICK  1    /* the client abused the server: close the connection */

/* Handles one complete text message from client c. */
int msg_handle(client_t *c, const char *json, size_t len);

/* Convenience: send {"type":"error","code":...,"text":...} to a client. */
void msg_send_error(client_t *c, const char *code, const char *text);

#endif /* MESSAGE_H */
