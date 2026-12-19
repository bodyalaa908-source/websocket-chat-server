#include "room.h"
#include "logger.h"
#include "message.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/*
 * MEMBERSHIP AND REFERENCES
 * A room stores raw client_t pointers WITHOUT taking a reference. That is
 * safe because of one rule: a client's own thread calls room_leave_all()
 * before it releases its reference, so a pointer stored in a room always
 * points to a live client. Snapshots, in contrast, retain every client,
 * because they are used after the room lock has been released.
 */

typedef struct {
    char      from[USERNAME_MAX + 1];
    char      text[TEXT_MAX + 1];
    long long ts;
} hist_entry_t;

typedef struct {
    char         name[ROOM_MAX + 1];
    client_t    *members[MAX_ROOM_MEMBERS];
    int          count;
    hist_entry_t history[HISTORY_SIZE];   /* ring buffer                       */
    int          hist_next;               /* slot the next entry is written to */
    int          hist_count;              /* how many slots are filled         */
} room_t;

static room_t          *g_rooms[MAX_ROOMS];   /* NULL = free slot; heap-allocated */
static CRITICAL_SECTION g_lock;

/* ---------------------------------------------------------------------
 *  Helpers (all require g_lock to be held)
 * --------------------------------------------------------------------- */

static int find_room(const char *name)
{
    int i;
    for (i = 0; i < MAX_ROOMS; i++)
        if (g_rooms[i] != NULL && str_ieq(g_rooms[i]->name, name))
            return i;
    return -1;
}

static int member_index(const room_t *r, const client_t *c)
{
    int i;
    for (i = 0; i < r->count; i++)
        if (r->members[i] == c)
            return i;
    return -1;
}

static int rooms_joined_by(const client_t *c)
{
    int i, n = 0;
    for (i = 0; i < MAX_ROOMS; i++)
        if (g_rooms[i] != NULL && member_index(g_rooms[i], c) >= 0)
            n++;
    return n;
}

/* Returns the slot index, -1 if the table is full, -2 if malloc failed. */
static int create_room(const char *name)
{
    int i;
    for (i = 0; i < MAX_ROOMS; i++) {
        if (g_rooms[i] == NULL) {
            room_t *r = (room_t *)calloc(1, sizeof *r);   /* zeroed */
            if (r == NULL)
                return -2;
            snprintf(r->name, sizeof r->name, "%s", name);
            g_rooms[i] = r;
            LOG_I("room '%s' created", r->name);
            return i;
        }
    }
    return -1;
}

static void remove_member(room_t *r, int idx)
{
    memmove(&r->members[idx], &r->members[idx + 1],
            (size_t)(r->count - idx - 1) * sizeof r->members[0]);
    r->count--;
}

/* Frees the room (and its history) when the last member left. */
static void delete_room_if_empty(int idx)
{
    if (g_rooms[idx] != NULL && g_rooms[idx]->count == 0) {
        LOG_I("room '%s' deleted (empty)", g_rooms[idx]->name);
        free(g_rooms[idx]);
        g_rooms[idx] = NULL;
    }
}

static void history_push(room_t *r, const char *from, const char *text, long long ts)
{
    hist_entry_t *e = &r->history[r->hist_next];
    snprintf(e->from, sizeof e->from, "%s", from);
    snprintf(e->text, sizeof e->text, "%s", text);
    e->ts = ts;
    r->hist_next = (r->hist_next + 1) % HISTORY_SIZE;   /* wrap: overwrite the oldest */
    if (r->hist_count < HISTORY_SIZE)
        r->hist_count++;
}

/* Copies the history in chronological order into a new heap array. */
static hist_entry_t *history_copy(const room_t *r, int *n_out)
{
    hist_entry_t *copy;
    int i, start;

    *n_out = 0;
    if (r->hist_count == 0)
        return NULL;
    copy = (hist_entry_t *)malloc((size_t)r->hist_count * sizeof *copy);
    if (copy == NULL)
        return NULL;
    start = (r->hist_next - r->hist_count + HISTORY_SIZE) % HISTORY_SIZE;
    for (i = 0; i < r->hist_count; i++)
        copy[i] = r->history[(start + i) % HISTORY_SIZE];
    *n_out = r->hist_count;
    return copy;
}

/* ---------------------------------------------------------------------
 *  Snapshots: members copied out under the lock, used after unlocking
 * --------------------------------------------------------------------- */

typedef struct {
    client_t *list[MAX_ROOM_MEMBERS];
    int       n;
} snapshot_t;

static void snap_take(const room_t *r, snapshot_t *s)
{
    int i;
    s->n = 0;
    for (i = 0; i < r->count; i++)
        s->list[s->n++] = client_retain(r->members[i]);
}

