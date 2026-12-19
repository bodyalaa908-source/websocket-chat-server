#include "message.h"
#include "logger.h"
#include "room.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* =====================================================================
 *  Validation
 * ===================================================================== */

int str_ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char y = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (x != y)
            return 0;
    }
    return *a == *b;
}

static int is_name_char(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '_';
}

static int valid_name(const char *s, size_t min, size_t max)
{
    size_t n = strlen(s), i;
    if (n < min || n > max)
        return 0;
    for (i = 0; i < n; i++)
        if (!is_name_char(s[i]))
            return 0;
    return 1;
}

int valid_username(const char *s) { return valid_name(s, USERNAME_MIN, USERNAME_MAX); }
int valid_room(const char *s)     { return valid_name(s, ROOM_MIN, ROOM_MAX); }

int valid_text(const char *s)
{
    size_t n = strlen(s), i;
    int has_visible = 0;

    if (n < 1 || n > TEXT_MAX)
        return 0;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 && c != '\n' && c != '\t')
            return 0;                       /* control characters are rejected */
        if (c != ' ' && c != '\n' && c != '\t')
            has_visible = 1;
    }
    return has_visible;
}

/* =====================================================================
 *  Strict flat-JSON parser (objects with string values only)
 * ===================================================================== */

typedef struct {
    const char *p;
    const char *end;
} cursor_t;

static void skip_ws(cursor_t *c)
{
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\n' || *c->p == '\r'))
        c->p++;
}

