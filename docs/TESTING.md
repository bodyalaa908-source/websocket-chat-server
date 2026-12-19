# Testing

## Strategy

| Level | File | What it proves |
|---|---|---|
| Unit (C) | `tests/test_unit.c` | the pure modules and the frame parser behave exactly as specified |
| Integration (Python) | `tests/test_integration.py` | the real `wschat_server` process works with a standard third-party WebSocket library, and survives hostile clients |
| Load | `tests/load_test.py` | concurrent connections and throughput; no message is lost |
| Sanitizers | `tests/linux_shim/` | no memory errors, no undefined behaviour, no data races |

### Unit tests (305 checks)

SHA-1 (FIPS vectors incl. one million `a`), Base64 (RFC 4648 vectors), the `Sec-WebSocket-Accept` example of RFC 6455, UTF-8 validation (overlong, surrogates, truncated), frame headers, the RFC 6455 masked "Hello" example, and the frame reader over **real loopback sockets**: 7/16/64-bit lengths, limit +1 byte, a frame delivered **one byte at a time**, three-way fragmentation with an interleaved ping, fragments exceeding the limit, unmasked frames, RSV bits, reserved opcodes, fragmented/oversized control frames, non-minimal lengths, orphan continuation, invalid UTF-8, bad close codes, disconnect mid-frame, idle timeout. Then the handshake (valid, case variants, missing headers, wrong version, bad key, wrong method, HTTP/1.0, oversized head), the JSON parser (25+ malformed inputs, escapes, surrogate pairs, limits), the builder (escaping, overflow, round-trip through the parser), validators, the token bucket (burst, refill, cap, backwards clock), rooms (join/leave/limits/case-insensitivity/history ring buffer overflow/room deletion) and the command dispatcher including flood-kick.

### Integration tests (61, one slow and skipped by default)

| Requirement from the brief | Tests |
|---|---|
| Server startup and shutdown | start, graceful stop with clients -> every client gets close 1001, exit code 0; stop with no clients; stop during a half-finished handshake; port already in use; log file option |
| Multiple client connections | 30 clients in one room, 64 simultaneous clients, 65th gets `503` |
| WebSocket handshake | RFC example key, wrong version (426), invalid key, plain HTTP, garbage bytes, silent client dropped |
| Sending/receiving messages | round trip incl. Unicode, emoji, quotes, backslashes, newlines, JSON-looking text |
| Room creation and joining | join/leave events, case-insensitive rooms, user and room lists, empty rooms deleted, 8-room limit, history replay |
| Broadcasting | sender and members receive it; other rooms do not |
| Private messages | recipient + echo, nobody else sees it, unknown user, self |
| Client disconnections | graceful close, TCP reset, half a frame then gone, disconnect during handshake, 40 connect/disconnect cycles leave nothing behind, username reusable |
| Invalid messages | 10 malformed JSON shapes, unknown type, not logged in, bad names, blank/control text |
| Oversized messages | 9000-byte frame -> 1009, 2^40 announced length -> 1009 without reading it, text 1001 bytes -> `too_large`, exactly 1000 -> accepted |
| Unexpected connection termination | see disconnections |
| Concurrent client activity | 30 clients x 7 messages at once (every client must receive all 210, uncorrupted), 12 simultaneous logins of one name (exactly one wins), 10 clients joining/leaving/posting in a loop |
| Protocol abuse | unmasked, RSV, reserved opcode, fragmented ping, invalid UTF-8 (1007), binary (1003), ping/pong, fragmentation with interleaved ping, frame split over single bytes, five frames in one TCP segment |
| Interoperability | `websocket-client`, a widely used third-party implementation, is used for the normal tests |
| Flood protection | throttled, then closed with 1008; a normal client in the same room is unaffected; a normal pace is never limited |
| GUI network layer | connect, login, chat, disconnect, reconnect, unreachable server, server shutdown |

### Load test

`tests/load_test.py --clients 64 --rooms 4 --messages 20` -> each client sends 20 messages; every message must reach every member of the room. Three runs at the 64-client cap delivered 20480 of 20480 messages each time (100 %).

## What was run, and where

The development machine for this repository was Linux, so:

* The server sources are **unmodified** `src/*.c`. They were compiled for Windows (x86-64, MinGW-w64, `-Wall -Wextra -Wpedantic`, zero warnings) to confirm that they build against the real Windows headers.
* The unit and integration tests were **executed** on a POSIX build of the same sources, through `tests/linux_shim/` (a small mapping of the Win32/Winsock calls to POSIX), under **AddressSanitizer, ThreadSanitizer and UBSan**: 305/305 checks and 61/61 integration tests passed, no sanitizer reports.
* The GUI was run under a virtual X display against the server and driven programmatically (login, rooms, history, PM, user list, size limit, disconnect/reconnect).
* **Not done in that environment:** running `wschat_server.exe` natively on Windows or building with MSVC. Please run section 5 of the README on your Windows PC; the expected output is given there.

Bugs found by this process and fixed: (1) the server could lose its own close frame when a client left unread data in the socket (closing with unread data makes the OS send a TCP reset) - fixed by a time-bounded drain; (2) a few cross-thread flags were read non-atomically (ThreadSanitizer) - fixed with `InterlockedCompareExchange` reads; (3) the GUI dropped replayed history because it arrives before the join event.

## Commands (Windows)

See README section 5. For the sanitizer runs (Linux / WSL): README section 9.