/* Sends to everyone in the snapshot, then drops the references. */
static void snap_send_release(snapshot_t *s, const char *json, size_t len)
{
    int i;
    for (i = 0; i < s->n; i++) {
        client_send_text(s->list[i], json, len);   /* failure kills that client only */
        client_release(s->list[i]);
    }
    s->n = 0;
}

static void snap_release_only(snapshot_t *s)
{
    int i;
    for (i = 0; i < s->n; i++)
        client_release(s->list[i]);
    s->n = 0;
}

static void send_event(snapshot_t *s, const char *event, const char *room, const char *user)
{
    char out[OUT_MAX];
    kv_t kv[3];
    int len;

    kv[0].key = "event"; kv[0].val = event; kv[0].raw = 0;
    kv[1].key = "room";  kv[1].val = room;  kv[1].raw = 0;
    kv[2].key = "user";  kv[2].val = user;  kv[2].raw = 0;
    len = msg_build(out, sizeof out, "event", kv, 3);
    if (len > 0)
        snap_send_release(s, out, (size_t)len);
    else
        snap_release_only(s);
}

/* ---------------------------------------------------------------------
 *  Public API
 * --------------------------------------------------------------------- */

void rooms_init(void)
{
    InitializeCriticalSection(&g_lock);
}

void rooms_cleanup(void)
{
    int i;
    for (i = 0; i < MAX_ROOMS; i++) {
        free(g_rooms[i]);
        g_rooms[i] = NULL;
    }
    DeleteCriticalSection(&g_lock);
}

static void send_history(client_t *c, const char *room, const hist_entry_t *h, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        char out[OUT_MAX];
        char ts[32];
        kv_t kv[5];
        int len;

        snprintf(ts, sizeof ts, "%lld", h[i].ts);
        kv[0].key = "room"; kv[0].val = room;      kv[0].raw = 0;
        kv[1].key = "from"; kv[1].val = h[i].from; kv[1].raw = 0;
        kv[2].key = "text"; kv[2].val = h[i].text; kv[2].raw = 0;
        kv[3].key = "ts";   kv[3].val = ts;        kv[3].raw = 1;
        kv[4].key = "hist"; kv[4].val = "1";       kv[4].raw = 0;   /* marks a replayed message */
        len = msg_build(out, sizeof out, "msg", kv, 5);
        if (len > 0 && client_send_text(c, out, (size_t)len) != 0)
            return;
    }
}

room_status_t room_join(client_t *c, const char *name)
{
    snapshot_t snap;
    hist_entry_t *hist = NULL;
    int hist_n = 0, idx;
    room_status_t st = ROOM_OK;
    char canon[ROOM_MAX + 1] = "";

    snap.n = 0;
    EnterCriticalSection(&g_lock);

    idx = find_room(name);
    if (idx >= 0 && member_index(g_rooms[idx], c) >= 0) {
        st = ROOM_ERR_ALREADY_MEMBER;
    } else if (rooms_joined_by(c) >= MAX_CLIENT_ROOMS) {
        st = ROOM_ERR_TOO_MANY_JOINED;
    } else {
        if (idx < 0) {
            idx = create_room(name);
            if (idx == -1) st = ROOM_ERR_TOO_MANY_ROOMS;
            else if (idx == -2) st = ROOM_ERR_INTERNAL;
        }
        if (st == ROOM_OK) {
            room_t *r = g_rooms[idx];
            if (r->count >= MAX_ROOM_MEMBERS) {
                st = ROOM_ERR_ROOM_FULL;
            } else {
                r->members[r->count++] = c;
                hist = history_copy(r, &hist_n);   /* same lock hold as the add: */
                snap_take(r, &snap);               /* no message is missed or duplicated */
                snprintf(canon, sizeof canon, "%s", r->name);
            }
        }
    }
    LeaveCriticalSection(&g_lock);

    if (st != ROOM_OK)
        return st;

    LOG_I("'%s' joined room '%s'", c->name, canon);
    send_history(c, canon, hist, hist_n);
    free(hist);
    send_event(&snap, "join", canon, c->name);     /* includes the joiner: acts as the ack */
    return ROOM_OK;
}

room_status_t room_leave(client_t *c, const char *name)
{
    snapshot_t snap;
    char canon[ROOM_MAX + 1];
    int idx, m;

    snap.n = 0;
    EnterCriticalSection(&g_lock);
    idx = find_room(name);
    if (idx < 0 || (m = member_index(g_rooms[idx], c)) < 0) {
        LeaveCriticalSection(&g_lock);
        return ROOM_ERR_NOT_MEMBER;
    }
    snprintf(canon, sizeof canon, "%s", g_rooms[idx]->name);
    snap_take(g_rooms[idx], &snap);                /* includes the leaver */
    remove_member(g_rooms[idx], m);
    delete_room_if_empty(idx);
    LeaveCriticalSection(&g_lock);

    LOG_I("'%s' left room '%s'", c->name, canon);
    send_event(&snap, "leave", canon, c->name);
    return ROOM_OK;
}

