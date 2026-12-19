---
title: "Design and Implementation of a Multi-Room WebSocket Chat Server in C on Windows"
author: "Boudy — Faculty of Computers & Information Technology, Egyptian Chinese University"
date: "December 2026"
---

**Course:** Systems Programming — Project 35, *WebSocket Chat Server (Advanced)*

# Abstract

This report describes a real-time chat server written entirely in C for Windows. The server uses Winsock2 and native Windows threads and implements the WebSocket protocol (RFC 6455) from scratch, including the HTTP upgrade handshake with its own SHA-1 and Base64, frame parsing with masking, fragmentation, control frames and UTF-8 validation. Clients join chat rooms, broadcast to room members and exchange private messages. A thread-per-client design is made safe with critical sections, per-client send locks and reference-counted client objects, so that clients may disconnect at any moment without invalidating a running broadcast. All sizes that originate on the network are bounded. Two additional features are provided: a token-bucket flood limiter and a bounded room history, together with a load-testing tool. A Tkinter desktop client connects to the real server. The system is verified by 305 C unit checks, 61 integration tests that use an independent WebSocket library, a load test with 64 concurrent clients, and AddressSanitizer, ThreadSanitizer and UBSan runs, which found and led to the correction of three defects.

**Index Terms** — WebSocket, RFC 6455, Winsock, multithreading, synchronization, reference counting, token bucket, C programming.

# I. Introduction

Interactive applications such as chat need low-latency, bidirectional communication. HTTP request/response is a poor fit; raw TCP provides a byte stream without message boundaries and without a standard that browsers and libraries share. The WebSocket protocol [1] solves both problems: a standard handshake upgrades an HTTP connection to a framed, full-duplex channel.

The goal of this project is to build such a server in C, which exposes the system-level problems that higher-level frameworks hide: partial reads and writes on TCP, shared state between threads, object lifetime, and untrusted input. The server had to run on Windows (Winsock2 [5]), be built with CMake, speak the real WebSocket protocol, and be accompanied by a GUI client, automated tests and documentation.

The contributions are: (1) a from-scratch RFC 6455 implementation of about 440 lines; (2) a concurrency design that avoids use-after-free and long lock holds through snapshots and reference counting; (3) a test strategy that combines unit tests, a third-party client, hostile-input tests and sanitizers; (4) a token-bucket rate limiter, bounded room history and a load-testing tool.

# II. Requirements

The functional requirements are: multiple simultaneous clients; WebSocket handshake and connection management; correct frame handling including masking, lengths, ping/pong, close and fragmentation; multiple rooms with join, leave and broadcast; private messages; correct handling of disconnections; input validation and size limits; graceful shutdown; logging and error handling. Technical requirements are: C only for the server, Winsock2, Windows threads and synchronization, CMake, no buffer overflows or leaks, handling of partial sends and receives, protection of shared data, and a GUI client that talks to the real server.

# III. System Design

## A. Architecture

The server is divided into layers (Fig. 1). Each module calls only the layer below it: `websocket.c` knows nothing about rooms, `room.c` knows nothing about frames, `socket.c` knows nothing about WebSocket. This allows each module to be tested separately.

![Fig. 1. System architecture](../diagrams/architecture.png){width=95%}

| Module | Responsibility |
|---|---|
| `server.c` | accept loop, capacity check, ordered shutdown |
| `socket.c` | Winsock initialisation, `send_all`, `recv_exact`, timeouts |
| `websocket.c` | handshake, frame reader and writer, UTF-8 check |
| `client.c` | client object, registry, reference counting, client thread |
| `room.c` | rooms, membership, broadcast, history |
| `message.c` | JSON parser and builder, validation, commands |
| `ratelimit.c` | token bucket |
| `logger.c`, `sha1.c`, `base64.c` | support modules |

## B. WebSocket protocol

The opening handshake (Fig. 2) validates the request and answers with `Sec-WebSocket-Accept`, computed as Base64(SHA-1(key + GUID)). The implementation checks the RFC example in a unit test.

![Fig. 2. Opening handshake](../diagrams/handshake.png){width=80%}

Incoming frames are decoded by a state machine that survives fragmentation. The reader enforces the rules of RFC 6455: client frames must be masked, reserved bits must be zero, opcodes must be defined, control frames must be unfragmented with at most 125 bytes, lengths must use the shortest encoding, and continuation frames must follow an open message. The announced length is compared with the 8 KB limit *before* the payload is read, so an announcement of 1 GB costs nothing. Text messages are validated as UTF-8. Violations are answered with the appropriate close code (1002, 1007, 1009); binary messages with 1003.

## C. Chat protocol

Application messages are flat JSON objects with string values, e.g. `{"type":"msg","room":"general","text":"hello"}`. Commands are `login`, `join`, `leave`, `msg`, `pm`, `users` and `rooms`; the server answers with `login_ok`, `event`, `msg`, `pm`, `users`, `rooms` and `error`. A small strict parser accepts exactly this shape and rejects everything else (duplicate keys, nesting, numbers, trailing text, invalid escapes). Usernames and rooms are 3–20 and 1–32 characters of `[A-Za-z0-9_]`; chat text is 1–1000 bytes.

