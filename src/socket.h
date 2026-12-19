/*
 * socket.h - thin, well-checked wrappers around Winsock2.
 *
 * TCP is a byte STREAM, not a message protocol:
 *   - send() may accept fewer bytes than requested  -> send_all() loops.
 *   - recv() may return fewer bytes than requested  -> recv_exact() loops.
 */
#ifndef SOCKET_H
#define SOCKET_H

#include "platform.h"
#include <stddef.h>

/* Result codes of recv_exact(). */
#define NET_OK      1    /* all requested bytes were read                  */
#define NET_CLOSED  0    /* peer closed the connection                     */
#define NET_ERROR  (-1)  /* socket error, or the peer stalled mid-message  */
#define NET_IDLE   (-2)  /* timeout while NO byte had arrived yet          */

int    net_init(void);       /* WSAStartup. 0 = ok, -1 = failure          */
void   net_cleanup(void);    /* WSACleanup                                */

/* Creates a listening TCP socket. bind_ip == NULL means "all interfaces". */
SOCKET net_listen(int port, const char *bind_ip);

/* Sets the receive and send timeouts (milliseconds). */
int    net_set_timeouts(SOCKET s, int recv_ms, int send_ms);

/* Disables Nagle's algorithm so small chat frames are sent immediately. */
void   net_set_nodelay(SOCKET s);

/* Sends exactly len bytes. 0 = ok, -1 = error. */
int    send_all(SOCKET s, const void *buf, size_t len);

/*
 * Reads exactly len bytes.
 * allow_idle != 0: if the receive timeout fires before the FIRST byte,
 * returns NET_IDLE (lets the caller do heartbeat work).
 * If the timeout fires after some bytes arrived, the peer is only allowed
 * to stall for STALL_TIMEOUT_MS before NET_ERROR is returned.
 */
int    recv_exact(SOCKET s, void *buf, size_t len, int allow_idle);

/* Human-readable text for a Winsock error code. */
const char *net_strerror(int err, char *buf, size_t buf_size);

/* Writes the peer address of a connected socket as text. */
void   net_peer_ip(SOCKET s, char *out, size_t out_size);

#endif /* SOCKET_H */
