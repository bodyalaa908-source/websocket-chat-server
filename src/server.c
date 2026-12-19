#include "server.h"
#include "client.h"
#include "config.h"
#include "logger.h"
#include "room.h"
#include "socket.h"

#include <stdio.h>
#include <string.h>

static volatile LONG g_running = 0;

/* Atomic read: g_running is written by the console / Ctrl+C thread. */
static int is_running(void)
{
    return InterlockedCompareExchange(&g_running, 0, 0) != 0;
}

void server_request_stop(void)
{
    InterlockedExchange(&g_running, 0);
}

static void reject_connection(SOCKET s, const char *why)
{
    static const char resp[] =
        "HTTP/1.1 503 Service Unavailable\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
    send_all(s, resp, sizeof resp - 1);
    closesocket(s);
    LOG_W("connection rejected: %s", why);
}

static void accept_one(SOCKET listener)
{
    struct sockaddr_in addr;
    int alen = (int)sizeof addr;
    SOCKET cs;
    client_t *c;
    char ip[48];
    char err[256];

    cs = accept(listener, (struct sockaddr *)&addr, &alen);
    if (cs == INVALID_SOCKET) {
        LOG_W("accept() failed: %s", net_strerror(WSAGetLastError(), err, sizeof err));
        return;
    }
    if (client_count() >= MAX_CLIENTS) {
        reject_connection(cs, "server is full");
        return;
    }

    net_set_nodelay(cs);
    net_peer_ip(cs, ip, sizeof ip);

    c = client_create(cs, ip);
    if (c == NULL) {
        reject_connection(cs, "out of memory");
        return;
    }
    if (client_start(c) != 0) {
        reject_connection(cs, "could not start client thread");
        c->sock = INVALID_SOCKET;                     /* reject_connection already closed it */
    }
    client_release(c);                                /* drop the creator's reference */
}

int server_run(const server_config_t *cfg)
{
    SOCKET listener;
    int left;

    clients_init();
    rooms_init();

    listener = net_listen(cfg->port, cfg->bind_ip);
    if (listener == INVALID_SOCKET) {
        rooms_cleanup();
        clients_cleanup();
        return 1;
    }
    InterlockedExchange(&g_running, 1);
    LOG_I("WebSocket chat server listening on %s:%d (max %d clients)",
          cfg->bind_ip ? cfg->bind_ip : "0.0.0.0", cfg->port, MAX_CLIENTS);

    /* select() with a timeout lets us poll g_running twice a second, so a
     * Ctrl+C or the "quit" command stops the loop without closing the
     * listening socket from a second thread. */
    while (is_running()) {
        fd_set readable;
        struct timeval tv;
        int n;

        FD_ZERO(&readable);
        FD_SET(listener, &readable);
        tv.tv_sec = 0;
        tv.tv_usec = 500 * 1000;

        n = select(0, &readable, NULL, NULL, &tv);    /* first argument is ignored on Windows */
        if (n == SOCKET_ERROR) {
            char err[256];
            LOG_E("select() failed: %s", net_strerror(WSAGetLastError(), err, sizeof err));
            break;
        }
        if (n > 0)
            accept_one(listener);
    }

    LOG_I("shutting down: closing %d client(s)", client_count());
    closesocket(listener);                            /* stop accepting */
    clients_close_all(WS_CLOSE_GOING_AWAY);           /* 1001 to everyone */
    left = clients_wait_all(5000);
    if (left > 0)
        LOG_W("%d client thread(s) did not stop in time", left);

    rooms_cleanup();
    clients_cleanup();
    LOG_I("server stopped");
    return left > 0 ? 2 : 0;
}
