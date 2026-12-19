# Architecture

## 1. Modules

![Architecture](diagrams/architecture.png)

Each layer calls only the layer below it: `websocket.c` knows nothing about rooms or JSON, `room.c` knows nothing about frames, and `socket.c` knows nothing about WebSocket. Every module can be explained (and unit-tested) on its own.

| Module | Responsibility |
|---|---|
| `main.c` | command line, logger, Winsock start-up, Ctrl+C handler, console commands |
| `server.c` | listening socket, accept loop (`select` + `accept`), capacity check, ordered shutdown |
| `socket.c` | `WSAStartup`, listen socket, timeouts, **`send_all`** and **`recv_exact`** loops, error text |
| `websocket.c` | HTTP upgrade, frame reader (state machine across fragments), frame writer, UTF-8 check |
| `client.c` | `client_t`, registry, reference counting, serialised sending, per-client thread, disconnect |
| `room.c` | room table, membership, broadcast via snapshots, history ring buffer |
| `message.c` | strict JSON parser, JSON builder, validation, command dispatcher, rate-limit check |
| `ratelimit.c` | token bucket (pure function of time, unit-testable) |
| `logger.c` | thread-safe timestamped logging, control characters neutralised |
| `sha1.c`, `base64.c` | needed for `Sec-WebSocket-Accept`, no external library |
| `config.h` | every limit in one place |
| `platform.h` | the only place Windows headers are included (correct order) |

## 2. Handshake

![Handshake](diagrams/handshake.png)

## 3. Threads

![Threads](diagrams/threads.png)

* **Main thread**: `select()` with a 500 ms timeout on the listening socket, so a stop request is noticed within half a second, then `accept()`. A new client gets a `client_t` and its own thread.
* **Client thread**: blocking `recv` with a 1 s timeout (so it can send heartbeats, notice shutdown) -> `ws_read_message` -> `msg_handle`.
* **Console thread**: reads `quit` / `clients` / `rooms` from stdin. Windows additionally runs the Ctrl+C handler in its own thread.

Thread per client is simple to reason about and to explain. It is bounded by `MAX_CLIENTS = 64`, so thread count and memory (256 KB stack reserved per thread) stay small. Its weakness - cost grows with the number of clients - is why the limit exists; for thousands of clients an I/O completion port design would be needed (see limitations in the study guide).

## 4. Shared data and locks

| Data | Protected by | Notes |
|---|---|---|
| client table, `name`, `logged_in` | **registry lock** (`g_reg_lock`) | login checks "name free" and sets the name in one critical section, so two simultaneous logins of one name cannot both win |
| room table, membership, history | **room lock** (`g_lock` in `room.c`) | never held while sending |
| bytes written to one client's socket | that client's **`send_lock`** | one lock hold per frame, so frames from two threads can never interleave |
| `dead`, `closing`, `refs`, `g_running`, `g_active_threads` | **Interlocked** operations | read with `InterlockedCompareExchange(p,0,0)` |
| `reader`, `limiter`, `violations` | nobody else touches them | owned by the client's own thread |

Documented order if locks are ever nested: registry -> room -> send -> logger. In practice the room lock is released before any socket is written, and the only nesting that exists is a few log calls made while holding the room lock; the logger lock is a *leaf* (the logger calls nothing that takes another lock), so no cycle is possible.

### Broadcast without holding the lock

![Broadcast](diagrams/broadcast.png)

1. Under the room lock: check membership, store the message in the history, copy the member pointers into a local array and `client_retain()` each (reference count +1).
2. Unlock.
3. Send to each member (taking only that client's `send_lock`).
4. `client_release()` each.

A slow or dead recipient therefore never blocks the room lock, and a client that disconnects during step 3 cannot be freed under the sender's feet (its memory lives until the last reference is released).

### Who owns a `client_t`

Created with `refs = 1` by the accept loop. `client_start` adds one reference for the registry and one for the client's thread, then the accept loop drops its own. The thread's `disconnect()` first removes the client from all rooms and from the registry, then closes the socket (marking it `INVALID_SOCKET` under `send_lock`), and finally releases the thread's reference. The memory is `free`d when the count reaches zero - possibly later, by a broadcaster that still holds a snapshot reference.

## 5. Client lifecycle

![Lifecycle](diagrams/lifecycle.png)

Disconnect order matters: (1) leave all rooms and tell the other members, (2) unregister (the username becomes free), (3) `shutdown(SD_SEND)`, (4) drain incoming data for up to 2 s if we sent a close frame, (5) `closesocket`, (6) release the reference.

## 6. Graceful shutdown

1. Ctrl+C (Windows runs the handler in a new thread) or the `quit` command calls `server_request_stop()`, which atomically clears `g_running`.
2. The accept loop notices within 500 ms and leaves the loop; the listening socket is closed.
3. `clients_close_all(1001)` sends a close frame to every client and sets its `dead` flag.
4. Each client thread notices `dead` within one receive tick (1 s), runs `disconnect()`, and decrements the active-thread counter as its very last action.
5. `clients_wait_all(5000)` waits for that counter to reach zero; then rooms and registry are freed, Winsock is cleaned up, the log is closed. Exit code 0.

## 7. Failure handling summary

| Situation | Behaviour |
|---|---|
| partial `send`/`recv` | loops in `send_all` / `recv_exact` |
| peer stalls in the middle of a frame | gives up after 10 s |
| peer never reads (full send buffer) | `SO_SNDTIMEO` 5 s, then the client is killed |
| failed/partial frame write | the client is killed (the byte stream would be corrupt) |
| TCP reset, cable pulled, process killed | `recv` fails -> normal disconnect path |
| silent client | ping at 30 s, drop at 45 s |
| slow-loris during handshake | 5 s overall deadline, 4 KB limit |
| flooding | token bucket, then close 1008 |
| out of memory | `calloc`/`malloc` results are checked; the connection or command is refused |
