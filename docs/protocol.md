# Protocol

Two layers: the **WebSocket protocol (RFC 6455)** carries messages over TCP; on top of it the chat uses **flat JSON text messages**.

## 1. WebSocket layer (implemented in `src/websocket.c`)

### 1.1 Opening handshake

```
Client -> Server                                   Server -> Client
GET /chat HTTP/1.1                                 HTTP/1.1 101 Switching Protocols
Host: localhost:9001                               Upgrade: websocket
Upgrade: websocket                                 Connection: Upgrade
Connection: Upgrade                                Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=
Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==
Sec-WebSocket-Version: 13
```

`Sec-WebSocket-Accept = Base64( SHA-1( Sec-WebSocket-Key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11" ) )`.
The example above is the one from RFC 6455 section 1.3 and is checked by a unit test.

The server accepts the request only if all of the following hold, otherwise it answers with an HTTP error and closes:

| Check | Failure answer |
|---|---|
| method is `GET`, request line ends with `HTTP/1.1` | `405` / `400` |
| `Upgrade: websocket` (value case-insensitive) | `400` |
| `Connection` header contains the token `upgrade` | `400` |
| `Sec-WebSocket-Version: 13` | `426` + `Sec-WebSocket-Version: 13` |
| `Sec-WebSocket-Key` is 24 Base64 characters (16 bytes) | `400` |
| complete head within 4096 bytes and 5 seconds | connection dropped |

Header names are case-insensitive. The request path is ignored. Extensions and sub-protocols are not negotiated.

### 1.2 Frame format

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-------+-+-------------+-------------------------------+
|F|R|R|R| opcode|M| Payload len |    Extended payload length    |
|I|S|S|S|  (4)  |A|     (7)     |             (16/64)           |
|N|V|V|V|       |S|             |   (if payload len==126/127)   |
| |1|2|3|       |K|             |                               |
+-+-+-+-+-------+-+-------------+ - - - - - - - - - - - - - - - +
|     Masking-key (32 bits, client -> server only)              |
+---------------------------------------------------------------+
|                     Payload data (XOR-ed with key if masked)  |
+---------------------------------------------------------------+
```

How the server treats incoming frames:

| Rule | Reaction |
|---|---|
| MASK bit must be 1 (client frames) | else close **1002** |
| RSV1-3 must be 0 (no extensions) | else close **1002** |
| opcode in {0,1,2,8,9,10} | else close **1002** |
| control frames (8,9,10): FIN=1 and length <= 125 | else close **1002** |
| length must use the shortest encoding; 64-bit length top bit = 0 | else close **1002** |
| message length <= 8192 bytes (checked *before* reading the payload, also across fragments) | close **1009** |
| continuation frame only after an unfinished text/binary frame; no new data frame while one is unfinished | else close **1002** |
| text message must be valid UTF-8 | close **1007** |
| binary message | close **1003** (chat is text only) |
| close frame: payload 0 or >= 2 bytes, valid status code | echoed; invalid -> **1002** |
| ping | answered with a pong carrying the same payload |
| pong | ignored |

Frames the server sends are never masked and always have FIN=1 (we never fragment outgoing messages; one chat message always fits one frame).

### 1.3 Heartbeat and closing

* After **30 s** without any incoming data the server sends a ping; after **45 s** of silence the client is dropped.
* Close handshake: the side that wants to close sends a close frame, the other echoes it, then TCP is closed. After sending a close frame the server drains unread incoming bytes for up to 2 s so the OS does not reset the connection and destroy the close frame.
* Close codes the server sends: `1000` (echo of a normal close), `1001` (server shutting down), `1002`, `1003`, `1007`, `1008` (flooding), `1009`.

## 2. Chat layer (implemented in `src/message.c`)

Every message is **one JSON object whose values are all strings** (no numbers, booleans, arrays or nesting). Unknown keys are ignored; duplicate keys, trailing garbage and non-string values are rejected as `bad_request`. Escapes `\" \\ \/ \b \f \n \r \t \uXXXX` (including surrogate pairs) are decoded.

