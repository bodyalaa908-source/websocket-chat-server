#include "client.h"
#include "logger.h"
#include "message.h"
#include "room.h"
#include "socket.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------------
 *  Registry: fixed table of all connected clients
 * --------------------------------------------------------------------- */

static client_t        *g_table[MAX_CLIENTS];
static int              g_count = 0;
static CRITICAL_SECTION g_reg_lock;
static volatile LONG    g_next_id = 0;
static volatile LONG    g_active_threads = 0;

/* Atomic read of a flag that other threads change with Interlocked*().
 * (A plain read of a shared variable is a data race, even if it "usually works".) */
static LONG atomic_load(volatile LONG *p)
{
    return InterlockedCompareExchange(p, 0, 0);
}

void clients_init(void)
{
    InitializeCriticalSection(&g_reg_lock);
}

void clients_cleanup(void)
{
    DeleteCriticalSection(&g_reg_lock);
}

/* ---------------------------------------------------------------------
 *  Creation and reference counting
 * --------------------------------------------------------------------- */

client_t *client_create(SOCKET s, const char *ip)
{
    client_t *c = (client_t *)calloc(1, sizeof *c);   /* all fields zeroed */
    if (c == NULL)
        return NULL;
    c->sock = s;
    c->id = (int)InterlockedIncrement(&g_next_id);
    snprintf(c->ip, sizeof c->ip, "%s", ip);
    c->refs = 1;
    InitializeCriticalSection(&c->send_lock);
    rl_init(&c->limiter, RATE_CAPACITY, RATE_REFILL_PER_SEC, rl_now());
    return c;
}

client_t *client_retain(client_t *c)
{
    InterlockedIncrement(&c->refs);
    return c;
}

void client_release(client_t *c)
{
    if (InterlockedDecrement(&c->refs) == 0) {        /* we were the last holder */
        if (c->sock != INVALID_SOCKET)
            closesocket(c->sock);
        DeleteCriticalSection(&c->send_lock);
        free(c);
    }
}

static void registry_remove(client_t *c)
{
    int i, removed = 0;

    EnterCriticalSection(&g_reg_lock);
    for (i = 0; i < MAX_CLIENTS; i++) {
        if (g_table[i] == c) {
            g_table[i] = NULL;
            g_count--;
            removed = 1;
            break;
        }
    }
    LeaveCriticalSection(&g_reg_lock);
    if (removed)
        client_release(c);                            /* the registry's reference */
}

int client_count(void)
{
    int n;
    EnterCriticalSection(&g_reg_lock);
    n = g_count;
    LeaveCriticalSection(&g_reg_lock);
    return n;
}

int client_login(client_t *c, const char *name)
{
    int i, rc = 0;

    EnterCriticalSection(&g_reg_lock);
    if (c->logged_in) {
        rc = -2;
    } else {
        for (i = 0; i < MAX_CLIENTS; i++) {
            if (g_table[i] != NULL && g_table[i]->logged_in && str_ieq(g_table[i]->name, name)) {
                rc = -1;
                break;
            }
        }
        if (rc == 0) {                                /* check + set under ONE lock hold */
            snprintf(c->name, sizeof c->name, "%s", name);
            InterlockedExchange(&c->logged_in, 1);
        }
    }
    LeaveCriticalSection(&g_reg_lock);
    return rc;
}

client_t *client_find(const char *name)
{
    client_t *found = NULL;
    int i;

    EnterCriticalSection(&g_reg_lock);
    for (i = 0; i < MAX_CLIENTS; i++) {
        if (g_table[i] != NULL && g_table[i]->logged_in && str_ieq(g_table[i]->name, name)) {
            found = client_retain(g_table[i]);        /* caller must release */
            break;
        }
    }
    LeaveCriticalSection(&g_reg_lock);
    return found;
}

/* ---------------------------------------------------------------------
 *  Sending
 * --------------------------------------------------------------------- */

