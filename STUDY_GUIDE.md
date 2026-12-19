# STUDY GUIDE - WebSocket Chat Server in C

How to use this guide: read sections 1-3 once (30 minutes), then walk through section 4 with the source files open next to it. Section 8 is a question bank with short model answers. Every code excerpt in this guide is copied automatically from the real source, so it always matches the files.

**The 60-second pitch.** "I wrote a chat server in C for Windows. Clients connect over TCP and upgrade to the WebSocket protocol; I implemented the RFC 6455 handshake (with my own SHA-1 and Base64) and the frame format by hand. Each client has its own thread. Clients join rooms, broadcast to a room, or message each other privately. Shared data is protected with critical sections and reference counting so a client can disconnect at any time without crashing a broadcast. I limit every size that comes from the network, I rate-limit with a token bucket, and I tested the server with unit tests, integration tests against a third-party WebSocket library, a load test, and sanitizers."

---

## 1. C for a C++ programmer

You know C++ syntax. This table translates the *habits*.

| In C++ you would write | In this C project | Where to see it |
|---|---|---|
| `class Client { ... };` with methods | `struct` + functions whose first parameter is the object: `client_send_text(client_t *c, ...)`. `c` plays the role of `this`. | `client.h` |
| constructor / destructor, RAII | explicit `client_create()` and `client_release()`. **Nothing cleans up automatically**: every acquire needs a matching release on *every* path. | `client.c` |
| `new` / `delete` | `calloc` / `malloc` / `free`. `calloc(1, sizeof *c)` also zero-fills (like value-initialisation). Always check for `NULL`. | `client_create`, `create_room` |
| `std::string` | fixed arrays `char name[21]` + `snprintf`. Strings end with `'\0'`. **Every copy is bounded** by the array size. | `config.h` limits, `client_t` |
| exceptions | return codes (`0` ok, `-1` error) and out-parameters (`int *out`) | `send_all`, `msg_parse` |
| references `T&` | pointers `T*` (can be `NULL`!) | everywhere |
| `std::mutex` + `lock_guard` | `EnterCriticalSection(&cs)` / `LeaveCriticalSection(&cs)`. **No automatic unlock**: every `return` between them must unlock first. | `room.c` |
| `std::atomic<int>` | `volatile LONG` + `InterlockedIncrement/Exchange/CompareExchange` | `client_retain` |
| `std::thread` | `CreateThread(..., thread_function, argument, ...)`; the function has the signature `DWORD WINAPI f(LPVOID)` | `client_start` |
| `std::vector` | fixed arrays with a separate `count` (`members[]`, `count`) | `room_t` |
| `private` members / namespaces | file-local `static` functions; public API prefixed by module (`room_join`, `ws_send_frame`) | all `.c` files |
| header-only classes | **header = declarations** (`.h`), **source = definitions** (`.c`); `#ifndef X_H` guards prevent double inclusion | `*.h` |
| overloads, templates | none; names carry the meaning (`client_send_text`, `client_send_close`) | |
| `enum class` | plain `enum` / `#define` constants (they are just ints) | `ws_event_t` |

Four C-specific rules that matter in this project:

1. **A pointer is just an address.** `const char *p` points at chars; nothing says how many. Lengths are always passed separately (`const void *data, size_t len`).
2. **`sizeof array` works only on real arrays**, not on pointers. `snprintf(buf, sizeof buf, ...)` is safe; `sizeof(pointer)` is 8.
3. **Arrays decay.** Passing `char name[21]` to a function passes a pointer; the size is lost, so the function takes a `cap` parameter (see `room_users(..., char *out, size_t cap)`).
4. **Undefined behaviour is silent.** Writing one byte past an array may "work" today and crash tomorrow. That is why we use bounded functions (`snprintf`, `memcpy` with checked sizes), check every network-supplied length *before* using it, and test under AddressSanitizer.

## 2. The life of one chat message

Follow this once end to end. Alice types `hello` in room `general`; Bob is in the same room.

| # | Where | What happens |
|---|---|---|
| 1 | GUI (Python) | builds `{"type":"msg","room":"general","text":"hello"}`, the WebSocket library wraps it in a **masked** text frame and writes it to TCP |
| 2 | Alice's client thread, `run_session` (`client.c`) | blocked in `ws_read_message` -> `recv_exact` -> Winsock `recv()` |
| 3 | `ws_read_message` (`websocket.c`) | reads 2 header bytes, validates (mask bit, RSV, opcode, length), reads the 4-byte mask and the payload, **unmasks** it, checks it is valid UTF-8; returns `WS_EV_TEXT` |
| 4 | `msg_handle` (`message.c`) | takes a token from Alice's bucket (`rl_allow`), parses the JSON (`msg_parse`), sees `type == "msg"`, validates room and text |
| 5 | `room_post` (`room.c`) | **locks the room table**, checks Alice is a member, stores the message in the history ring buffer, copies the member list and `client_retain`s each member, **unlocks** |
| 6 | `room_post` | builds the outgoing JSON once (`msg_build`, escaping the text) |
| 7 | `snap_send_release` | for Alice and Bob: `client_send_text` -> takes *that client's* `send_lock`, `ws_send_frame` (unmasked server frame) -> `send_all` -> Winsock `send()`; then `client_release` |
| 8 | Bob's GUI | its reader thread receives the frame, the Tkinter window displays it |

Things to notice: the room lock is **not** held while sending (step 7), Alice's own thread performs the sending to Bob (there is no central broadcast thread), and Bob's thread is not involved at all - it keeps sitting in `recv()`.

## 3. Winsock and Win32 functions used

