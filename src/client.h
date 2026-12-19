/*
 * client.h - one connected client, the registry of all clients, and the
 * per-client thread.
 *
 * LIFETIME (reference counting)
 *   A client_t is shared between its own thread, the registry, and any other
 *   thread that is broadcasting to it. It is freed only when the LAST holder
 *   calls client_release(). Anyone who keeps a pointer to a client beyond the
 *   lock that found it MUST call client_retain() first.
 *
 * LOCKS (never held while doing slow network I/O to a different client)
 *   registry lock  - the table of clients and the `name` / `logged_in` fields
 *   room lock      - (in room.c) the table of rooms and memberships
 *   send_lock      - one per client: serialises frames written to its socket
 *   Lock order if ever nested: registry -> room -> send_lock.
 */
#ifndef CLIENT_H
#define CLIENT_H

#include "config.h"
#include "platform.h"
#include "ratelimit.h"
#include "websocket.h"
#include <stdint.h>

typedef struct client {
    SOCKET           sock;              /* INVALID_SOCKET once closed (guarded by send_lock) */
    int              id;                /* unique number, for log lines        */
    char             ip[48];
    char             name[USERNAME_MAX + 1];  /* set once at login (registry lock) */
    volatile LONG    logged_in;
    volatile LONG    refs;              /* reference count (Interlocked*)      */
    volatile LONG    dead;              /* 1 = thread must stop                */
    volatile LONG    closing;           /* 1 = a close frame was sent (guarded by send_lock) */
    CRITICAL_SECTION send_lock;
    ws_reader_t      reader;            /* only touched by the client's thread */
    rate_limiter_t   limiter;           /* only touched by the client's thread */
    int              violations;        /* consecutive rate-limit hits         */
} client_t;

/* ---- registry lifecycle ---- */
void      clients_init(void);
void      clients_cleanup(void);

/* ---- creation / lifetime ---- */
client_t *client_create(SOCKET s, const char *ip);   /* refs = 1 (caller's) */
client_t *client_retain(client_t *c);
void      client_release(client_t *c);

/* Adds to the registry and starts the client's thread. 0 = ok, -1 = failed
 * (full or thread error). The caller still owns its own reference. */
int       client_start(client_t *c);

/* ---- lookups ---- */
int       client_count(void);
int       client_login(client_t *c, const char *name);  /* 0 ok, -1 taken, -2 already logged in */
client_t *client_find(const char *name);                /* retained, or NULL */

/* ---- sending (thread-safe; return 0 on success, -1 on failure) ---- */
int       client_send_text(client_t *c, const char *data, size_t len);
int       client_send_close(client_t *c, uint16_t code);
int       client_send_control(client_t *c, int opcode, const void *payload, size_t len); /* ping/pong */

/* Marks the client dead and wakes its thread. Safe from any thread. */
void      client_kill(client_t *c);

/* ---- shutdown support ---- */
void      clients_close_all(uint16_t code);             /* close frame + kill every client */
int       clients_wait_all(unsigned timeout_ms);        /* returns threads still running   */

#endif /* CLIENT_H */