/* Caller holds send_lock. */
static void kill_locked(client_t *c)
{
    InterlockedExchange(&c->dead, 1);
    if (c->sock != INVALID_SOCKET)
        shutdown(c->sock, SD_BOTH);                   /* wakes the thread blocked in recv() */
}

void client_kill(client_t *c)
{
    EnterCriticalSection(&c->send_lock);
    kill_locked(c);
    LeaveCriticalSection(&c->send_lock);
}

/* One frame, one lock hold: two threads can never interleave their bytes. */
static int send_locked(client_t *c, int opcode, const void *data, size_t len, int is_close)
{
    int rc = -1;

    EnterCriticalSection(&c->send_lock);
    /* After a close frame has been sent, nothing else may follow it. */
    if (c->sock != INVALID_SOCKET && !atomic_load(&c->closing)) {
        rc = ws_send_frame(c->sock, opcode, data, len);
        if (is_close)
            InterlockedExchange(&c->closing, 1);
        if (rc != 0)
            kill_locked(c);   /* a failed/partial write corrupts the stream */
    }
    LeaveCriticalSection(&c->send_lock);
    return rc;
}

int client_send_text(client_t *c, const char *data, size_t len)
{
    return send_locked(c, WS_OP_TEXT, data, len, 0);
}

int client_send_control(client_t *c, int opcode, const void *payload, size_t len)
{
    return send_locked(c, opcode, payload, len, 0);
}

int client_send_close(client_t *c, uint16_t code)
{
    uint8_t body[2];
    body[0] = (uint8_t)(code >> 8);
    body[1] = (uint8_t)code;
    return send_locked(c, WS_OP_CLOSE, body, sizeof body, 1);
}

/* ---------------------------------------------------------------------
 *  The client's thread
 * --------------------------------------------------------------------- */

static void run_session(client_t *c)
{
    int idle = 0;

    while (!atomic_load(&c->dead)) {
        ws_event_t ev = ws_read_message(c->sock, &c->reader);

        if (ev != WS_EV_IDLE)
            idle = 0;

        switch (ev) {
        case WS_EV_IDLE:
            idle++;
            if (idle == PING_AFTER_TICKS)
                client_send_control(c, WS_OP_PING, "hb", 2);   /* are you still there? */
            if (idle >= DEAD_AFTER_TICKS) {
                LOG_W("client #%d timed out (no data, no pong)", c->id);
                return;
            }
            break;

        case WS_EV_TEXT:
            if (msg_handle(c, (const char *)c->reader.data, c->reader.len) == MSG_KICK) {
                client_send_close(c, WS_CLOSE_POLICY);
                return;
            }
            break;

        case WS_EV_BINARY:
            LOG_W("client #%d sent a binary message (unsupported)", c->id);
            client_send_close(c, WS_CLOSE_UNSUPPORTED);
            return;

        case WS_EV_PING:                              /* must answer with the same payload */
            client_send_control(c, WS_OP_PONG, c->reader.ctrl, c->reader.ctrl_len);
            break;

        case WS_EV_PONG:
            break;

        case WS_EV_CLOSE:                             /* echo the close, then stop */
            client_send_close(c, c->reader.close_code == 1005 ? WS_CLOSE_NORMAL : c->reader.close_code);
            return;

        case WS_EV_PROTOCOL_ERROR:
            LOG_W("client #%d violated the protocol (close code %u)", c->id, (unsigned)c->reader.close_code);
            client_send_close(c, c->reader.close_code);
            return;

        case WS_EV_DISCONNECT:
            return;
        }
    }
}

/* After our FIN, keep reading (and discarding) until the peer closes too, or
 * 2 seconds pass, whichever comes first. Why: closing a socket that still has
 * UNREAD incoming data makes the OS send a TCP reset, which can destroy the
 * close frame we just sent before the peer has read it. The bound is a TIME
 * limit, so a peer that keeps streaming data cannot hold the thread forever. */
#define DRAIN_LIMIT_MS 2000
static void drain_socket(SOCKET s)
{
    char buf[4096];
    DWORD ms = 200;
    ULONGLONG deadline = GetTickCount64() + DRAIN_LIMIT_MS;

    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&ms, sizeof ms);
    while (GetTickCount64() < deadline)
        if (recv(s, buf, sizeof buf, 0) <= 0)
            break;
}