| Function | What it does | Parameters worth knowing | Used in |
|---|---|---|---|
| `WSAStartup(MAKEWORD(2,2), &wsa)` | initialises the Winsock library; must be called before any socket function | requested version 2.2; `WSADATA` receives details; returns 0 on success | `net_init` |
| `WSACleanup()` | releases Winsock | - | `net_cleanup` |
| `socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)` | creates a socket | IPv4, stream (TCP), protocol TCP; returns `SOCKET` or `INVALID_SOCKET` | `net_listen` |
| `setsockopt(s, level, name, value, len)` | sets an option | `SO_RCVTIMEO` / `SO_SNDTIMEO` take a **DWORD in milliseconds** on Windows (a `struct timeval` on Linux); `SO_EXCLUSIVEADDRUSE` stops other programs from sharing our port; `TCP_NODELAY` disables Nagle | `net_listen`, `net_set_timeouts`, `net_set_nodelay` |
| `bind(s, addr, len)` | attaches the socket to a local address/port | `sockaddr_in` with `htons(port)` (host to **network byte order**, big-endian) | `net_listen` |
| `listen(s, SOMAXCONN)` | marks the socket as passive, with a queue of pending connections | backlog = system maximum | `net_listen` |
| `select(0, &readfds, NULL, NULL, &timeout)` | waits until a socket is readable or the timeout expires | first argument is ignored on Windows; we wait 500 ms so we can poll the stop flag | `server_run` |
| `accept(listener, &addr, &len)` | takes one pending connection and returns a **new** socket for it | `addr` receives the peer address | `accept_one` |
| `recv(s, buf, len, 0)` | reads *up to* len bytes; returns the count, `0` = peer closed, `SOCKET_ERROR` = error (`WSAETIMEDOUT` if `SO_RCVTIMEO` expired) | may return fewer than `len` -> `recv_exact` loops | `recv_exact`, `ws_handshake` |
| `send(s, buf, len, 0)` | writes *up to* len bytes; returns how many were accepted | may accept fewer -> `send_all` loops | `send_all` |
| `shutdown(s, SD_SEND / SD_BOTH)` | half-close or full close of the *connection* without releasing the handle; sends FIN | `SD_BOTH` wakes a thread blocked in `recv` | `disconnect`, `kill_locked` |
| `closesocket(s)` | releases the handle (this is `close` for sockets; Windows `CloseHandle` does not work) | - | `disconnect`, `client_release` |
| `getpeername` / `inet_ntop` / `inet_pton` | peer address <-> text | | `net_peer_ip`, `net_listen` |
| `WSAGetLastError()` | the error code of the last failed Winsock call **in this thread** | `FormatMessageA` turns it into text | `net_strerror` |
| `CreateThread(attr, stack, fn, arg, flags, &id)` | starts a thread running `fn(arg)` | we pass 256 KB stack; the returned handle is closed immediately (we never join; a counter tells us when threads finish) | `client_start` |
| `InitializeCriticalSection` / `Enter...` / `Leave...` / `Delete...` | a lightweight, **recursive**, same-process mutex | | `logger.c`, `client.c`, `room.c` |
| `InterlockedIncrement/Decrement/Exchange/CompareExchange` | atomic operations on a `LONG` | `CompareExchange(p, 0, 0)` is the idiom for an atomic *read* | `client.c`, `server.c` |
| `GetTickCount64`, `QueryPerformanceCounter` | milliseconds since boot (deadlines) / high-resolution clock (token bucket) | | `socket.c`, `ratelimit.c` |
| `SetConsoleCtrlHandler(handler, TRUE)` | registers the Ctrl+C handler; Windows runs it in a **new thread** | handler must return `TRUE` to say "handled" | `main.c` |

Server socket life: `socket -> setsockopt -> bind -> listen -> (select -> accept)* -> closesocket`. Client socket life: `(accept) -> recv/send ... -> shutdown -> closesocket`.

---

## 4. Module walkthrough

Order = bottom-up: first the modules with no dependencies, last the ones that tie everything together.

### 4.1 `platform.h` and `config.h`

* `platform.h` is the only file that includes Windows headers. **`winsock2.h` must come before `windows.h`**, otherwise `windows.h` drags in the old `winsock.h` and you get dozens of redefinition errors. `WIN32_LEAN_AND_MEAN` prevents that too; `_WIN32_WINNT 0x0601` selects the Windows 7+ API set (`GetTickCount64`, `inet_pton`).
* `config.h` holds every limit (`MAX_CLIENTS`, `TEXT_MAX`, `WS_MAX_MESSAGE`, timeouts, rate-limit numbers). Changing a number there changes the whole program; there are no "magic numbers" in the code.

### 4.2 `logger.c` - thread-safe logging

Purpose: timestamped lines on the console and optionally in a file, from many threads, without garbled lines.

* One `CRITICAL_SECTION g_lock` serialises output. The line is **fully formatted first** (outside the lock), then written with a single `fputs` inside the lock, so two threads can never interleave half-lines.
* `log_msg(level, fmt, ...)` is *variadic* (`...`): `va_start`, `vsnprintf(body, sizeof body, fmt, ap)`, `va_end`. `vsnprintf` truncates instead of overflowing.
* `sanitize()` replaces control characters (`\n`, `\r`, ...) with `?`: a user who sends `"x\nFAKE [ERROR] ..."` cannot forge extra log lines (there is a test for this: log injection).
* `LOG_I(...)` etc. are one-line macros that forward `__VA_ARGS__` to `log_msg`.

```c
void log_msg(log_level_t level, const char *fmt, ...)
{
    char body[1024];
    char line[1200];
    SYSTEMTIME t;
    va_list ap;

    if (!g_ready || level < g_min)
        return;

    va_start(ap, fmt);
    vsnprintf(body, sizeof body, fmt, ap);
    va_end(ap);
    sanitize(body);

    GetLocalTime(&t);
    snprintf(line, sizeof line, "%04d-%02d-%02d %02d:%02d:%02d.%03d [%s] (t%lu) %s\n",
             t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
             t.wMilliseconds, level_name(level),
             (unsigned long)GetCurrentThreadId(), body);

    EnterCriticalSection(&g_lock);
    fputs(line, stdout);
    fflush(stdout);
    if (g_file != NULL) {
        fputs(line, g_file);
        fflush(g_file);
    }
    LeaveCriticalSection(&g_lock);
}
```

