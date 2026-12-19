#include "socket.h"
#include "config.h"
#include "logger.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

int net_init(void)
{
    WSADATA wsa;
    int rc = WSAStartup(MAKEWORD(2, 2), &wsa);   /* ask for Winsock 2.2 */
    if (rc != 0) {
        LOG_E("WSAStartup failed with code %d", rc);
        return -1;
    }
    return 0;
}

void net_cleanup(void)
{
    WSACleanup();
}

const char *net_strerror(int err, char *buf, size_t buf_size)
{
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             NULL, (DWORD)err, 0, buf, (DWORD)buf_size, NULL);
    if (n == 0) {
        snprintf(buf, buf_size, "Winsock error %d", err);
    } else {
        while (n > 0 && (buf[n - 1] == '\r' || buf[n - 1] == '\n' || buf[n - 1] == ' '))
            buf[--n] = '\0';                      /* trim trailing CRLF */
    }
    return buf;
}

SOCKET net_listen(int port, const char *bind_ip)
{
    SOCKET s;
    struct sockaddr_in addr;
    char msg[256];
    int opt = 1;

    s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        LOG_E("socket() failed: %s", net_strerror(WSAGetLastError(), msg, sizeof msg));
        return INVALID_SOCKET;
    }

    /* Refuse to share the port with another program (Windows-specific). */
    if (setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&opt, sizeof opt) != 0)
        LOG_W("SO_EXCLUSIVEADDRUSE not set: %s", net_strerror(WSAGetLastError(), msg, sizeof msg));

    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);   /* host -> network byte order */
    if (bind_ip == NULL) {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (inet_pton(AF_INET, bind_ip, &addr.sin_addr) != 1) {
        LOG_E("invalid bind address '%s'", bind_ip);
        closesocket(s);
        return INVALID_SOCKET;
    }

    if (bind(s, (struct sockaddr *)&addr, sizeof addr) == SOCKET_ERROR) {
        LOG_E("bind() to port %d failed: %s", port,
              net_strerror(WSAGetLastError(), msg, sizeof msg));
        closesocket(s);
        return INVALID_SOCKET;
    }
    if (listen(s, SOMAXCONN) == SOCKET_ERROR) {
        LOG_E("listen() failed: %s", net_strerror(WSAGetLastError(), msg, sizeof msg));
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

int net_set_timeouts(SOCKET s, int recv_ms, int send_ms)
{
    DWORD r = (DWORD)recv_ms;   /* Windows takes milliseconds as a DWORD */
    DWORD t = (DWORD)send_ms;
    int rc = 0;

    if (setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&r, sizeof r) != 0)
        rc = -1;
    if (setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&t, sizeof t) != 0)
        rc = -1;
    return rc;
}

void net_set_nodelay(SOCKET s)
{
    int on = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&on, sizeof on);
}

int send_all(SOCKET s, const void *buf, size_t len)
{
    const char *p = (const char *)buf;

    while (len > 0) {
        int chunk = len > INT_MAX ? INT_MAX : (int)len;
        int n = send(s, p, chunk, 0);
        if (n == SOCKET_ERROR || n == 0)
            return -1;
        p += n;                 /* advance past the bytes that were accepted */
        len -= (size_t)n;
    }
    return 0;
}

int recv_exact(SOCKET s, void *buf, size_t len, int allow_idle)
{
    char *p = (char *)buf;
    size_t got = 0;
    ULONGLONG last_progress = GetTickCount64();

    while (got < len) {
        size_t want = len - got;
        int n = recv(s, p + got, want > INT_MAX ? INT_MAX : (int)want, 0);

        if (n > 0) {
            got += (size_t)n;
            last_progress = GetTickCount64();
            continue;
        }
        if (n == 0)
            return NET_CLOSED;               /* orderly shutdown by the peer */

        {
            int err = WSAGetLastError();
            if (err == WSAETIMEDOUT || err == WSAEWOULDBLOCK) {
                if (got == 0 && allow_idle)
                    return NET_IDLE;
                if (GetTickCount64() - last_progress > STALL_TIMEOUT_MS)
                    return NET_ERROR;        /* peer stopped in mid-message */
                continue;
            }
            return NET_ERROR;                /* reset, aborted, shut down... */
        }
    }
    return NET_OK;
}

void net_peer_ip(SOCKET s, char *out, size_t out_size)
{
    struct sockaddr_in a;
    int alen = (int)sizeof a;

    snprintf(out, out_size, "unknown");
    if (getpeername(s, (struct sockaddr *)&a, &alen) == 0)
        inet_ntop(AF_INET, &a.sin_addr, out, out_size);
}