static void disconnect(client_t *c)
{
    /* 1. Make the client unreachable: no room, no registry entry.        */
    room_leave_all(c);
    registry_remove(c);

    /* 2. Close the socket. Only THIS thread ever closes it, and it is
     *    marked INVALID under send_lock, so a broadcaster can never write
     *    to a closed (and possibly re-used) handle.                      */
    EnterCriticalSection(&c->send_lock);
    if (c->sock != INVALID_SOCKET)
        shutdown(c->sock, SD_SEND);
    LeaveCriticalSection(&c->send_lock);

    if (atomic_load(&c->closing) && !atomic_load(&c->dead))
        drain_socket(c->sock);

    EnterCriticalSection(&c->send_lock);
    if (c->sock != INVALID_SOCKET) {
        closesocket(c->sock);
        c->sock = INVALID_SOCKET;
    }
    LeaveCriticalSection(&c->send_lock);

    LOG_I("client #%d (%s) disconnected, %d connected", c->id,
          c->logged_in ? c->name : "not logged in", client_count());
}

static DWORD WINAPI client_main(LPVOID arg)
{
    client_t *c = (client_t *)arg;

    LOG_I("client #%d connected from %s", c->id, c->ip);
    net_set_timeouts(c->sock, HANDSHAKE_TIMEOUT_MS, SEND_TIMEOUT_MS);

    if (ws_handshake(c->sock) == 0) {
        net_set_timeouts(c->sock, RECV_TICK_MS, SEND_TIMEOUT_MS);
        run_session(c);
    } else {
        LOG_W("client #%d: WebSocket handshake failed", c->id);
    }

    disconnect(c);
    client_release(c);                                /* the thread's own reference */
    InterlockedDecrement(&g_active_threads);          /* LAST action: touches no client memory */
    return 0;
}

int client_start(client_t *c)
{
    HANDLE h;
    int i, slot = -1;

    EnterCriticalSection(&g_reg_lock);
    for (i = 0; i < MAX_CLIENTS; i++) {
        if (g_table[i] == NULL) {
            slot = i;
            break;
        }
    }
    if (slot >= 0) {
        g_table[slot] = client_retain(c);             /* registry's reference */
        g_count++;
    }
    LeaveCriticalSection(&g_reg_lock);
    if (slot < 0)
        return -1;

    client_retain(c);                                 /* the thread's reference */
    InterlockedIncrement(&g_active_threads);
    h = CreateThread(NULL, 256 * 1024, client_main, c, 0, NULL);
    if (h == NULL) {
        LOG_E("CreateThread failed (error %lu)", (unsigned long)GetLastError());
        InterlockedDecrement(&g_active_threads);
        client_release(c);
        registry_remove(c);
        return -1;
    }
    CloseHandle(h);                                   /* we never join: the counter is enough */
    return 0;
}

/* ---------------------------------------------------------------------
 *  Shutdown support
 * --------------------------------------------------------------------- */

void clients_close_all(uint16_t code)
{
    client_t *snap[MAX_CLIENTS];
    int i, n = 0;

    EnterCriticalSection(&g_reg_lock);
    for (i = 0; i < MAX_CLIENTS; i++)
        if (g_table[i] != NULL)
            snap[n++] = client_retain(g_table[i]);
    LeaveCriticalSection(&g_reg_lock);

    for (i = 0; i < n; i++) {
        client_send_close(snap[i], code);
        InterlockedExchange(&snap[i]->dead, 1);       /* thread notices within one tick */
        client_release(snap[i]);
    }
}

int clients_wait_all(unsigned timeout_ms)
{
    ULONGLONG deadline = GetTickCount64() + timeout_ms;

    while (atomic_load(&g_active_threads) > 0 && GetTickCount64() < deadline)
        Sleep(20);
    return (int)atomic_load(&g_active_threads);
}