### 2.1 Client -> server

| Message | Fields | Meaning |
|---|---|---|
| `login` | `user` | choose a name; must be the first command |
| `join` | `room` | join a room, creating it if it does not exist |
| `leave` | `room` | leave a room |
| `msg` | `room`, `text` | broadcast to a room you are in |
| `pm` | `to`, `text` | private message to a connected user |
| `users` | `room` | list members of a room you are in |
| `rooms` | - | list all rooms with member counts |

```json
{"type":"login","user":"ali"}
{"type":"join","room":"general"}
{"type":"msg","room":"general","text":"hello everyone"}
{"type":"pm","to":"sara","text":"are you free?"}
{"type":"users","room":"general"}
{"type":"rooms"}
{"type":"leave","room":"general"}
```

### 2.2 Server -> client

| `type` | Fields | When |
|---|---|---|
| `login_ok` | `user` | login accepted |
| `event` | `event` = `join`/`leave`, `room`, `user` | someone (also you: that is your acknowledgement) entered/left a room |
| `msg` | `room`, `from`, `text`, `ts` (number, unix seconds), optional `hist`=`"1"` | chat message; `hist` marks replayed history |
| `pm` | `from`, `to`, `text`, `ts` | private message; also echoed to the sender |
| `users` | `room`, `users` = comma separated names | answer to `users` |
| `rooms` | `rooms` = `name:count,name:count` | answer to `rooms` |
| `error` | `code`, `text` | a command was refused |

The room name in server messages is the **canonical** spelling (the one used when the room was created); room and user names are matched case-insensitively.

On `join` the joiner first receives the room's history as `msg` messages with `"hist":"1"` (oldest first, at most 20), then the `join` event that all members get.

### 2.3 Error codes

| `code` | Meaning |
|---|---|
| `bad_request` | invalid JSON, unknown type, invalid name or blank/invalid text |
| `too_large` | a field is longer than its limit (e.g. text > 1000 bytes) |
| `not_logged_in` | command sent before `login` |
| `already_logged_in` | second `login` |
| `name_taken` | username in use (case-insensitive) |
| `user_not_found` | `pm` recipient is not online |
| `not_member` | you are not in that room (also for rooms that do not exist) |
| `already_member` | you are already in that room |
| `room_full` | room has 64 members |
| `limit` | server has 64 rooms, or you are already in 8 rooms |
| `rate_limited` | token bucket empty (see below) |
| `internal` | server-side failure (out of memory etc.) |

An `error` never closes the connection, except repeated `rate_limited` (close 1008).

### 2.4 Validation rules

| Field | Rule |
|---|---|
| username | 3-20 characters from `A-Z a-z 0-9 _` |
| room | 1-32 characters from `A-Z a-z 0-9 _` |
| text | 1-1000 bytes (UTF-8), not only whitespace, control characters other than `\n` and `\t` forbidden |
| whole WebSocket message | at most 8192 bytes |

### 2.5 Rate limiting (token bucket)

Each client has a bucket of **10 tokens**, refilled at **5 tokens/second**; every command costs one token. With an empty bucket the command is answered with `rate_limited` and not executed. After **20 consecutive** refused commands the server closes the connection with code 1008.

## 3. Example session

```
C: {"type":"login","user":"ali"}
S: {"type":"login_ok","user":"ali"}
C: {"type":"join","room":"general"}
S: {"type":"event","event":"join","room":"general","user":"ali"}
C: {"type":"msg","room":"general","text":"hi \"all\""}
S: {"type":"msg","room":"general","from":"ali","text":"hi \"all\"","ts":1797623661}
C: {"type":"pm","to":"nobody","text":"x"}
S: {"type":"error","code":"user_not_found","text":"No such user is online"}
```