## D. Concurrency

The server uses one thread per client (at most 64), one accept thread and one console thread (Fig. 3). Blocking I/O keeps each client's code sequential.

![Fig. 3. Threads and shared data](../diagrams/threads.png){width=60%}

Shared state is protected by three kinds of lock: a registry lock (client table, usernames), a room lock (room table, membership, history) and one send lock per client (bytes written to its socket). Flags that cross threads are accessed with Interlocked operations.

*Broadcast without long lock holds.* To send a message (Fig. 4), a thread takes the room lock, verifies membership, appends to the history, copies the member pointers and increments each client's reference count, then releases the lock and sends. The room lock is therefore never held during network I/O: a slow recipient cannot block other rooms.

![Fig. 4. Broadcast sequence](../diagrams/broadcast.png){width=85%}

*Object lifetime.* A client object is reference counted. The accept loop creates it with one reference; the registry and the client's thread each hold one; every in-flight broadcast holds one. The object is freed when the count reaches zero. On disconnect the thread leaves all rooms, unregisters the client, closes the socket under the send lock (invalidating the handle, so no thread can write to a recycled handle) and releases its reference. Use-after-free during a concurrent broadcast is thereby impossible by construction.

*Check-then-act races.* Username uniqueness is checked and assigned in one registry-lock hold; room creation and joining in one room-lock hold; history append and member snapshot in one hold, so a joining client receives each message exactly once.

## E. Client lifecycle and shutdown

A client passes through handshake, connected, logged in and closing states (Fig. 5). The disconnect order is: leave rooms, unregister, `shutdown(SD_SEND)`, drain unread data for at most two seconds, `closesocket`, release. The drain is necessary because closing a socket that holds unread incoming bytes makes the operating system send a TCP reset, which can destroy the close frame that was just sent; this was discovered by the test suite.

![Fig. 5. Client lifecycle](../diagrams/lifecycle.png){width=70%}

Graceful shutdown (Ctrl+C or the `quit` command) clears an atomic flag. The accept loop, which waits in `select` with a 500 ms timeout, notices it, closes the listener, sends close code 1001 to all clients and waits until every client thread has decremented an active-thread counter before freeing the shared tables.

# IV. Implementation Notes

**TCP is a stream.** `send_all` and `recv_exact` loop until all bytes are transferred. `recv_exact` distinguishes an idle timeout before the first byte (used as a heartbeat tick) from a stall in the middle of a frame (limited to 10 s).

**Memory safety.** Heap memory is used in only three places (client objects, rooms, a temporary history copy), each with one owner. Buffers are fixed-size and sized from one configuration header. Network-supplied lengths are checked before use; copies use `snprintf` or `memcpy` after a size check; the JSON builder is bounded; the parser never writes past a field's capacity.

**Failure handling.** A peer that stops reading is dropped after five seconds (`SO_SNDTIMEO`); a failed or partial write kills the client because the byte stream would be corrupt; clients silent for 30 s are pinged and dropped at 45 s; handshakes have a 5 s overall deadline and a 4 KB limit; the 65th client receives HTTP 503. Log lines neutralise control characters so users cannot forge log entries.

**Portability.** All Windows headers are included in one file in the correct order. The CMake project builds with MSVC, MinGW-w64 or Ninja; MinGW builds link statically.

# V. Additional Features (Bonus)

**Token-bucket rate limiting.** Every client has a bucket of ten tokens refilled at five per second; each command costs one token. Bursts up to ten messages are allowed, the sustained rate is bounded by five per second, and twenty consecutive refusals lead to disconnection (close 1008) [7]. Because the current time is a parameter of the function, the algorithm is unit-tested with exact timestamps (burst, refill, cap, backwards clock). In the integration tests a flooding client is throttled and then removed while a well-behaved client in the same room is unaffected.

**Bounded room history.** Each room keeps its last 20 messages in a ring buffer and replays them to new members, marked with `"hist":"1"`. The buffer is freed together with its room.

**Load-testing tool.** `tests/load_test.py` opens N clients, spreads them over R rooms, sends messages at a polite rate and verifies that every broadcast reaches every member. It reports connection time, delivery ratio, throughput and round-trip latency percentiles.

# VI. GUI Client

The desktop client (Python, Tkinter, `websocket-client`) shows connection status, username entry, the list of rooms on the server, one tab per joined room or private conversation, the member list of the current room, a message field and Connect/Disconnect/Join/Leave buttons (Fig. 6). Networking runs in a background thread that feeds a queue; only the GUI thread touches widgets. The client contains no simulated data: all rooms, users and messages come from the server.

![Fig. 6. GUI client (captured under Linux with a virtual display)](../images/gui.png){width=95%}

# VII. Testing and Evaluation

## A. Test suite