static int hex_val(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static int read_hex4(cursor_t *c, uint32_t *out)
{
    int i;
    uint32_t v = 0;
    if (c->end - c->p < 4)
        return -1;
    for (i = 0; i < 4; i++) {
        int h = hex_val(c->p[i]);
        if (h < 0)
            return -1;
        v = (v << 4) | (uint32_t)h;
    }
    c->p += 4;
    *out = v;
    return 0;
}

/* Encodes a Unicode code point as UTF-8; returns the number of bytes. */
static size_t put_utf8(uint32_t cp, char out[4])
{
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* Reads one escape sequence (cursor is just after the backslash). */
static int read_escape(cursor_t *c, char tmp[4], size_t *tl)
{
    char e;
    if (c->p >= c->end)
        return -1;
    e = *c->p++;
    *tl = 1;
    switch (e) {
    case '"':  tmp[0] = '"';  return 0;
    case '\\': tmp[0] = '\\'; return 0;
    case '/':  tmp[0] = '/';  return 0;
    case 'b':  tmp[0] = '\b'; return 0;
    case 'f':  tmp[0] = '\f'; return 0;
    case 'n':  tmp[0] = '\n'; return 0;
    case 'r':  tmp[0] = '\r'; return 0;
    case 't':  tmp[0] = '\t'; return 0;
    case 'u': {
        uint32_t cp, lo;
        if (read_hex4(c, &cp) != 0)
            return -1;
        if (cp >= 0xD800 && cp <= 0xDBFF) {          /* high surrogate: need a low one */
            if (c->end - c->p < 2 || c->p[0] != '\\' || c->p[1] != 'u')
                return -1;
            c->p += 2;
            if (read_hex4(c, &lo) != 0 || lo < 0xDC00 || lo > 0xDFFF)
                return -1;
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {   /* lone low surrogate */
            return -1;
        }
        if (cp == 0)
            return -1;                               /* would end the C string early */
        *tl = put_utf8(cp, tmp);
        return 0;
    }
    default:
        return -1;
    }
}

/* Parses a JSON string literal. Decodes into dst (capacity cap) unless dst
 * is NULL (value is validated and skipped). Sets *overflow if it did not fit. */
static int parse_string(cursor_t *c, char *dst, size_t cap, int *overflow)
{
    size_t n = 0;

    *overflow = 0;
    if (c->p >= c->end || *c->p != '"')
        return -1;
    c->p++;

    for (;;) {
        unsigned char ch;
        char tmp[4];
        size_t tl = 1;

        if (c->p >= c->end)
            return -1;                               /* unterminated string */
        ch = (unsigned char)*c->p++;
        if (ch == '"')
            break;
        if (ch < 0x20)
            return -1;                               /* raw control char */
        if (ch == '\\') {
            if (read_escape(c, tmp, &tl) != 0)
                return -1;
        } else {
            tmp[0] = (char)ch;
        }
        if (dst != NULL) {
            if (n + tl >= cap)
                *overflow = 1;                       /* never write past the end */
            else {
                memcpy(dst + n, tmp, tl);
                n += tl;
            }
        }
    }
    if (dst != NULL)
        dst[n] = '\0';
    return 0;
}

int msg_parse(const char *json, size_t len, parsed_msg_t *out)
{
    struct field { const char *name; char *dst; size_t cap; };
    struct field fields[5];
    unsigned seen = 0;
    cursor_t cur;

    memset(out, 0, sizeof *out);
    fields[0].name = "type"; fields[0].dst = out->type; fields[0].cap = sizeof out->type;
    fields[1].name = "user"; fields[1].dst = out->user; fields[1].cap = sizeof out->user;
    fields[2].name = "room"; fields[2].dst = out->room; fields[2].cap = sizeof out->room;
    fields[3].name = "to";   fields[3].dst = out->to;   fields[3].cap = sizeof out->to;
    fields[4].name = "text"; fields[4].dst = out->text; fields[4].cap = sizeof out->text;

    cur.p = json;
    cur.end = json + len;

    skip_ws(&cur);
    if (cur.p >= cur.end || *cur.p != '{')
        return PARSE_BAD_JSON;
    cur.p++;
    skip_ws(&cur);

    if (cur.p < cur.end && *cur.p == '}') {
        cur.p++;                                     /* empty object */
    } else {
        for (;;) {
            char key[16];
            int ovf, idx = -1, i;

            skip_ws(&cur);
            if (parse_string(&cur, key, sizeof key, &ovf) != 0)
                return PARSE_BAD_JSON;
            skip_ws(&cur);
            if (cur.p >= cur.end || *cur.p != ':')
                return PARSE_BAD_JSON;
            cur.p++;
            skip_ws(&cur);

            if (!ovf) {                              /* long keys are never ours */
                for (i = 0; i < 5; i++)
                    if (strcmp(key, fields[i].name) == 0)
                        idx = i;
            }
            if (idx >= 0) {
                if (seen & (1u << idx))
                    return PARSE_BAD_JSON;           /* duplicate key */
                seen |= 1u << idx;
            }
            if (parse_string(&cur, idx >= 0 ? fields[idx].dst : NULL,
                             idx >= 0 ? fields[idx].cap : 0, &ovf) != 0)
                return PARSE_BAD_JSON;               /* also rejects non-string values */
            if (ovf)
                return PARSE_TOO_LONG;

            skip_ws(&cur);
            if (cur.p < cur.end && *cur.p == ',') {
                cur.p++;
                continue;
            }
            if (cur.p < cur.end && *cur.p == '}') {
                cur.p++;
                break;
            }
            return PARSE_BAD_JSON;
        }
    }
    skip_ws(&cur);
    return cur.p == cur.end ? PARSE_OK : PARSE_BAD_JSON;   /* nothing may follow */
}

/* =====================================================================
 *  Building JSON (bounded string builder)
 * ===================================================================== */

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
    int    bad;      /* set once anything did not fit */
} sb_t;

static void sb_put(sb_t *b, const char *s, size_t n)
{
    if (b->bad || b->len + n + 1 > b->cap) {   /* +1 for the terminating NUL */
        b->bad = 1;
        return;
    }
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = '\0';
}

static void sb_puts(sb_t *b, const char *s)
{
    sb_put(b, s, strlen(s));
}

static void sb_json_string(sb_t *b, const char *s)
{
    sb_put(b, "\"", 1);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"')        sb_put(b, "\\\"", 2);
        else if (c == '\\')  sb_put(b, "\\\\", 2);
        else if (c == '\n')  sb_put(b, "\\n", 2);
        else if (c == '\r')  sb_put(b, "\\r", 2);
        else if (c == '\t')  sb_put(b, "\\t", 2);
        else if (c < 0x20) {
            char esc[8];
            snprintf(esc, sizeof esc, "\\u%04x", c);
            sb_put(b, esc, 6);
        } else {
            sb_put(b, (const char *)&c, 1);
        }
    }
    sb_put(b, "\"", 1);
}

