/*
 * config.h - every limit of the server in one place.
 * Changing a number here changes the behaviour everywhere.
 */
#ifndef CONFIG_H
#define CONFIG_H

#define DEFAULT_PORT        9001

/* ---- capacity limits ---- */
#define MAX_CLIENTS         64     /* simultaneous connections            */
#define MAX_ROOMS           64     /* rooms that can exist at once        */
#define MAX_ROOM_MEMBERS    64     /* members inside one room             */
#define MAX_CLIENT_ROOMS    8      /* rooms one client can be in          */

/* ---- input validation limits ---- */
#define USERNAME_MIN        3
#define USERNAME_MAX        20
#define ROOM_MIN            1
#define ROOM_MAX            32
#define TEXT_MAX            1000   /* bytes of chat text per message      */

/* ---- WebSocket limits ---- */
#define WS_MAX_MESSAGE      8192   /* largest accepted frame / message    */
#define WS_MAX_HEAD         4096   /* largest accepted HTTP handshake     */
#define OUT_MAX             8192   /* largest JSON message we send out    */

/* ---- timing (all in seconds unless noted) ---- */
#define RECV_TICK_MS        1000   /* recv() wakes up this often          */
#define PING_AFTER_TICKS    30     /* idle for 30 s  -> send a ping       */
#define DEAD_AFTER_TICKS    45     /* idle for 45 s  -> drop the client   */
#define HANDSHAKE_TIMEOUT_MS 5000
#define STALL_TIMEOUT_MS    10000  /* sender stalls in mid-frame          */
#define SEND_TIMEOUT_MS     5000   /* a peer that cannot receive is killed */

/* ---- bonus features ---- */
#define HISTORY_SIZE        20     /* messages remembered per room        */
#define RATE_CAPACITY       10.0   /* token bucket: burst size            */
#define RATE_REFILL_PER_SEC 5.0    /* token bucket: sustained msgs/second */
#define RATE_KICK_AFTER     20     /* consecutive violations -> close     */

#endif /* CONFIG_H */