| Level | Content | Result |
|---|---|---|
| Unit (C) | SHA-1/Base64 vectors, RFC 6455 examples, UTF-8, frame reader over real sockets (partial delivery, fragmentation, a dozen kinds of malformed frames), handshake, JSON parser (25+ malformed inputs), builder, validators, token bucket, rooms, history, limits, dispatcher | 305 / 305 checks pass |
| Integration (Python) | real server process; standard `websocket-client` library plus raw-socket attack cases; startup/shutdown, handshake, messaging, rooms, broadcast, private messages, disconnects (clean, reset, mid-frame), invalid and oversized input, concurrency, flood protection, server-full, GUI network layer | 61 tests (60 run by default, one 70 s heartbeat test optional): all pass |
| Load | 64 clients, 4 rooms, 20 messages each | 20 480 / 20 480 deliveries (100 %) in three runs |
| Sanitizers | AddressSanitizer, ThreadSanitizer, UBSan over unit and integration tests | no reports after fixes |

## B. Load test results

Measured with the POSIX test build of the same sources under AddressSanitizer on a Linux virtual machine (so absolute numbers are pessimistic and are given only as an indication; the tool should be re-run on the Windows target).

| Metric | Value |
|---|---|
| Concurrent clients | 64 (all connected) |
| Connect + login | about 8 ms mean |
| Messages sent / deliveries | 1 280 / 20 480 per run |
| Delivery ratio | 100 % in 3 of 3 runs |
| Throughput | about 4 100 deliveries/s |
| Round-trip latency | p50 about 28 ms, p95 about 64 ms, max about 105 ms |

## C. Defects found by testing

1. *Lost close frame.* After sending a close frame the server drained at most ten reads before closing; a client that had sent more unread data caused a TCP reset and lost the close frame. Fix: time-bounded drain (two seconds).
2. *Data races.* ThreadSanitizer reported plain reads of flags written atomically by other threads (`dead`, `closing`, the active-thread counter, the stop flag). Fix: reads through `InterlockedCompareExchange`.
3. *GUI dropped history.* The server replays history before the join event; the GUI had no tab yet. Fix: create the tab on the first history message.

Several initial test failures were errors in the tests themselves (for example, bursts that legitimately triggered the rate limiter), and were corrected.

## D. Validity of the evaluation

The unit and integration tests were executed on a POSIX build of the unmodified server sources, using a small compatibility layer that maps the roughly 30 Win32/Winsock calls used by the project to POSIX; the Windows build itself was compiled with MinGW-w64 without warnings but not executed in the development environment. The behaviour that is specific to Windows (for example `SO_EXCLUSIVEADDRUSE` and `shutdown` wake-up semantics) is therefore to be confirmed by running the documented test commands on Windows.

# VIII. Limitations and Future Work

The server offers no TLS (`wss://`) and no authentication; it uses a thread per client and is capped at 64 clients; it supports IPv4 only; history is not persistent; WebSocket extensions and sub-protocols are not implemented. Future work: TLS through SChannel or a reverse proxy, I/O completion ports for large client counts, persistent history, moderation features and IPv6.

# IX. Conclusion

A complete WebSocket chat server was implemented in C on top of Winsock2. The design choices — snapshot-then-send broadcasting, reference-counted clients, per-client send locks, bounded buffers and time-limited I/O — address the central difficulties of network servers: partial I/O, shared state, object lifetime and hostile input. Systematic testing with an independent client library, adversarial frames and sanitizers gave confidence in the implementation and exposed defects that code review alone had missed.

# References

[1] I. Fette and A. Melnikov, "The WebSocket Protocol," RFC 6455, Internet Engineering Task Force, Dec. 2011.

[2] D. Eastlake 3rd and P. Jones, "US Secure Hash Algorithm 1 (SHA1)," RFC 3174, Sep. 2001.

[3] S. Josefsson, "The Base16, Base32, and Base64 Data Encodings," RFC 4648, Oct. 2006.

[4] T. Bray, Ed., "The JavaScript Object Notation (JSON) Data Interchange Format," RFC 8259, Dec. 2017.

[5] Microsoft, "Windows Sockets 2 (Winsock)," Microsoft Learn. [Online]. Available: https://learn.microsoft.com/windows/win32/winsock/

[6] Microsoft, "Synchronization — Critical Section Objects," Microsoft Learn. [Online]. Available: https://learn.microsoft.com/windows/win32/sync/critical-section-objects

[7] A. S. Tanenbaum and D. J. Wetherall, *Computer Networks*, 5th ed. Boston, MA, USA: Prentice Hall, 2011.

[8] K. Serebryany, D. Bruening, A. Potapenko, and D. Vyukov, "AddressSanitizer: A fast address sanity checker," in *Proc. USENIX Annual Technical Conf.*, 2012.

[9] K. Serebryany and T. Iskhodzhanov, "ThreadSanitizer: Data race detection in practice," in *Proc. Workshop on Binary Instrumentation and Applications*, 2009.
