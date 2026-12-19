/*
 * room.h - chat rooms: membership, broadcast, bounded history.
 *
 * All functions are thread-safe (one room lock protects the room table).
 * The room lock is NEVER held while sending: broadcast first takes a
 * snapshot of the members (retaining each client), unlocks, and only then
 * writes to the sockets. A slow or dead client can therefore never freeze
 * the whole room.
 */
#ifndef ROOM_H
#define ROOM_H

#include "client.h"
#include <stddef.h>

typedef enum {
    ROOM_OK = 0,
    ROOM_ERR_TOO_MANY_ROOMS,    /* server already has MAX_ROOMS rooms        */
    ROOM_ERR_ROOM_FULL,         /* room already has MAX_ROOM_MEMBERS         */
    ROOM_ERR_TOO_MANY_JOINED,   /* client is already in MAX_CLIENT_ROOMS     */
    ROOM_ERR_ALREADY_MEMBER,
    ROOM_ERR_NOT_MEMBER,        /* also returned for rooms that do not exist */
    ROOM_ERR_INTERNAL
} room_status_t;

void          rooms_init(void);
void          rooms_cleanup(void);

/* Creates the room if needed, adds c, replays history to c, announces it. */
room_status_t room_join(client_t *c, const char *room);

/* Announces the departure to the room (including c), then removes c. */
room_status_t room_leave(client_t *c, const char *room);

/* Removes c from every room (used when a client disconnects). */
void          room_leave_all(client_t *c);

/* Stores the message in the history and broadcasts it to all members. */
room_status_t room_post(client_t *sender, const char *room, const char *text);

/* "ali,sara,omar" - requester must be a member. */
room_status_t room_users(const client_t *requester, const char *room, char *out, size_t cap);

/* "general:3,dev:1" - every room with its member count. */
void          room_list(char *out, size_t cap);

int           room_count(void);

#endif /* ROOM_H */