int msg_build(char *out, size_t cap, const char *type, const kv_t *kv, size_t n)
{
    sb_t b;
    size_t i;

    if (cap == 0)
        return -1;
    b.buf = out; b.cap = cap; b.len = 0; b.bad = 0;
    out[0] = '\0';

    sb_puts(&b, "{\"type\":");
    sb_json_string(&b, type);
    for (i = 0; i < n; i++) {
        sb_puts(&b, ",");
        sb_json_string(&b, kv[i].key);
        sb_puts(&b, ":");
        if (kv[i].raw)
            sb_puts(&b, kv[i].val);
        else
            sb_json_string(&b, kv[i].val);
    }
    sb_puts(&b, "}");
    return b.bad ? -1 : (int)b.len;
}

/* =====================================================================
 *  Command handlers
 * ===================================================================== */

static void send_built(client_t *c, const char *type, const kv_t *kv, size_t n)
{
    char out[OUT_MAX];
    int len = msg_build(out, sizeof out, type, kv, n);
    if (len > 0)
        client_send_text(c, out, (size_t)len);
}

void msg_send_error(client_t *c, const char *code, const char *text)
{
    kv_t kv[2];
    kv[0].key = "code"; kv[0].val = code; kv[0].raw = 0;
    kv[1].key = "text"; kv[1].val = text; kv[1].raw = 0;
    send_built(c, "error", kv, 2);
}

static void reply_room_error(client_t *c, room_status_t st)
{
    switch (st) {
    case ROOM_ERR_TOO_MANY_ROOMS:  msg_send_error(c, "limit", "The server has too many rooms"); break;
    case ROOM_ERR_ROOM_FULL:       msg_send_error(c, "room_full", "That room is full"); break;
    case ROOM_ERR_TOO_MANY_JOINED: msg_send_error(c, "limit", "You joined too many rooms"); break;
    case ROOM_ERR_ALREADY_MEMBER:  msg_send_error(c, "already_member", "You are already in that room"); break;
    case ROOM_ERR_NOT_MEMBER:      msg_send_error(c, "not_member", "You are not a member of that room"); break;
    default:                       msg_send_error(c, "internal", "Internal server error"); break;
    }
}

static void handle_login(client_t *c, const parsed_msg_t *m)
{
    kv_t kv[1];
    int rc;

    if (!valid_username(m->user)) {
        msg_send_error(c, "bad_request", "Username must be 3-20 characters: letters, digits, underscore");
        return;
    }
    rc = client_login(c, m->user);
    if (rc == -2) { msg_send_error(c, "already_logged_in", "You are already logged in"); return; }
    if (rc == -1) { msg_send_error(c, "name_taken", "That username is already in use"); return; }

    LOG_I("client #%d logged in as '%s'", c->id, c->name);
    kv[0].key = "user"; kv[0].val = c->name; kv[0].raw = 0;
    send_built(c, "login_ok", kv, 1);
}

static void handle_join(client_t *c, const parsed_msg_t *m)
{
    room_status_t st;
    if (!valid_room(m->room)) {
        msg_send_error(c, "bad_request", "Room name must be 1-32 characters: letters, digits, underscore");
        return;
    }
    st = room_join(c, m->room);
    if (st != ROOM_OK)
        reply_room_error(c, st);
}

static void handle_leave(client_t *c, const parsed_msg_t *m)
{
    room_status_t st;
    if (!valid_room(m->room)) {
        msg_send_error(c, "bad_request", "Invalid room name");
        return;
    }
    st = room_leave(c, m->room);
    if (st != ROOM_OK)
        reply_room_error(c, st);
}

static void handle_msg(client_t *c, const parsed_msg_t *m)
{
    room_status_t st;
    if (!valid_room(m->room)) {
        msg_send_error(c, "bad_request", "Invalid room name");
        return;
    }
    if (!valid_text(m->text)) {
        msg_send_error(c, "bad_request", "Text must be 1-1000 characters and not blank");
        return;
    }
    st = room_post(c, m->room, m->text);
    if (st != ROOM_OK)
        reply_room_error(c, st);
}

