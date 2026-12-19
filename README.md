# WebSocket Chat Server in C (Windows / Winsock2)

A real-time, multi-room chat server written **entirely in C** that speaks the actual **WebSocket protocol (RFC 6455)**, plus a desktop GUI client (Python + Tkinter) and an automated test suite.

University project 35 - *WebSocket Chat Server (Advanced)*, Systems Programming.

| | |
|---|---|
| Server | C11, Winsock2, Windows threads (`CreateThread`), `CRITICAL_SECTION`, ~3,000 lines, no third-party libraries |
| Build | CMake (MSVC, MinGW-w64 or Ninja) |
| GUI | Python 3 + Tkinter + `websocket-client` |
| Tests | 305 C unit checks, 61 Python integration tests, a load-test tool |
| Bonus | Token-bucket rate limiter, bounded room history, load-testing tool |

![GUI](docs/images/gui.png)

*(Screenshot taken on Linux under a virtual display, so the window frame/theme differs; on Windows the same program uses the native look.)*

## Features

- Many simultaneous clients (thread per client, up to 64)
- Hand-written RFC 6455: HTTP upgrade handshake (own SHA-1 + Base64), 7/16/64-bit lengths, client masking, fragmentation, ping/pong, close handshake with status codes, UTF-8 validation
- Rooms: create / join / leave, broadcast, user lists, room list, automatic deletion of empty rooms
- Private messages, case-insensitive unique usernames
- Strict input validation and limits (username, room, 1000-byte text, 8 KB frames)
- Safe disconnect handling (reference counted clients, no use-after-free)
- Graceful shutdown (Ctrl+C or `quit`): every client receives close code 1001
- Timestamped, thread-safe logging to console and optional file; log-injection safe
- Heartbeat: ping after 30 s idle, drop after 45 s
- **Bonus:** token-bucket flood protection, 20-message room history replayed to new members, `tests/load_test.py`

## Project layout

```
ws-chat-server/
├── CMakeLists.txt
├── README.md   STUDY_GUIDE.md   LICENSE
├── src/            the C server (see docs/architecture.md)
│   ├── main.c  server.c  socket.c  websocket.c  client.c
│   ├── room.c  message.c  ratelimit.c  logger.c  sha1.c  base64.c
│   └── config.h (all limits)  platform.h (Windows headers)
├── gui/            chat_client.py (Tkinter)  chat_connection.py (network layer)
├── tests/          test_unit.c  test_integration.py  load_test.py
│   └── linux_shim/ optional: run the tests under Linux sanitizers
├── cmake/          MinGW cross-compile toolchain file (optional)
└── docs/           architecture.md  protocol.md  TESTING.md  DEMO.md  report/
```

## 1. Install the tools (Windows 10/11)

You need a C compiler, CMake, and Python. In **PowerShell**:

```powershell
# C compiler (Visual Studio Build Tools with the C++ workload; this also gives you CMake and Ninja)
winget install Microsoft.VisualStudio.2022.BuildTools --override "--wait --passive --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"

# CMake and Python (skip any you already have)
winget install Kitware.CMake
winget install Python.Python.3.12
```

Close and reopen PowerShell afterwards. Check:

```powershell
cmake --version
py --version
```

**VS Code** (optional but recommended): install the extensions *C/C++* (Microsoft), *CMake Tools* (Microsoft) and *Python*. Open the project folder, press `Ctrl+Shift+P` -> *CMake: Select a Kit* -> pick *Visual Studio Build Tools ... amd64* -> *CMake: Configure*, then use the *Build* button in the status bar.

> **Alternative compiler: MinGW-w64** (e.g. through MSYS2: `pacman -S mingw-w64-x86_64-gcc mingw-w64-x86_64-cmake mingw-w64-x86_64-ninja`). The project builds with it too; see step 2.

## 2. Build

Open **"Developer PowerShell for VS 2022"** (Start menu), go to the project folder and run:

```powershell
cd path\to\ws-chat-server
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

Result: `build\Release\wschat_server.exe` and `build\Release\test_unit.exe`.

Other generators (the exe ends up directly in `build\`):

```powershell
# Ninja (from the Developer PowerShell)
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build

# MinGW-w64 (from an MSYS2 MinGW64 shell or with MinGW on PATH)
cmake -S . -B build -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

The build uses `/W4` (MSVC) or `-Wall -Wextra -Wpedantic` (GCC) and the MinGW build links statically, so the `.exe` runs on another PC without extra DLLs.

## 3. Run the server

```powershell
.\build\Release\wschat_server.exe
```

```
2026-12-19 10:15:02.114 [INFO ] (t8812) WebSocket chat server listening on 0.0.0.0:9001 (max 64 clients)
```

Options:

| Option | Meaning | Default |
|---|---|---|
| `-p <port>` | TCP port | 9001 |
| `-b <ip>` | bind address (`127.0.0.1` = this PC only) | all interfaces |
| `-l <file>` | also write the log to a file | console only |
| `-v` | verbose / debug log (includes chat text) | off |

Console commands while it runs: `clients`, `rooms`, `quit`. **Ctrl+C** also shuts down gracefully.

Windows Firewall will ask whether to allow the program. Choose *Private networks* if other computers should connect; use `-b 127.0.0.1` if you only chat locally.

## 4. Run the GUI client

```powershell
py -m pip install -r gui\requirements.txt
py gui\chat_client.py
```

(`tkinter` is part of the standard python.org installer. If `import tkinter` fails, re-run the Python installer -> Modify -> tick *tcl/tk and IDLE*.)

