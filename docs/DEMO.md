# Presentation outline and live demo script

Target: 10 minutes talk + demo, then questions.

## Slides (8)

1. **Title and goal** - "A WebSocket chat server written in C on Windows". One sentence: why WebSocket instead of raw TCP (message framing, standard handshake, browsers and libraries can connect).
2. **Architecture** - `docs/diagrams/architecture.png`. Say: *layers only call downward; websocket.c does not know about rooms.*
3. **The handshake** - `docs/diagrams/handshake.png`. Show the RFC example: key `dGhlIHNhbXBsZSBub25jZQ==` -> accept `s3pPLMBiTxaQ9kYGzzhZRbK+xOo=`. Mention SHA-1 and Base64 are written by us.
4. **Frames** - the header diagram from `docs/protocol.md`. Point at: FIN, opcode, MASK, 7/16/64-bit length, masking key. Explain *why clients must mask*.
5. **Concurrency** - `docs/diagrams/threads.png` and `broadcast.png`. Three locks, snapshot-then-send, reference counting.
6. **Robustness** - table from `docs/architecture.md` section 7: partial send/recv, stalls, slow clients, resets, flooding.
7. **Bonus** - token bucket (draw the bucket: capacity 10, refill 5/s), room history ring buffer, load test numbers.
8. **Testing and results** - 305 unit checks, 61 integration tests, sanitizers, load test 100 % delivery. Honest limitations (slide below in Q&A).

## Live demo (about 4 minutes)

Prepare three windows: PowerShell for the server, two GUI clients.

| Step | Action | What to say |
|---|---|---|
| 1 | `.\build\Release\wschat_server.exe` | "Listening on 9001, 64 clients max, everything is in `config.h`." |
| 2 | GUI 1: connect as `ali`, join `general` | "Login -> join -> the join event is also my acknowledgement." |
| 3 | GUI 2: connect as `sara`, join `general` | "Sara receives the history that was posted before she came." (post a line as ali first) |
| 4 | Chat both ways | "Broadcast goes to all members, including the sender." |
| 5 | Sara joins `dev`, Ali sees the room list change | "Rooms are created on demand and deleted when empty." |
| 6 | Double-click `sara` in Ali's user list, send a PM | "Private message: only the recipient, echo to the sender." |
| 7 | Try to log in a third client as `ALI` | "Names are unique, case-insensitive; the check and the set happen under one lock." |
| 8 | Close Sara's window with the X (or kill it in Task Manager) | "Server logs the disconnect, Ali sees *sara left*, the name is free again." |
| 9 | In a second PowerShell: `py tests\load_test.py --clients 60 --rooms 4 --messages 20` | "60 clients, 1,200 messages, 18,000 deliveries - all must arrive." |
| 10 | In the server window: Ctrl+C | "Graceful shutdown: every client receives close code 1001; the GUIs show *Connection lost*." |

Optional extra: `py tests\test_integration.py build\Release\wschat_server.exe` in the background shows the green result line.

## Likely follow-up demos

* Show a raw frame: in Python `import websocket; ws=websocket.create_connection("ws://localhost:9001"); ws.send("x"*9000); print(ws.recv_data_frame(True))` -> close code 1009.
* Show the log with `-v` and point at the thread id column `(t1234)` to show that each client has its own thread.