### 4.3 `sha1.c` and `base64.c` - needed only for the handshake

**SHA-1** (FIPS 180-1) turns any input into 20 bytes. The context keeps the 5 state words, the total length, and a 64-byte buffer for a partial block.

* `sha1_update` copies input into the block buffer and calls `process_block` each time 64 bytes are complete - so it works with input of any size in any number of pieces (tested with one million `a` fed in odd chunk sizes).
* `process_block` loads 16 big-endian 32-bit words, expands them to 80, and runs 80 rounds of rotations/additions. `rol(x, n)` is a rotate-left.
* `sha1_final` appends the padding: one `0x80` byte, zeros until the length is 56 mod 64, then the message length in **bits** as a 64-bit big-endian number.

```c
static void process_block(uint32_t st[5], const uint8_t blk[64])
{
    uint32_t w[80];
    uint32_t a, b, c, d, e, f, k, tmp;
    int i;

    for (i = 0; i < 16; i++) {           /* big-endian load of 16 words */
        w[i] = ((uint32_t)blk[i * 4] << 24) | ((uint32_t)blk[i * 4 + 1] << 16) |
               ((uint32_t)blk[i * 4 + 2] << 8) | (uint32_t)blk[i * 4 + 3];
    }
    for (i = 16; i < 80; i++)            /* message schedule expansion  */
        w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

    a = st[0]; b = st[1]; c = st[2]; d = st[3]; e = st[4];

    for (i = 0; i < 80; i++) {
        if (i < 20)      { f = (b & c) | (~b & d);           k = 0x5A827999u; }
        else if (i < 40) { f = b ^ c ^ d;                    k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d);  k = 0x8F1BBCDCu; }
        else             { f = b ^ c ^ d;                    k = 0xCA62C1D6u; }

        tmp = rol(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rol(b, 30);
        b = a;
        a = tmp;
    }

    st[0] += a; st[1] += b; st[2] += c; st[3] += d; st[4] += e;
}
```

**Base64** turns every 3 bytes (24 bits) into 4 characters of 6 bits each; leftovers are padded with `=`. A 20-byte SHA-1 digest becomes 28 characters. The function checks the output buffer size first (`BASE64_ENCODED_SIZE`) and returns -1 if it does not fit.

```c
int base64_encode(const uint8_t *in, size_t len, char *out, size_t out_size)
{
    size_t i = 0;
    size_t o = 0;

    if (out_size < BASE64_ENCODED_SIZE(len))
        return -1;

    /* Every 3 input bytes (24 bits) become 4 output characters (6 bits each). */
    while (i + 3 <= len) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | in[i + 2];
        out[o++] = ALPHABET[(v >> 18) & 63];
        out[o++] = ALPHABET[(v >> 12) & 63];
        out[o++] = ALPHABET[(v >> 6) & 63];
        out[o++] = ALPHABET[v & 63];
        i += 3;
    }

    /* 1 or 2 leftover bytes are padded with '='. */
    if (len - i == 1) {
        uint32_t v = (uint32_t)in[i] << 16;
        out[o++] = ALPHABET[(v >> 18) & 63];
        out[o++] = ALPHABET[(v >> 12) & 63];
        out[o++] = '=';
        out[o++] = '=';
    } else if (len - i == 2) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8);
        out[o++] = ALPHABET[(v >> 18) & 63];
        out[o++] = ALPHABET[(v >> 12) & 63];
        out[o++] = ALPHABET[(v >> 6) & 63];
        out[o++] = '=';
    }

    out[o] = '\0';
    return (int)o;
}
```

Why implement SHA-1 ourselves? The handshake needs it and the brief asks for C without external libraries; it also keeps the Windows build free of OpenSSL. SHA-1 is *cryptographically broken* for collision resistance, but here it is only part of a fixed protocol to prove that the server understood the WebSocket handshake - not a security mechanism.

### 4.4 `socket.c` - why TCP needs loops

TCP is a **byte stream**, not a sequence of messages. A single `send(1000 bytes)` may be received as 300 + 700 bytes; a single `recv` may return half a frame, or the end of one frame and the start of the next. Two helpers hide this:

```c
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
```

`send_all` keeps calling `send` and advances the pointer `p` by the number of bytes accepted until nothing is left.

```c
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
```

`recv_exact` collects exactly `len` bytes. Return values: `NET_OK`; `NET_CLOSED` (peer closed - also if it happens mid-way); `NET_ERROR`; and `NET_IDLE`: the 1-second receive timeout fired **before the first byte** arrived. The client thread uses `NET_IDLE` as a heartbeat tick (to send pings and notice shutdown). If the timeout fires *after* some bytes arrived, the peer is allowed to stall for `STALL_TIMEOUT_MS` (10 s) in the middle of a frame, then it is cut off: a slow-loris defence.

`net_listen` performs the server-socket sequence `socket -> SO_EXCLUSIVEADDRUSE -> bind -> listen`, closing the socket on every error path (no handle leak), with `net_strerror` turning `WSAGetLastError()` into readable text.

### 4.5 `websocket.c` - the protocol

#### a) Handshake

1. `read_http_head` reads the HTTP request **one byte at a time** until `\r\n\r\n`, with a 4 KB size limit and a 5 s overall deadline. One byte at a time is slow but correct: it can never swallow bytes that belong to the first WebSocket frame, and the handshake happens once per connection.
2. `ws_handshake` then validates method, HTTP version, `Upgrade`, `Connection` (token list, case-insensitive), `Sec-WebSocket-Version: 13` (else `426` and the supported version), and the key (exactly 24 Base64 chars).
3. `ws_make_accept_key` concatenates key + the fixed GUID, SHA-1, Base64 -> `Sec-WebSocket-Accept`, and the `101 Switching Protocols` response is sent.