void room_leave_all(client_t *c)
{
    for (;;) {
        snapshot_t snap;
        char canon[ROOM_MAX + 1] = "";
        int i, found = 0;

        snap.n = 0;
        EnterCriticalSection(&g_lock);
        for (i = 0; i < MAX_ROOMS && !found; i++) {
            int m;
            if (g_rooms[i] == NULL || (m = member_index(g_rooms[i], c)) < 0)
                continue;
            found = 1;
            snprintf(canon, sizeof canon, "%s", g_rooms[i]->name);
            remove_member(g_rooms[i], m);          /* leaver gets no event: it is gone */
            snap_take(g_rooms[i], &snap);
            delete_room_if_empty(i);
        }
        LeaveCriticalSection(&g_lock);

        if (!found)
            return;
        send_event(&snap, "leave", canon, c->name);
    }
}

room_status_t room_post(client_t *sender, const char *name, const char *text)
{
    snapshot_t snap;
    char canon[ROOM_MAX + 1];
    char out[OUT_MAX];
    char ts[32];
    kv_t kv[4];
    long long now = (long long)time(NULL);
    int idx, len;

    snap.n = 0;
    EnterCriticalSection(&g_lock);
    idx = find_room(name);
    if (idx < 0 || member_index(g_rooms[idx], sender) < 0) {
        LeaveCriticalSection(&g_lock);
        return ROOM_ERR_NOT_MEMBER;
    }
    snprintf(canon, sizeof canon, "%s", g_rooms[idx]->name);
    history_push(g_rooms[idx], sender->name, text, now);
    snap_take(g_rooms[idx], &snap);
    LeaveCriticalSection(&g_lock);

    snprintf(ts, sizeof ts, "%lld", now);
    kv[0].key = "room"; kv[0].val = canon;        kv[0].raw = 0;
    kv[1].key = "from"; kv[1].val = sender->name; kv[1].raw = 0;
    kv[2].key = "text"; kv[2].val = text;         kv[2].raw = 0;
    kv[3].key = "ts";   kv[3].val = ts;           kv[3].raw = 1;
    len = msg_build(out, sizeof out, "msg", kv, 4);
    if (len <= 0) {
        snap_release_only(&snap);
        return ROOM_ERR_INTERNAL;
    }
    LOG_D("[%s] %s: %s", canon, sender->name, text);
    snap_send_release(&snap, out, (size_t)len);
    return ROOM_OK;
}

room_status_t room_users(const client_t *requester, const char *name, char *out, size_t cap)
{
    int idx, i;
    size_t used = 0;

    if (cap == 0)
        return ROOM_ERR_INTERNAL;
    out[0] = '\0';

    EnterCriticalSection(&g_lock);
    idx = find_room(name);
    if (idx < 0 || member_index(g_rooms[idx], requester) < 0) {
        LeaveCriticalSection(&g_lock);
        return ROOM_ERR_NOT_MEMBER;
    }
    for (i = 0; i < g_rooms[idx]->count; i++) {
        int n = snprintf(out + used, cap - used, "%s%s", i ? "," : "", g_rooms[idx]->members[i]->name);
        if (n < 0 || (size_t)n >= cap - used)
            break;                                 /* cannot happen with our limits */
        used += (size_t)n;
    }
    LeaveCriticalSection(&g_lock);
    return ROOM_OK;
}

void room_list(char *out, size_t cap)
{
    int i, first = 1;
    size_t used = 0;

    if (cap == 0)
        return;
    out[0] = '\0';
    EnterCriticalSection(&g_lock);
    for (i = 0; i < MAX_ROOMS; i++) {
        int n;
        if (g_rooms[i] == NULL)
            continue;
        n = snprintf(out + used, cap - used, "%s%s:%d", first ? "" : ",",
                     g_rooms[i]->name, g_rooms[i]->count);
        if (n < 0 || (size_t)n >= cap - used)
            break;
        used += (size_t)n;
        first = 0;
    }
    LeaveCriticalSection(&g_lock);
}

int room_count(void)
{
    int i, n = 0;
    EnterCriticalSection(&g_lock);
    for (i = 0; i < MAX_ROOMS; i++)
        if (g_rooms[i] != NULL)
            n++;
    LeaveCriticalSection(&g_lock);
    return n;
}