1. Server `ws://localhost:9001`, type a username (3-20 letters, digits, `_`), press **Connect**.
2. Type a room name, press **Create / Join** (or double-click a room in the list).
3. Type a message, press Enter. Open a second GUI window with another username to chat.
4. Double-click a user in the right-hand list for a **private message** tab.
5. **Leave** leaves the room (or closes a private tab); **Disconnect** ends the session.

To chat across computers use `ws://<server-pc-ip>:9001`.

## 5. Run the tests

```powershell
# 5.1 Unit tests (C): SHA-1/Base64 vectors, frame parser, handshake, JSON parser, rooms, token bucket
ctest --test-dir build -C Release --output-on-failure -R unit
# or run directly:
.\build\Release\test_unit.exe

# 5.2 Integration tests (starts its own server processes on free ports)
py -m pip install -r tests\requirements.txt
py tests\test_integration.py build\Release\wschat_server.exe

# 5.3 Everything through CTest
ctest --test-dir build -C Release --output-on-failure

# 5.4 Optional: also test the 30 s / 45 s heartbeat (adds about 70 seconds)
$env:WSCHAT_SLOW = "1"; py tests\test_integration.py build\Release\wschat_server.exe
```

Expected end of the unit test output: `305 checks, 0 failed` / `ALL TESTS PASSED`.
Expected end of the integration output: `Ran 61 tests ... OK (skipped=1)` (the skipped one is the slow heartbeat test).

What is covered: startup/shutdown, many clients, handshake (valid and invalid), messaging, rooms, broadcast, private messages, disconnects (clean, TCP reset, mid-frame, mid-handshake), invalid JSON, oversized frames and fields, unmasked/reserved/malformed frames, fragmentation, ping/pong, flood protection, 30 clients chatting concurrently, 12 simultaneous logins of one name, server-full behaviour, port-in-use, log-file output, and the GUI's network layer. Details in [docs/TESTING.md](docs/TESTING.md).

### Load test (bonus)

```powershell
# terminal 1
.\build\Release\wschat_server.exe
# terminal 2
py tests\load_test.py --url ws://localhost:9001 --clients 60 --rooms 4 --messages 20
```

Prints connect time, deliveries received vs expected (must be 100 %), throughput and round-trip latency percentiles.

## 6. Limits (all in `src/config.h`)

| Item | Limit |
|---|---|
| Clients | 64 simultaneously (65th gets `HTTP 503`) |
| Rooms / members per room / rooms per client | 64 / 64 / 8 |
| Username | 3-20 chars `[A-Za-z0-9_]`, unique, case-insensitive |
| Room name | 1-32 chars `[A-Za-z0-9_]`, case-insensitive |
| Chat text | 1-1000 bytes, not blank, no control characters |
| WebSocket message | 8192 bytes (larger -> close code 1009) |
| Rate limit | burst of 10, then 5 messages/s per client; 20 violations in a row -> disconnect (1008) |
| History | last 20 messages per room |

## 7. Documentation

| File | Content |
|---|---|
| [STUDY_GUIDE.md](STUDY_GUIDE.md) | Module-by-module explanation, Winsock reference, memory & concurrency, professor Q&A |
| [docs/architecture.md](docs/architecture.md) | Diagrams, threading model, locks, lifecycle |
| [docs/protocol.md](docs/protocol.md) | WebSocket usage and the JSON chat protocol |
| [docs/TESTING.md](docs/TESTING.md) | Test strategy, what was run, how |
| [docs/DEMO.md](docs/DEMO.md) | Presentation outline and live-demo script |
| [docs/report/report.docx](docs/report/report.docx) | IEEE-style project report |

## 8. Troubleshooting

| Symptom | Cause / fix |
|---|---|
| `cmake` is not recognised | Reopen PowerShell after installing, or use *Developer PowerShell for VS 2022*. |
| `No CMAKE_C_COMPILER could be found` | Install the *Desktop development with C++* workload, and run from the Developer PowerShell. |
| `bind() to port 9001 failed: ... (10013 / 10048)` | Another program uses the port (or an old server is still running). Use `-p 9002`, or stop the other process: `netstat -ano | findstr :9001`. |
| GUI: `Cannot connect to ws://localhost:9001` | Server not running, wrong port, or firewall blocking. Start the server first. |
| `ModuleNotFoundError: No module named 'websocket'` | `py -m pip install -r gui\requirements.txt` (the package is `websocket-client`, not `websocket`). |
| `ModuleNotFoundError: No module named 'tkinter'` | Re-run the Python installer and enable *tcl/tk and IDLE*. |
| `Server executable not found` (tests) | Pass the path: `py tests\test_integration.py build\Release\wschat_server.exe`. |
| Other PC cannot connect | Use the server PC's IPv4 address (`ipconfig`), allow the program in Windows Firewall (Private network), do not start with `-b 127.0.0.1`. |
| Login says `name_taken` | Names are case-insensitive and unique among connected users. |

## 9. Optional: sanitizer runs on Linux / WSL

`tests/linux_shim/` contains a ~100-line stand-in for the few Win32 calls used, so the **unmodified** server sources can be compiled with GCC and tested under AddressSanitizer / ThreadSanitizer:

```bash
cd tests/linux_shim && make SAN=address        # or SAN=thread / SAN=undefined
cd ../.. && ./build-linux-address/test_unit
python3 tests/test_integration.py build-linux-address/wschat_server
```

This is a developer aid only. The product targets Windows.

## 10. Publishing on GitHub

```powershell
git init
git add .
git commit -m "WebSocket chat server in C"
git branch -M main
git remote add origin https://github.com/<your-user>/ws-chat-server.git
git push -u origin main
```

`.gitignore` already excludes build folders and logs. `.github/workflows/ci.yml` builds and tests on a Windows runner for every push.

## License

MIT - see [LICENSE](LICENSE).