```c
int ws_make_accept_key(const char *client_key, char *out, size_t out_size)
{
    char joined[128];
    uint8_t digest[SHA1_DIGEST_SIZE];
    int n = snprintf(joined, sizeof joined, "%s%s", client_key, WS_GUID);

    if (n < 0 || (size_t)n >= sizeof joined)
        return -1;
    sha1(joined, (size_t)n, digest);
    return base64_encode(digest, sizeof digest, out, out_size) < 0 ? -1 : 0;
}
```

#### b) Frame layout (client -> server)

```
byte 0:  FIN(1) RSV1-3(3) opcode(4)       byte 1:  MASK(1) length(7)
[16-bit or 64-bit length if length7 is 126 / 127]
[4-byte masking key]      <- present because client frames are always masked
[payload, each byte XOR key[i % 4]]
```

*Opcodes*: 0 continuation, 1 text, 2 binary, 8 close, 9 ping, 10 pong. *Masking* means the browser XORs the payload with a random key so that a malicious script cannot craft bytes that look like HTTP to a caching proxy (cache poisoning, RFC 6455 section 10.3). The server must reject unmasked client frames; its own frames are not masked.

#### c) Reading: `ws_read_message`

It is a loop that returns one *event*. State that must survive between calls (a message split in several frames, a ping in the middle of it) lives in `ws_reader_t`, owned by the client.

```c
ws_event_t ws_read_message(SOCKET s, ws_reader_t *r)
{
    for (;;) {
        uint8_t h[2], mask[4];
        int fin, opcode, is_control, st;
        unsigned len7;
        uint64_t len;
        uint8_t *dst;
        size_t i;

        st = recv_exact(s, h, 2, 1);             /* idle allowed: first byte */
        if (st == NET_IDLE)
            return WS_EV_IDLE;
        if (st != NET_OK)
            return WS_EV_DISCONNECT;

        fin = (h[0] & 0x80) != 0;
        opcode = h[0] & 0x0F;
        len7 = h[1] & 0x7F;
        is_control = (opcode & 0x08) != 0;

        if (h[0] & 0x70)                          /* RSV bits: no extensions negotiated */
            return protocol_error(r, WS_CLOSE_PROTOCOL);
        if (!(h[1] & 0x80))                       /* client frames MUST be masked */
            return protocol_error(r, WS_CLOSE_PROTOCOL);
        if (!is_valid_opcode(opcode))
            return protocol_error(r, WS_CLOSE_PROTOCOL);
        if (is_control && (!fin || len7 > 125))   /* control frames: no fragments, <=125 */
            return protocol_error(r, WS_CLOSE_PROTOCOL);

        st = read_length(s, len7, &len);
        if (st == 1) return WS_EV_DISCONNECT;
        if (st == 2) return protocol_error(r, WS_CLOSE_PROTOCOL);

        if (!is_control) {
            if (opcode == WS_OP_CONT && !r->in_fragment)
                return protocol_error(r, WS_CLOSE_PROTOCOL);
            if (opcode != WS_OP_CONT && r->in_fragment)
                return protocol_error(r, WS_CLOSE_PROTOCOL);
            {
                size_t already = (opcode == WS_OP_CONT) ? r->len : 0;
                /* Check BEFORE reading the payload: we never buffer more
                 * than WS_MAX_MESSAGE bytes, whatever the peer announces. */
                if (len > WS_MAX_MESSAGE || already + (size_t)len > WS_MAX_MESSAGE)
                    return protocol_error(r, WS_CLOSE_TOO_BIG);
            }
        }

        if (recv_exact(s, mask, 4, 0) != NET_OK)
            return WS_EV_DISCONNECT;

        if (is_control) {
            dst = r->ctrl;
            r->ctrl_len = (size_t)len;
        } else {
            if (opcode != WS_OP_CONT) {
                r->len = 0;                       /* a new message starts */
                r->frag_opcode = opcode;
            }
            dst = r->data + r->len;
        }

        if (recv_exact(s, dst, (size_t)len, 0) != NET_OK)
            return WS_EV_DISCONNECT;
        for (i = 0; i < (size_t)len; i++)         /* unmask: XOR with rotating key */
            dst[i] ^= mask[i & 3];

        if (is_control)
            return finish_control(r, opcode);

        r->len += (size_t)len;
        if (!fin) {                               /* more fragments to come */
            r->in_fragment = 1;
            continue;
        }
        r->in_fragment = 0;
        r->data[r->len] = '\0';                   /* convenient for text handling */
        if (r->frag_opcode == WS_OP_BINARY)
            return WS_EV_BINARY;
        if (!utf8_is_valid(r->data, r->len))
            return protocol_error(r, WS_CLOSE_BAD_PAYLOAD);
        return WS_EV_TEXT;
    }
}
```

Walk through it:

* `recv_exact(s, h, 2, 1)` - the only place where idle is allowed (`allow_idle = 1`).
* Checks right after the 2 header bytes: RSV bits must be 0, MASK must be 1, opcode must be valid, control frames must have FIN and length <= 125. Any violation returns `WS_EV_PROTOCOL_ERROR` with the close code to answer (1002).
* `read_length` decodes 7/16/64-bit lengths and rejects non-minimal encodings and a set top bit.
* **Size check before reading the payload**: `len > WS_MAX_MESSAGE` or `already + len > WS_MAX_MESSAGE` -> 1009. A client announcing a 1 GB frame costs us nothing, because we never allocate or read it.
* Destination pointer: control payloads go to `r->ctrl`, data payloads are appended at `r->data + r->len` - so continuation frames build the message in place.
* `dst[i] ^= mask[i & 3]` unmasks. `i & 3` is `i % 4`.
* Not-final fragments set `in_fragment` and `continue` the loop; control frames in between are returned immediately without disturbing the half-built message.
* A finished text message is NUL-terminated (the buffer is one byte larger than the limit for exactly this), checked for valid UTF-8 (1007 if not), and returned.

#### d) Writing