static void handle_pm(client_t *c, const parsed_msg_t *m)
{
    client_t *target;
    char out[OUT_MAX];
    char ts[32];
    kv_t kv[4];
    int len;

    if (!valid_username(m->to)) {
        msg_send_error(c, "bad_request", "Invalid recipient name");
        return;
    }
    if (!valid_text(m->text)) {
        msg_send_error(c, "bad_request", "Text must be 1-1000 characters and not blank");
        return;
    }
    if (str_ieq(m->to, c->name)) {
        msg_send_error(c, "bad_request", "You cannot send a private message to yourself");
        return;
    }
    target = client_find(m->to);                     /* retained, or NULL */
    if (target == NULL) {
        msg_send_error(c, "user_not_found", "No such user is online");
        return;
    }

    snprintf(ts, sizeof ts, "%lld", (long long)time(NULL));
    kv[0].key = "from"; kv[0].val = c->name;      kv[0].raw = 0;
    kv[1].key = "to";   kv[1].val = target->name; kv[1].raw = 0;
    kv[2].key = "text"; kv[2].val = m->text;      kv[2].raw = 0;
    kv[3].key = "ts";   kv[3].val = ts;           kv[3].raw = 1;
    len = msg_build(out, sizeof out, "pm", kv, 4);
    if (len > 0) {
        client_send_text(target, out, (size_t)len);
        client_send_text(c, out, (size_t)len);       /* echo, so the sender's GUI shows it */
    }
    client_release(target);                          /* balance client_find() */
}

static void handle_users(client_t *c, const parsed_msg_t *m)
{
    char list[MAX_ROOM_MEMBERS * (USERNAME_MAX + 1) + 1];
    kv_t kv[2];
    room_status_t st;

    if (!valid_room(m->room)) {
        msg_send_error(c, "bad_request", "Invalid room name");
        return;
    }
    st = room_users(c, m->room, list, sizeof list);
    if (st != ROOM_OK) {
        reply_room_error(c, st);
        return;
    }
    kv[0].key = "room";  kv[0].val = m->room; kv[0].raw = 0;
    kv[1].key = "users"; kv[1].val = list;    kv[1].raw = 0;
    send_built(c, "users", kv, 2);
}

static void handle_rooms(client_t *c)
{
    char list[MAX_ROOMS * (ROOM_MAX + 8) + 1];
    kv_t kv[1];

    room_list(list, sizeof list);
    kv[0].key = "rooms"; kv[0].val = list; kv[0].raw = 0;
    send_built(c, "rooms", kv, 1);
}

/* =====================================================================
 *  Dispatcher
 * ===================================================================== */

int msg_handle(client_t *c, const char *json, size_t len)
{
    parsed_msg_t m;
    int rc;

    /* Token bucket: every command costs one token (bonus feature). */
    if (!rl_allow(&c->limiter, rl_now())) {
        c->violations++;
        msg_send_error(c, "rate_limited", "You are sending messages too fast");
        if (c->violations >= RATE_KICK_AFTER) {
            LOG_W("client #%d flooded the server, disconnecting", c->id);
            return MSG_KICK;
        }
        return MSG_OK;
    }
    c->violations = 0;

    rc = msg_parse(json, len, &m);
    if (rc == PARSE_TOO_LONG) {
        msg_send_error(c, "too_large", "A field is too long");
        return MSG_OK;
    }
    if (rc != PARSE_OK) {
        msg_send_error(c, "bad_request", "Invalid message: expected a JSON object with string values");
        return MSG_OK;
    }

    if (strcmp(m.type, "login") == 0) {
        handle_login(c, &m);
    } else if (!c->logged_in) {
        msg_send_error(c, "not_logged_in", "Send a login message first");
    } else if (strcmp(m.type, "join") == 0) {
        handle_join(c, &m);
    } else if (strcmp(m.type, "leave") == 0) {
        handle_leave(c, &m);
    } else if (strcmp(m.type, "msg") == 0) {
        handle_msg(c, &m);
    } else if (strcmp(m.type, "pm") == 0) {
        handle_pm(c, &m);
    } else if (strcmp(m.type, "users") == 0) {
        handle_users(c, &m);
    } else if (strcmp(m.type, "rooms") == 0) {
        handle_rooms(c);
    } else {
        msg_send_error(c, "bad_request", "Unknown message type");
    }
    return MSG_OK;
}