```c
int ws_send_frame(SOCKET s, int opcode, const void *payload, size_t len)
{
    uint8_t buf[10 + OUT_MAX];
    size_t hlen;

    if (len > OUT_MAX)
        return -1;
    hlen = ws_build_header(buf, opcode, len);
    if (len > 0)
        memcpy(buf + hlen, payload, len);
    /* header + payload in ONE send() so frames are never interleaved
     * (callers also hold the per-client send lock). */
    return send_all(s, buf, hlen + len);
}
```

The header and the payload are copied into one buffer and sent with a single `send_all`, so an outgoing frame is one contiguous write. Frames over `OUT_MAX` are refused (-1) instead of overflowing the stack buffer. `ws_build_header` chooses the 7/16/64-bit length form.

`utf8_is_valid` rejects overlong encodings, surrogates, values above U+10FFFF and truncated sequences. Why validate? The RFC demands it for text frames, and everything downstream (JSON, the log, other clients' GUIs) can then assume valid UTF-8.

### 4.6 `ratelimit.c` - token bucket (bonus)

*Idea*: a bucket holds up to `capacity` tokens; time refills it at `refill_per_sec`; each message costs one token; no token = rejected. This allows short bursts but caps the long-run rate - which is how a human behaves (bursty) and a flooder does not.

```c
int rl_allow(rate_limiter_t *rl, double now)
{
    double elapsed = now - rl->last;

    if (elapsed > 0.0) {
        rl->tokens += elapsed * rl->refill_per_sec;   /* refill */
        if (rl->tokens > rl->capacity)
            rl->tokens = rl->capacity;                /* never above capacity */
        rl->last = now;
    }
    if (rl->tokens >= 1.0) {
        rl->tokens -= 1.0;
        return 1;
    }
    return 0;
}
```

Worked example (capacity 10, refill 5/s): a new client has 10 tokens. It sends 10 messages instantly (all allowed, bucket 0), the 11th is rejected; after 0.2 s one token is back; sustained, it can send 5 per second. The time is a **parameter** (`now`), not read inside the function, so the unit test can feed exact timestamps. It differs from a *fixed window counter* (which allows 2x bursts at window edges) and from a *leaky bucket* (which smooths output instead of allowing bursts). Twenty rejected messages in a row -> the client is disconnected with 1008.

### 4.7 `client.c` and `client.h` - the heart of thread safety

```c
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
```

Key fields: `sock` (set to `INVALID_SOCKET` after closing - guarded by `send_lock`), `refs` (reference count), `dead` (stop request), `closing` (a close frame was sent), `send_lock`, `reader` (8 KB frame buffer, used only by the client's own thread), `limiter`.

**Reference counting - how use-after-free is prevented.**

```c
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
```

```c
void client_release(client_t *c)
{
    if (InterlockedDecrement(&c->refs) == 0) {        /* we were the last holder */
        if (c->sock != INVALID_SOCKET)
            closesocket(c->sock);
        DeleteCriticalSection(&c->send_lock);
        free(c);
    }
}
```

Rules: whoever stores a pointer for later use must `client_retain` it, and `client_release` when done. The count starts at 1 (creator), the registry holds one, the client's thread holds one. `free(c)` runs only when the count reaches 0 - so if a broadcaster is in the middle of sending to a client that just disconnected, the memory stays valid until the broadcaster releases its reference.

**Serialised, safe sending.**

```c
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
```

* The whole frame is written while holding `send_lock`, so frames from two different threads can never be interleaved on one socket.
* `c->sock != INVALID_SOCKET` is checked under the same lock that `disconnect` uses when it closes the socket, so nobody ever writes to a closed handle (whose number Windows may already have given to a *different* socket).
* After a close frame no other frame may follow (`closing`).
* If a write fails - even partially - the byte stream is corrupt, so the client is killed (`kill_locked`: sets `dead` and `shutdown(SD_BOTH)`, which wakes the thread blocked in `recv`).

**Unique usernames.**

```c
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
```

"Is the name free?" and "set my name" happen inside **one** critical-section hold. Two simultaneous logins of `ali` cannot both succeed (test: 12 threads race for one name, exactly one wins).

**The client's thread.**

```c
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
```

A `switch` over the events from `ws_read_message`. `WS_EV_IDLE` counts seconds of silence: ping at 30, drop at 45. Any received frame resets the counter. Pings are answered with the same payload; a close frame is echoed; a protocol error is answered with its close code and the loop ends.

**Disconnect - the order matters.**

```c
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
```

1. `room_leave_all` - other members are told, and no room still points at this client.
2. `registry_remove` - the username is free, `client_find` cannot return it any more.
3. `shutdown(SD_SEND)` sends our FIN after any pending data (including the close frame).
4. If we sent a close frame: `drain_socket` reads and discards incoming data for at most 2 s. Closing a socket that still has *unread* incoming bytes makes Windows send a TCP **reset**, which can destroy the close frame before the peer reads it (found by the test suite).
5. `closesocket`, and `sock = INVALID_SOCKET` under `send_lock`.

```c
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
```

`InterlockedDecrement(&g_active_threads)` is the thread's **last** action and touches no client memory; `clients_wait_all` polls that counter during shutdown instead of joining thread handles.

### 4.8 `room.c` - rooms, broadcast, history

```c
typedef struct {
    char         name[ROOM_MAX + 1];
    client_t    *members[MAX_ROOM_MEMBERS];
    int          count;
    hist_entry_t history[HISTORY_SIZE];   /* ring buffer                       */
    int          hist_next;               /* slot the next entry is written to */
    int          hist_count;              /* how many slots are filled         */
} room_t;
```

Rooms are heap-allocated (`calloc`) on first join and `free`d when the last member leaves, which frees the history with them. A room stores raw client pointers **without** a reference. This is safe because of one invariant: a client's thread calls `room_leave_all` *before* releasing its own reference, so a pointer inside a room always refers to a live client.

**Snapshot then send.**

```c
static void snap_take(const room_t *r, snapshot_t *s)
{
    int i;
    s->n = 0;
    for (i = 0; i < r->count; i++)
        s->list[s->n++] = client_retain(r->members[i]);
}
```

```c
static void snap_send_release(snapshot_t *s, const char *json, size_t len)
{
    int i;
    for (i = 0; i < s->n; i++) {
        client_send_text(s->list[i], json, len);   /* failure kills that client only */
        client_release(s->list[i]);
    }
    s->n = 0;
}
```

```c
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
```

Under the room lock `room_post` checks membership, appends to the history and **retains** each member into a local array; it unlocks, builds the JSON, sends to each member (each takes only its own `send_lock`) and releases. Consequence: a slow recipient delays only the sender's thread, never other rooms and never `join`/`leave`. Because history append and snapshot happen in the same lock hold, a client that joins at the same moment receives each message exactly once - either as history or live, never both and never neither.

**History = ring buffer of the last 20 messages.**

```c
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
```

`hist_next` is where the next entry goes and wraps with `% HISTORY_SIZE`; `hist_count` saturates at 20. Oldest entry = `(hist_next - hist_count + HISTORY_SIZE) % HISTORY_SIZE` (see `history_copy`, which copies the entries in chronological order into a temporary `malloc`ed array so they can be sent after unlocking, then `free`d).

`room_leave_all` loops "find a room containing me, remove me, snapshot the others, unlock, announce" until none is left, so it never holds the lock while sending and deletes rooms that become empty.

### 4.9 `message.c` - protocol, validation, commands

**Parser.** A hand-written recursive-descent parser for exactly one shape: an object whose values are strings. A cursor (`p`, `end`) never reads past `end`. `parse_string` decodes escapes and unicode (`\u00e9`, surrogate pairs -> 4-byte UTF-8), rejects raw control characters and `\u0000`, and **never writes beyond the destination capacity** - it sets an overflow flag instead (reported as `too_large`).

```c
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
```

Why not a JSON library? A general parser (nesting, numbers, arrays) is far larger and has far more ways to be wrong; this one is ~100 lines, and every input it rejects is rejected on purpose (tested with 25+ malformed inputs).

**Builder.** `msg_build` writes into a caller buffer through a tiny bounded string builder (`sb_t`): every `sb_put` checks `len + n + 1 <= cap` and sets `bad` on overflow, so output can never overrun; `sb_json_string` escapes `"`, `\`, `\n`, `\r`, `\t` and other control characters as `\u00XX`. Round trip is tested: whatever we build, our parser reads back identically.

**Dispatcher.**

```c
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
```

Order of checks: rate limit -> parse -> `login` -> must be logged in -> command. Invalid input never terminates the connection (except flooding) and never touches shared state.

### 4.10 `server.c` and `main.c`

```c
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
```

The accept loop checks the client cap *before* creating anything (`503` if full), disables Nagle (`TCP_NODELAY`), creates the client and starts its thread. Note that it drops its own reference afterwards: the registry and the thread hold the others.

```c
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
```

`select()` with a 500 ms timeout makes the loop **pollable**: `server_request_stop()` (called from the Ctrl+C handler thread or the console thread) only clears an atomic flag; the accept thread notices within half a second and performs the ordered shutdown (close listener -> close frame 1001 to all -> wait up to 5 s for threads -> free rooms/registry). This avoids the classic trap of closing a socket in one thread while another is blocked on it.

`main.c`: option parsing (`-p -b -l -v`), `logger_init`, `net_init`, `SetConsoleCtrlHandler`, the console thread (`quit`, `clients`, `rooms`), `server_run`, then cleanup in reverse order of initialisation.

---

## 5. Memory management

Almost everything is a fixed-size buffer on the stack or inside a struct; heap memory is used in only four places, each with one clear owner:

| Allocation | Allocated in | Freed in | Owner / rule |
|---|---|---|---|
| `client_t` (`calloc`) | `client_create` | `client_release` when `refs` reaches 0 | reference counted: creator, registry, thread, and every in-flight broadcast |
| `room_t` (`calloc`) | `create_room` | `delete_room_if_empty`, or `rooms_cleanup` at exit | the room table; freed when the last member leaves |
| history copy (`malloc`) | `history_copy` | `room_join`, right after sending it | one function, no sharing |
| (nothing else) | | | frame buffer (8 KB), JSON buffers, snapshots are stack/struct arrays |

**Every network-controlled length is checked before it is used:**

| Input from the network | Check | Where |
|---|---|---|
| HTTP head size | stops at `WS_MAX_HEAD` (4 KB) | `read_http_head` |
| frame payload length (7/16/64-bit) | `> WS_MAX_MESSAGE` -> close 1009 *before* reading; also total over fragments | `ws_read_message` |
| control frame length | `<= 125` | `ws_read_message` |
| JSON string longer than its field | overflow flag, never written -> `too_large` | `parse_string` |
| username / room / text | length and character set validated | `valid_*` |
| outgoing JSON | bounded builder returns -1 instead of overflowing | `msg_build` |
| outgoing frame | `len > OUT_MAX` refused | `ws_send_frame` |
| Base64 output | size checked first | `base64_encode` |

Habits that avoid overflows: `snprintf` instead of `strcpy`/`sprintf`; `sizeof buffer` instead of a repeated constant; `memcpy` only after the size check; arrays sized from `config.h` constants; return values of `calloc`/`malloc`/`CreateThread` checked. Evidence: the unit and integration tests, including hostile inputs, ran clean under **AddressSanitizer** (detects overflows, use-after-free, leaks) and **UBSan**.

Leaks: the shutdown path frees rooms and the registry; clients are freed by reference counting; a test opens and closes 40 connections and verifies no rooms are left behind.

## 6. Concurrency

### Threads

| Thread | Count | Job |
|---|---|---|
| main | 1 | `select` + `accept`, shutdown |
| client | up to 64 | read frames, run commands, send to others |
| console | 1 | `quit` / `clients` / `rooms` |
| Ctrl+C handler | created by Windows on demand | calls `server_request_stop` |

### Shared data and its protection

| Data | Protection |
|---|---|
| client table, `name`, `logged_in` | registry lock |
| room table, membership, history | room lock (never held while sending) |
| bytes written to one socket, `sock` handle value | that client's `send_lock` |
| `refs`, `dead`, `closing`, `g_running`, `g_active_threads` | Interlocked operations (reads via `InterlockedCompareExchange(p, 0, 0)`) |
| logger output | logger lock |
| `reader`, `limiter` | only the owning client thread |

### Race scenarios and how each is prevented

| Scenario | What could go wrong | Prevention |
|---|---|---|
| Client disconnects while another thread broadcasts to it | send on freed memory / closed socket | snapshot holds a **reference**; socket closed and invalidated under `send_lock`; `send_locked` checks it |
| Two threads write to one client at once | bytes of two frames interleave, stream corrupt | one `send_lock` hold per frame |
| Two clients log in with the same name | both succeed | check + set under one registry lock hold |
| Two clients join a new room at once | two rooms with one name | `find_room` + `create_room` inside the room lock |
| A message is posted while someone joins | duplicate or lost message | history append + snapshot in one lock hold; join adds member + copies history in one hold |
| Broadcaster fails to write to a stuck client | blocks everyone | `SO_SNDTIMEO` 5 s, then `kill_locked`; the room lock is not held |
| Shutdown while clients are active | use of freed structures | stop flag -> close frames -> every thread exits -> counter reaches 0 -> only then free rooms/registry |
| Ctrl+C while blocked in `accept` | closing a socket under a blocked thread | `select` with timeout, flag polled |

### Deadlock freedom

Locks are never nested in a cycle. The only nesting that exists: registry lock or room lock -> logger lock (a few `LOG_I` calls inside the room lock). The logger lock is a **leaf**: the logger never calls anything that takes another lock, so no cycle is possible. Everything else takes a single lock at a time. The documented order, if nesting were ever added: registry -> room -> send -> logger.

*Data race vs race condition*: a **data race** is unsynchronised access to the same memory where one access is a write (undefined behaviour); a **race condition** is a logic bug that depends on timing even if every access is synchronised (e.g. check-then-act on the username). ThreadSanitizer finds data races; our single-lock check+set patterns avoid the logic races. `volatile` does **not** make an operation atomic or ordered; it only stops the compiler from caching a value. That is why Interlocked functions are used.

## 7. Algorithms in one page

| Algorithm | Where | Core idea |
|---|---|---|
| SHA-1 | `sha1.c` | 512-bit blocks, 80 rounds, rotate/add; padding with length |
| Base64 | `base64.c` | 3 bytes -> 4 characters of 6 bits, `=` padding |
| WebSocket accept key | `ws_make_accept_key` | `Base64(SHA1(key + GUID))` |
| Unmasking | `ws_read_message` | `payload[i] ^= key[i % 4]` (XOR is its own inverse) |
| Frame length | `read_length` | 0-125 inline, 126 -> 16-bit, 127 -> 64-bit, shortest form only |
| UTF-8 validation | `utf8_is_valid` | lead byte tells length; continuation bytes `10xxxxxx`; reject overlong/surrogates/>10FFFF |
| Token bucket | `ratelimit.c` | refill = elapsed x rate, capped; cost 1 per message |
| Ring buffer | `history_push` | write index wraps with modulo; count saturates |
| Reference counting | `client_retain/release` | free at zero, atomic updates |

## 8. Professor question bank (with short model answers)

**WebSocket**

1. *Why WebSocket and not raw TCP?* TCP is a byte stream without message boundaries. WebSocket adds framing, a standard handshake, ping/pong and close semantics, and browsers/libraries can connect without custom code.
2. *Explain the handshake.* The client sends an HTTP GET with `Upgrade: websocket` and a random `Sec-WebSocket-Key`. The server answers `101` with `Sec-WebSocket-Accept = Base64(SHA-1(key + fixed GUID))`. That proves the server understood WebSocket and is not a confused HTTP server. After the 101 both sides speak frames.
3. *Why must client frames be masked?* To stop a malicious page from making the browser send bytes that a transparent proxy could mistake for HTTP and cache (cache poisoning). Servers reject unmasked client frames with 1002; server frames are not masked.
4. *How is the payload length encoded?* 7 bits inline for 0-125; 126 means a 16-bit length follows; 127 means a 64-bit length follows. We require the shortest form and reject a set top bit.
5. *What is fragmentation?* One message split over several frames: first frame has the real opcode and FIN=0, then continuation frames (opcode 0), the last with FIN=1. Control frames may be interleaved. We keep the partial message in `ws_reader_t` and cap the total at 8 KB.
6. *What do ping, pong and close do?* Ping must be answered with a pong carrying the same payload (liveness). Close starts a closing handshake with a status code; the receiver echoes it, then TCP is closed.
7. *Which close codes do you use?* 1000 normal, 1001 server going away, 1002 protocol error, 1003 unsupported data (binary), 1007 invalid UTF-8, 1008 policy (flooding), 1009 too big.
8. *What if a client announces a 1 GB frame?* We compare the announced length with the 8 KB limit before reading any payload and close with 1009; nothing is allocated.
9. *Why read the handshake byte by byte?* So we never read beyond `\r\n\r\n` into the first WebSocket frame. It happens once per connection, with a size and time limit.
10. *Is SHA-1 a problem here?* Not for security: the protocol fixes SHA-1 and uses it only to bind the response to the request.
11. *Why validate UTF-8?* The RFC requires it for text frames; it protects the parser, the log and other clients.
12. *Do you support `wss://` / extensions / subprotocols?* No. TLS could be added with a terminating proxy (nginx, stunnel) or SChannel; extensions such as permessage-deflate are not negotiated, so RSV bits must be 0.

**Sockets and TCP**

13. *Why `send_all` and `recv_exact`?* `send` and `recv` may transfer fewer bytes than requested; TCP has no message boundaries. The loops guarantee whole frames.
14. *What does `WSAStartup` do?* Initialises Winsock (here version 2.2); every socket call fails without it; `WSACleanup` pairs with it.
15. *`shutdown` vs `closesocket`?* `shutdown` ends one or both directions of the connection (sends FIN) but keeps the handle; `closesocket` releases the handle. We `shutdown(SD_SEND)` to flush the close frame, then drain, then `closesocket`.
16. *What is `htons` for?* Network byte order is big-endian; x86 is little-endian, so the port number must be converted.
17. *Why `select` before `accept`?* To wake up regularly and check the stop flag without closing the listening socket from another thread.
18. *What is `TCP_NODELAY`?* It disables Nagle's algorithm (which delays small packets to merge them). Chat frames are small and latency matters.
19. *What if a client never reads its messages?* The kernel send buffer fills; `send` blocks; after 5 s (`SO_SNDTIMEO`) it fails and the client is killed, so one stuck client cannot freeze others for long.
20. *Why did you drain after sending a close frame?* Closing a socket with unread incoming data causes a TCP reset, which can discard the close frame we just sent. Draining (max 2 s) lets the peer read it.

**Threads and memory**

21. *Why thread per client?* Simple, easy to reason about and to explain; blocking I/O code is linear. It costs memory per thread, so the number is capped at 64. For thousands of clients I would use I/O completion ports or an event loop.
22. *Critical section vs mutex?* Both give mutual exclusion. A `CRITICAL_SECTION` works only inside one process and is cheaper (user-mode spinning, kernel only on contention); a named `HANDLE` mutex can be shared across processes.
23. *How do you avoid use-after-free when a client disconnects during a broadcast?* Reference counting: the broadcaster retains every recipient while still holding the room lock, then sends outside it; the memory is freed only when the last reference is released. The socket handle is invalidated under the client's send lock.
24. *Why don't you hold the room lock while sending?* A slow or dead socket would block every room operation. We copy a snapshot of the members first.
25. *Why does a room hold client pointers without references?* Invariant: a client's thread removes it from all rooms before releasing its own reference, so the pointer cannot dangle.
26. *How do you prevent two users with the same name?* Check and assignment happen in one registry-lock hold; there is a test with 12 simultaneous logins.
27. *How can two threads write to the same socket safely?* They cannot without help; each frame is written under that client's `send_lock`.
28. *What does `calloc` do differently from `malloc`?* It zero-initialises (and multiplies count x size with overflow checking). That makes pointers `NULL` and counters 0 in a new struct.
29. *Where could a buffer overflow happen and how did you prevent it?* Anywhere a network length is used: frame length (checked first), JSON strings (bounded copy), output JSON (bounded builder), HTTP head (size limit). See section 5.
30. *Why is `volatile` not enough for `dead`?* It does not make read-modify-write atomic and gives no ordering guarantees between threads; Interlocked operations do.

**Design and algorithms**

31. *Why JSON with string values only?* It keeps the parser tiny and strict, easy to verify, and enough for this protocol. Numbers we send (timestamps) are only parsed by clients.
32. *How does the token bucket work and why it, not a fixed window?* Tokens refill continuously up to a capacity; each message consumes one. Fixed windows allow double bursts at the boundary; the bucket bounds both burst and long-run rate.
33. *How does the history ring buffer work?* An array of 20 entries, a write index that wraps with modulo and a count that saturates; the oldest entry is at `(next - count + 20) % 20`.
34. *How does graceful shutdown work?* Atomic stop flag -> accept loop ends -> close frame 1001 to every client -> each thread exits and decrements a counter -> main waits for zero (max 5 s) -> free everything. Exit code 0.
35. *How do you detect dead connections?* `recv` timeouts give a 1 s tick; after 30 s idle we send a ping, after 45 s we drop. TCP resets and closes are detected immediately by `recv`.
36. *What happens when the server is full?* The 65th connection gets `HTTP 503` and is closed before any client structure is created.
37. *How do you stop log forging?* Control characters in log text are replaced by `?`.

**Testing**

38. *How did you test concurrency?* 30 threads sending at once with exact delivery accounting; 12 simultaneous logins; join/leave churn; load test with 64 clients; and ThreadSanitizer, which found real (benign-looking) data races that were fixed.
39. *How do you know the WebSocket implementation is standard-compliant?* RFC test vectors in unit tests, and the integration tests use the third-party `websocket-client` library as the client.
40. *What bugs did testing find?* (a) close frame lost to a TCP reset when unread data was left in the socket - fixed with a time-bounded drain; (b) non-atomic reads of cross-thread flags - fixed; (c) the GUI ignored history arriving before the join event - fixed.

## 9. Known limitations (say these before they ask)

* **No TLS / `wss://`** and **no authentication**: usernames are not passwords; anyone who can reach the port can chat. Origin headers are not checked.
* **Thread per client** limits scaling (64 clients by design); IOCP would scale to thousands.
* **IPv4 only**, Windows only (Winsock2/Win32 API); the Linux shim exists only for testing.
* **Messages are not persisted** (history is in memory, last 20 per room); restarting the server clears everything.
* **Broadcast is sequential**: one stuck recipient can delay the sender's thread for up to 5 s before it is dropped.
* No WebSocket extensions (compression) or sub-protocols; text frames only.
* The Windows build was cross-compiled and the tests were executed on a POSIX build of the same sources (see `docs/TESTING.md`); run the README test commands on your Windows PC before the demo.

## 10. Ideas if the professor asks "what would you add?"

TLS via SChannel or a reverse proxy; I/O completion ports; persistent history in SQLite; per-room moderators and kicks; message acknowledgements and read receipts; password-protected rooms; metrics endpoint (clients, messages/s); IPv6 with `getaddrinfo`.

