#!/usr/bin/env python3
"""
Integration tests: a REAL wschat_server process is started and driven over TCP.

Two kinds of clients are used on purpose:
  * websocket-client - a standard third-party WebSocket library. If our C
    server talks to it correctly, it follows RFC 6455 (interoperability).
  * RawWS (below)    - hand-built frames over a plain socket, for everything
    a well-behaved library would refuse to send (unmasked frames, bad UTF-8,
    truncated frames, huge lengths, ...).

Run (Windows PowerShell, from the project root):
    pip install -r tests\\requirements.txt
    python tests\\test_integration.py build\\Release\\wschat_server.exe

The server path can also come from the WSCHAT_SERVER environment variable.
Set WSCHAT_SLOW=1 to include the tests that wait for the 30 s heartbeat.
"""
import itertools
import json
import os
import shlex
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest

import websocket  # pip install websocket-client

SLOW = os.environ.get("WSCHAT_SLOW") == "1"
_counter = itertools.count(1)


def uname(prefix="u"):
    """A unique, valid username (letters/digits/underscore, <= 20 chars)."""
    return f"{prefix}{next(_counter):04d}"[:20]


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


# --------------------------------------------------------------------------
#  Server process fixture
# --------------------------------------------------------------------------
SERVER_EXE = None


class Server:
    def __init__(self, extra_args=()):
        self.port = free_port()
        prefix = shlex.split(os.environ.get("WSCHAT_PREFIX", ""))
        cmd = prefix + [SERVER_EXE, "-p", str(self.port), "-b", "127.0.0.1"] + list(extra_args)
        self.log_file = tempfile.NamedTemporaryFile(prefix="wschat_", suffix=".log", delete=False)
        self.proc = subprocess.Popen(cmd, stdin=subprocess.PIPE,
                                     stdout=self.log_file, stderr=subprocess.STDOUT)
        deadline = time.time() + 30
        while time.time() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError("server exited early:\n" + self.log())
            try:
                socket.create_connection(("127.0.0.1", self.port), timeout=0.5).close()
                return
            except OSError:
                time.sleep(0.1)
        raise RuntimeError("server did not start listening:\n" + self.log())

    @property
    def url(self):
        return f"ws://127.0.0.1:{self.port}/"

    def log(self):
        self.log_file.flush()
        with open(self.log_file.name, "r", errors="replace") as f:
            return f.read()

    def stop(self, timeout=15):
        """Asks for a graceful shutdown via the console and returns the exit code."""
        if self.proc.poll() is None:
            try:
                self.proc.stdin.write(b"quit\n")
                self.proc.stdin.flush()
                self.proc.stdin.close()
            except OSError:
                pass
            try:
                self.proc.wait(timeout)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
                return None
        return self.proc.returncode


SERVER = None


def setUpModule():
    global SERVER
    SERVER = Server()


def tearDownModule():
    code = SERVER.stop()
    log = SERVER.log()
    if code != 0:
        print("\n--- shared server exit code:", code, "---\n" + log[-3000:])
    for bad in ("ERROR", "AddressSanitizer", "ThreadSanitizer", "runtime error"):
        if bad in log:
            print("\n--- server log contains", bad, "---\n" + log[-3000:])
            break


# --------------------------------------------------------------------------
#  Client helpers
# --------------------------------------------------------------------------
class Client:
    """Thin wrapper around websocket-client speaking the chat protocol."""

    def __init__(self, server=None, name=None, login=True):
        server = server or SERVER
        self.ws = websocket.create_connection(server.url, timeout=5)
        self.name = name or uname()
        if login:
            self.send(type="login", user=self.name)
            m = self.wait("login_ok")
            assert m["user"] == self.name

    def send(self, **obj):
        self.ws.send(json.dumps(obj))

    def recv(self, timeout=3):
        self.ws.settimeout(timeout)
        return json.loads(self.ws.recv())

    def wait(self, mtype, timeout=4, **match):
        """Receive until a message of this type (and matching fields) arrives."""
        deadline = time.time() + timeout
        seen = []
        while time.time() < deadline:
            try:
                m = self.recv(max(0.05, deadline - time.time()))
            except websocket.WebSocketTimeoutException:
                break
            seen.append(m)
            if m.get("type") == mtype and all(m.get(k) == v for k, v in match.items()):
                return m
        raise AssertionError(f"no {mtype} {match} within {timeout}s; saw {seen}")

    def drain(self, quiet=0.4):
        out = []
        while True:
            try:
                out.append(self.recv(quiet))
            except (websocket.WebSocketTimeoutException, websocket.WebSocketConnectionClosedException):
                return out

    def join(self, room):
        self.send(type="join", room=room)
        m = self.wait("event", event="join", user=self.name)
        assert m["room"].lower() == room.lower()
        return m

    def say(self, room, text):
        self.send(type="msg", room=room, text=text)

    def close(self):
        try:
            self.ws.close()
        except Exception:
            pass

    def close_code(self, timeout=4):
        """Waits for a close frame from the server and returns its status code."""
        self.ws.settimeout(timeout)
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                opcode, frame = self.ws.recv_data_frame(True)
            except websocket.WebSocketConnectionClosedException:
                return None
            if opcode == websocket.ABNF.OPCODE_CLOSE:
                return struct.unpack("!H", frame.data[:2])[0] if len(frame.data) >= 2 else 1005
        return None


class RawWS:
    """Hand-written WebSocket client: lets tests send malformed frames."""

    KEY = "dGhlIHNhbXBsZSBub25jZQ=="

    def __init__(self, server=None, handshake=True):
        server = server or SERVER
        self.sock = socket.create_connection(("127.0.0.1", server.port), timeout=5)
        self.buf = b""
        if handshake:
            self.handshake()

    def handshake(self, key=KEY, version="13"):
        self.sock.sendall((
            "GET /chat HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n"
            f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Version: {version}\r\n\r\n").encode())
        return self.read_http()

    def read_http(self):
        while b"\r\n\r\n" not in self.buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                break
            self.buf += chunk
        head, _, self.buf = self.buf.partition(b"\r\n\r\n")
        return head.decode(errors="replace")

    def _read(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("connection closed")
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def recv_frame(self, timeout=3):
        """Returns (opcode, payload), or None if the peer closed / timed out."""
        self.sock.settimeout(timeout)
        try:
            b0, b1 = self._read(2)
            n = b1 & 0x7F
            if n == 126:
                n = struct.unpack("!H", self._read(2))[0]
            elif n == 127:
                n = struct.unpack("!Q", self._read(8))[0]
            return b0 & 0x0F, self._read(n)
        except (EOFError, socket.timeout, ConnectionError):
            return None

    @staticmethod
    def frame(opcode, payload=b"", fin=True, mask=True, mask_key=b"\x11\x22\x33\x44"):
        n = len(payload)
        head = bytes([(0x80 if fin else 0) | opcode])
        flag = 0x80 if mask else 0
        if n < 126:
            head += bytes([flag | n])
        elif n < 65536:
            head += bytes([flag | 126]) + struct.pack("!H", n)
        else:
            head += bytes([flag | 127]) + struct.pack("!Q", n)
        if mask:
            payload = bytes(b ^ mask_key[i % 4] for i, b in enumerate(payload))
            head += mask_key
        return head + payload

    def send_frame(self, opcode, payload=b"", **kw):
        self.sock.sendall(self.frame(opcode, payload, **kw))

    def send_json(self, **obj):
        self.send_frame(1, json.dumps(obj).encode())

    def recv_json(self, timeout=3):
        f = self.recv_frame(timeout)
        if f is None or f[0] != 1:
            return None
        return json.loads(f[1])

    def wait_close(self, timeout=4):
        """Reads frames until a close frame; returns its status code (None if just EOF)."""
        deadline = time.time() + timeout
        while time.time() < deadline:
            f = self.recv_frame(max(0.05, deadline - time.time()))
            if f is None:
                return None
            if f[0] == 8:
                return struct.unpack("!H", f[1][:2])[0] if len(f[1]) >= 2 else 1005
        return None

    def login(self, name):
        self.send_json(type="login", user=name)
        assert self.recv_json()["type"] == "login_ok"

    def abort(self):
        """Close with a TCP reset (like a crashed program or pulled cable)."""
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        self.sock.close()

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


# ==========================================================================
#  Tests
# ==========================================================================
class TestHandshake(unittest.TestCase):
    def test_valid_handshake_returns_correct_accept_key(self):
        r = RawWS(handshake=False)
        head = r.handshake()
        r.close()
        self.assertTrue(head.startswith("HTTP/1.1 101"))
        self.assertIn("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=", head)  # RFC 6455 example
        self.assertIn("Upgrade: websocket", head)

    def test_standard_library_connects(self):
        c = Client()
        c.close()

    def test_plain_http_request_is_rejected(self):
        r = RawWS(handshake=False)
        r.sock.sendall(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
        self.assertIn("400", r.read_http())
        r.close()

    def test_wrong_version_gets_426(self):
        r = RawWS(handshake=False)
        head = r.handshake(version="8")
        r.close()
        self.assertIn("426", head)
        self.assertIn("Sec-WebSocket-Version: 13", head)

    def test_invalid_key_rejected(self):
        r = RawWS(handshake=False)
        head = r.handshake(key="tooshort")
        r.close()
        self.assertIn("400", head)

    def test_garbage_does_not_crash_server(self):
        for junk in (b"\x00\x01\x02\xff" * 50, b"POST / HTTP/1.1\r\n\r\n", b"\r\n\r\n", b"A" * 6000 + b"\r\n\r\n"):
            r = RawWS(handshake=False)
            try:
                r.sock.sendall(junk)
                r.sock.settimeout(2)
                r.sock.recv(1024)
            except OSError:
                pass
            r.close()
        Client().close()   # server still alive

    def test_silent_connection_is_dropped(self):
        """A client that connects but never sends the handshake must not hold a slot forever."""
        r = RawWS(handshake=False)
        r.sock.sendall(b"GET / HT")                     # slow-loris style partial request
        r.sock.settimeout(9)
        try:
            data = r.sock.recv(100)
        except ConnectionError:
            data = b""
        r.close()
        self.assertEqual(data, b"")                     # server hung up (5 s handshake timeout)


class TestMessaging(unittest.TestCase):
    def test_login_join_message_roundtrip(self):
        c = Client()
        c.join("general")
        c.say("general", "hello world")
        m = c.wait("msg")
        self.assertEqual((m["room"], m["from"], m["text"]), ("general", c.name, "hello world"))
        self.assertIsInstance(m["ts"], int)
        c.close()

    def test_broadcast_reaches_everyone_in_room_only(self):
        room, other = uname("room"), uname("room")
        a, b, c, outsider = Client(), Client(), Client(), Client()
        for cl in (a, b, c):
            cl.join(room)
        outsider.join(other)
        for cl in (a, b, c, outsider):
            cl.drain(0.2)
        a.say(room, "to the room")
        for cl in (a, b, c):                            # sender included
            self.assertEqual(cl.wait("msg")["text"], "to the room")
        self.assertEqual([m for m in outsider.drain(0.5) if m["type"] == "msg"], [])
        for cl in (a, b, c, outsider):
            cl.close()

    def test_join_and_leave_events(self):
        room = uname("room")
        a, b = Client(), Client()
        a.join(room)
        b.join(room)
        a.wait("event", event="join", user=b.name)
        b.send(type="leave", room=room)
        a.wait("event", event="leave", user=b.name)
        b.wait("event", event="leave", user=b.name)     # the leaver gets the ack too
        b.say(room, "should fail")
        self.assertEqual(b.wait("error")["code"], "not_member")
        a.close(); b.close()

    def test_user_list_and_room_list(self):
        room = uname("room")
        a, b = Client(), Client()
        a.join(room); b.join(room)
        a.send(type="users", room=room)
        users = a.wait("users")["users"].split(",")
        self.assertCountEqual(users, [a.name, b.name])
        a.send(type="rooms")
        self.assertIn(f"{room}:2", a.wait("rooms")["rooms"].split(","))
        a.close(); b.close()

    def test_private_message(self):
        a, b, c = Client(), Client(), Client()
        a.drain(0.1); b.drain(0.1); c.drain(0.1)
        a.send(type="pm", to=b.name, text="secret")
        mb = b.wait("pm")
        self.assertEqual((mb["from"], mb["to"], mb["text"]), (a.name, b.name, "secret"))
        self.assertEqual(a.wait("pm")["text"], "secret")          # echo for the sender's UI
        self.assertEqual([m for m in c.drain(0.5) if m["type"] == "pm"], [])   # nobody else
        a.close(); b.close(); c.close()

    def test_private_message_errors(self):
        a = Client()
        a.send(type="pm", to="nobody_here", text="hi")
        self.assertEqual(a.wait("error")["code"], "user_not_found")
        a.send(type="pm", to=a.name, text="me")
        self.assertEqual(a.wait("error")["code"], "bad_request")
        a.close()

    def test_duplicate_username_rejected_case_insensitively(self):
        a = Client()
        b = Client(name=a.name.upper(), login=False)
        b.send(type="login", user=a.name.upper())
        self.assertEqual(b.wait("error")["code"], "name_taken")
        a.close(); b.close()

    def test_username_reusable_after_disconnect(self):
        a = Client()
        name = a.name
        a.close()
        time.sleep(0.5)
        Client(name=name).close()

    def test_unicode_and_escaping_survive_roundtrip(self):
        room = uname("room")
        c = Client()
        c.join(room)
        for text in ["héllo wörld", "مرحبا بالعالم", "你好，世界", "emoji 😀🚀", 'quotes "double" \'single\'',
                     "back\\slash", "line1\nline2\ttabbed", "{\"nested\":\"json\"}", "<b>html</b> & stuff"]:
            c.say(room, text)
            self.assertEqual(c.wait("msg")["text"], text)
            time.sleep(0.25)
        c.close()

    def test_room_names_ignore_case(self):
        room = uname("Room")
        a, b = Client(), Client()
        a.join(room)
        b.join(room.upper())
        a.wait("event", event="join", user=b.name)
        b.say(room.lower(), "same room")
        self.assertEqual(a.wait("msg")["text"], "same room")
        a.close(); b.close()

    def test_history_replayed_to_new_member(self):
        room = uname("hist")
        a = Client()
        a.join(room)
        for i in range(3):
            a.say(room, f"old{i}")
        a.drain(0.3)
        b = Client()
        b.send(type="join", room=room)
        got = []
        while len(got) < 3:
            m = b.wait("msg")
            self.assertEqual(m.get("hist"), "1")
            got.append(m["text"])
        self.assertEqual(got, ["old0", "old1", "old2"])
        b.wait("event", event="join")
        a.close(); b.close()

    def test_room_is_deleted_when_empty(self):
        room = uname("tmp")
        a = Client()
        a.join(room)
        a.send(type="rooms")
        self.assertIn(room, a.wait("rooms")["rooms"])
        a.send(type="leave", room=room)
        a.wait("event", event="leave")
        a.send(type="rooms")
        self.assertNotIn(room, a.wait("rooms")["rooms"])
        a.close()

    def test_client_room_limit(self):
        c = Client()
        for i in range(8):
            c.join(uname("lim"))
        c.send(type="join", room=uname("lim"))
        self.assertEqual(c.wait("error")["code"], "limit")
        c.close()


class TestValidation(unittest.TestCase):
    def setUp(self):
        self.c = Client()

    def tearDown(self):
        self.c.close()

    def expect_error(self, code, **msg):
        self.c.send(**msg)
        got = self.c.wait("error")["code"]
        # a field longer than its buffer is reported as too_large, other violations as bad_request
        self.assertIn(got, {code, "too_large"} if code == "bad_request" else {code}, msg)
        time.sleep(0.22)

    def test_invalid_json_and_shapes(self):
        for payload in ["not json", "[]", "42", "{", '{"type":}', '{"type":"msg",}', '{"type":5}',
                        '{"type":{"a":"b"}}', '{"type":"a","type":"b"}', "", "null"]:
            self.c.ws.send(payload)
            self.assertEqual(self.c.wait("error")["code"], "bad_request", payload)
            time.sleep(0.25)                            # stay under the rate limit
        self.c.say("x", "still alive")                  # connection survives bad input
        self.assertEqual(self.c.wait("error")["code"], "not_member")

    def test_unknown_type(self):
        self.expect_error("bad_request", type="selfdestruct")

    def test_commands_before_login_are_refused(self):
        raw = Client(login=False)
        raw.send(type="join", room="x")
        self.assertEqual(raw.wait("error")["code"], "not_logged_in")
        raw.send(type="msg", room="x", text="hi")
        self.assertEqual(raw.wait("error")["code"], "not_logged_in")
        raw.close()

    def test_bad_usernames(self):
        raw = Client(login=False)
        for bad in ["ab", "a" * 21, "has space", "dash-name", "semi;colon", "<script>", "", "é" * 5]:
            raw.send(type="login", user=bad)
            self.assertIn(raw.wait("error")["code"], ("bad_request", "too_large"), bad)
            time.sleep(0.22)
        raw.close()

    def test_bad_room_names(self):
        for bad in ["", "a" * 33, "with space", "slash/room", "../etc"]:
            self.expect_error("bad_request", type="join", room=bad)

    def test_text_validation(self):
        room = uname("val")
        self.c.join(room)
        self.expect_error("bad_request", type="msg", room=room, text="")
        self.expect_error("bad_request", type="msg", room=room, text="   \n\t ")
        self.expect_error("bad_request", type="msg", room=room, text="bell\x07char")
        self.expect_error("too_large", type="msg", room=room, text="a" * 1001)
        self.c.say(room, "a" * 1000)                    # exactly at the limit is fine
        self.assertEqual(len(self.c.wait("msg")["text"]), 1000)

    def test_second_login_refused(self):
        self.expect_error("already_logged_in", type="login", user=uname())

    def test_join_twice(self):
        room = uname("dup")
        self.c.join(room)
        self.expect_error("already_member", type="join", room=room)


class TestProtocolAbuse(unittest.TestCase):
    """Things a well-behaved WebSocket library would never send."""

    def logged_in_raw(self):
        r = RawWS()
        r.login(uname())
        return r

    def test_unmasked_frame_closes_1002(self):
        r = self.logged_in_raw()
        r.send_frame(1, b'{"type":"rooms"}', mask=False)
        self.assertEqual(r.wait_close(), 1002)
        r.close()

    def test_oversized_frame_closes_1009(self):
        c = Client()
        c.ws.send("x" * 9000)                           # limit is 8192
        self.assertEqual(c.close_code(), 1009)
        c.close()

    def test_huge_announced_length_closes_1009_without_reading_it(self):
        r = self.logged_in_raw()
        r.sock.sendall(bytes([0x81, 0x80 | 127]) + struct.pack("!Q", 1 << 40) + b"\x01\x02\x03\x04")
        self.assertEqual(r.wait_close(), 1009)
        r.close()

    def test_binary_frame_closes_1003(self):
        c = Client()
        c.ws.send_binary(b"\x00\x01\x02")
        self.assertEqual(c.close_code(), 1003)
        c.close()

    def test_invalid_utf8_closes_1007(self):
        r = self.logged_in_raw()
        r.send_frame(1, b"\xc0\xaf bad")
        self.assertEqual(r.wait_close(), 1007)
        r.close()

    def test_reserved_bits_and_opcodes_close_1002(self):
        for raw in (b"\xc1\x80\x00\x00\x00\x00",     # RSV1 set
                    b"\x83\x80\x00\x00\x00\x00",     # reserved opcode 3
                    b"\x09\x80\x00\x00\x00\x00"):    # fragmented ping
            r = self.logged_in_raw()
            r.sock.sendall(raw)
            self.assertEqual(r.wait_close(), 1002, raw)
            r.close()

    def test_ping_is_answered_with_same_payload(self):
        r = self.logged_in_raw()
        r.send_frame(9, b"hello-ping")
        self.assertEqual(r.recv_frame(), (10, b"hello-ping"))
        r.close()

    def test_unsolicited_pong_is_ignored(self):
        r = self.logged_in_raw()
        r.send_frame(10, b"")
        r.send_json(type="rooms")
        self.assertEqual(r.recv_json()["type"], "rooms")
        r.close()

    def test_close_handshake_is_echoed(self):
        r = self.logged_in_raw()
        r.send_frame(8, struct.pack("!H", 1000) + b"bye")
        self.assertEqual(r.wait_close(), 1000)
        r.close()

    def test_fragmented_message_with_interleaved_ping(self):
        room = uname("frag")
        r = self.logged_in_raw()
        r.send_json(type="join", room=room)
        r.recv_json()
        whole = json.dumps({"type": "msg", "room": room, "text": "assembled from pieces"}).encode()
        third = len(whole) // 3
        r.send_frame(1, whole[:third], fin=False)
        r.send_frame(9, b"mid")                         # control frames may be interleaved
        r.send_frame(0, whole[third:2 * third], fin=False)
        r.send_frame(0, whole[2 * third:], fin=True)
        frames = [r.recv_frame() for _ in range(2)]
        self.assertIn((10, b"mid"), frames)
        text = [json.loads(p) for op, p in frames if op == 1]
        self.assertEqual(text[0]["text"], "assembled from pieces")
        r.close()

    def test_message_split_across_tcp_segments(self):
        r = self.logged_in_raw()
        data = RawWS.frame(1, json.dumps({"type": "rooms"}).encode())
        for i in range(len(data)):                      # one byte at a time
            r.sock.sendall(data[i:i + 1])
            time.sleep(0.003)
        self.assertEqual(r.recv_json()["type"], "rooms")
        r.close()

    def test_many_messages_in_one_tcp_segment(self):
        r = self.logged_in_raw()
        r.sock.sendall(b"".join(RawWS.frame(1, json.dumps({"type": "rooms"}).encode()) for _ in range(5)))
        for _ in range(5):
            self.assertEqual(r.recv_json()["type"], "rooms")
        r.close()


class TestDisconnects(unittest.TestCase):
    def test_graceful_close_notifies_room(self):
        room = uname("dc")
        a, b = Client(), Client()
        a.join(room); b.join(room)
        a.wait("event", event="join", user=b.name)
        b.close()
        a.wait("event", event="leave", user=b.name)
        a.close()

    def test_abrupt_reset_notifies_room_and_frees_name(self):
        room = uname("rst")
        a = Client()
        a.join(room)
        r = RawWS()
        name = uname()
        r.login(name)
        r.send_json(type="join", room=room)
        r.recv_json()
        a.wait("event", event="join", user=name)
        r.abort()                                       # TCP RST, no close frame
        a.wait("event", event="leave", user=name)
        time.sleep(0.2)
        Client(name=name).close()                       # name is free again
        a.close()

    def test_disconnect_in_the_middle_of_a_frame(self):
        room = uname("mid")
        a = Client()
        a.join(room)
        r = RawWS()
        name = uname()
        r.login(name)
        r.send_json(type="join", room=room)
        r.recv_json()
        a.wait("event", event="join", user=name)
        frame = RawWS.frame(1, json.dumps({"type": "msg", "room": room, "text": "never finished"}).encode())
        r.sock.sendall(frame[: len(frame) // 2])
        r.close()                                       # half a frame, then gone
        a.wait("event", event="leave", user=name)
        a.say(room, "server is fine")
        self.assertEqual(a.wait("msg")["text"], "server is fine")
        a.close()

    def test_disconnect_during_handshake(self):
        for _ in range(5):
            r = RawWS(handshake=False)
            r.sock.sendall(b"GET / HTTP/1.1\r\nUpgrade: web")
            r.abort()
        Client().close()

    def test_connection_churn_leaves_no_leftovers(self):
        for _ in range(40):
            c = Client()
            c.join(uname("churn"))
            c.close()
        time.sleep(0.5)
        probe = Client()
        probe.send(type="rooms")
        leftovers = [x for x in probe.wait("rooms")["rooms"].split(",") if x.startswith("churn")]
        self.assertEqual(leftovers, [])                 # every empty room was deleted
        probe.close()


class TestRateLimit(unittest.TestCase):
    def test_flooding_is_throttled_then_disconnected(self):
        room = uname("flood")
        victim, spammer = Client(), Client()
        victim.join(room); spammer.join(room)
        spammer.drain(0.2)
        limited = 0
        for _ in range(200):
            try:
                spammer.say(room, "spam")
            except (websocket.WebSocketException, OSError):
                break
        code = None
        deadline = time.time() + 5
        spammer.ws.settimeout(1)
        while time.time() < deadline:
            try:
                opcode, frame = spammer.ws.recv_data_frame(True)
            except websocket.WebSocketTimeoutException:
                continue
            except (websocket.WebSocketConnectionClosedException, OSError):
                break
            if opcode == websocket.ABNF.OPCODE_TEXT and b"rate_limited" in frame.data:
                limited += 1
            if opcode == websocket.ABNF.OPCODE_CLOSE:
                code = struct.unpack("!H", frame.data[:2])[0]
                break
        self.assertGreater(limited, 0)
        self.assertEqual(code, 1008)                    # policy violation
        victim.say(room, "I am not affected")           # well-behaved clients are fine
        self.assertEqual(victim.wait("msg", text="I am not affected")["from"], victim.name)
        victim.close(); spammer.close()

    def test_normal_pace_is_never_limited(self):
        room = uname("pace")
        c = Client()
        c.join(room)
        for i in range(15):                             # 5 msgs/s sustained is allowed
            c.say(room, f"m{i}")
            time.sleep(0.25)
        msgs = [m for m in c.drain(0.5) if m["type"] == "msg"]
        errors = [m for m in c.drain(0.1) if m["type"] == "error"]
        self.assertEqual(len(msgs), 15)
        self.assertEqual(errors, [])
        c.close()


class TestConcurrency(unittest.TestCase):
    def test_many_clients_chatting_at_once(self):
        n_clients, per_client = 30, 7
        room = uname("busy")
        clients = [Client() for _ in range(n_clients)]
        for c in clients:
            c.join(room)
        for c in clients:
            c.drain(0.1)
        expected = {(c.name, i) for c in clients for i in range(per_client)}
        barrier = threading.Barrier(n_clients)
        received = {}
        errors = []

        def worker(c):
            try:
                barrier.wait(10)
                for i in range(per_client):
                    c.say(room, f"{c.name}:{i}")
                got = set()
                deadline = time.time() + 20
                while len(got) < len(expected) and time.time() < deadline:
                    m = c.recv(5)
                    if m["type"] == "msg":
                        who, _, idx = m["text"].partition(":")
                        assert m["from"] == who, "sender field does not match text"
                        got.add((who, int(idx)))
                    elif m["type"] == "error":
                        raise AssertionError(f"unexpected error {m}")
                received[c.name] = got
            except Exception as exc:                    # noqa: BLE001
                errors.append(f"{c.name}: {exc!r}")

        threads = [threading.Thread(target=worker, args=(c,)) for c in clients]
        for t in threads:
            t.start()
        for t in threads:
            t.join(40)
        self.assertEqual(errors, [])
        for name, got in received.items():
            self.assertEqual(got, expected, f"{name} missed or corrupted messages")
        for c in clients:
            c.close()

    def test_simultaneous_login_of_same_name_admits_exactly_one(self):
        name = uname("race")
        results = []
        barrier = threading.Barrier(12)
        finished = threading.Barrier(12)        # winners must stay connected until all are done

        def attempt():
            c = Client(name=name, login=False)
            barrier.wait(5)
            c.send(type="login", user=name)
            m = c.recv(5)
            results.append(m["type"])
            finished.wait(10)
            c.close()

        ts = [threading.Thread(target=attempt) for _ in range(12)]
        for t in ts: t.start()
        for t in ts: t.join(15)
        self.assertEqual(results.count("login_ok"), 1)
        self.assertEqual(results.count("error"), 11)

    def test_concurrent_join_leave_churn(self):
        room = uname("churn")
        stop = time.time() + 3
        errors = []

        def churner():
            try:
                c = Client()
                while time.time() < stop:
                    c.send(type="join", room=room)
                    c.send(type="msg", room=room, text="x")
                    c.send(type="leave", room=room)
                    time.sleep(0.25)
                    c.drain(0.01)
                c.close()
            except Exception as exc:                    # noqa: BLE001
                errors.append(repr(exc))

        ts = [threading.Thread(target=churner) for _ in range(10)]
        for t in ts: t.start()
        for t in ts: t.join(15)
        self.assertEqual(errors, [])
        Client().close()                                # server still healthy


class TestServerLifecycle(unittest.TestCase):
    def test_startup_and_graceful_shutdown_closes_clients_with_1001(self):
        srv = Server()
        clients = [Client(srv) for _ in range(3)]
        for c in clients:
            c.join("lobby")
        t0 = time.time()
        code = srv.stop()
        self.assertEqual(code, 0, srv.log())
        self.assertLess(time.time() - t0, 8)
        for c in clients:
            self.assertEqual(c.close_code(), 1001)      # "going away"
            c.close()
        with self.assertRaises(OSError):                # listening socket is gone
            socket.create_connection(("127.0.0.1", srv.port), timeout=1)
        log = srv.log()
        self.assertIn("server stopped", log)
        self.assertNotIn("did not stop in time", log)

    def test_shutdown_with_no_clients(self):
        srv = Server()
        self.assertEqual(srv.stop(), 0)

    def test_shutdown_while_a_client_is_mid_handshake(self):
        srv = Server()
        r = RawWS(srv, handshake=False)
        r.sock.sendall(b"GET / HT")
        self.assertEqual(srv.stop(), 0, srv.log())
        r.close()

    def test_server_full_rejects_extra_connections(self):
        srv = Server()
        members = [Client(srv) for _ in range(64)]      # MAX_CLIENTS
        extra = RawWS(srv, handshake=False)
        extra.sock.settimeout(3)
        data = extra.sock.recv(200)
        self.assertTrue(data.startswith(b"HTTP/1.1 503"), data)
        extra.close()
        members.pop().close()                           # free one slot
        time.sleep(0.8)
        Client(srv).close()
        for m in members:
            m.close()
        self.assertEqual(srv.stop(), 0)

    def test_port_already_in_use_is_reported(self):
        blocker = socket.socket()
        blocker.bind(("127.0.0.1", 0))
        blocker.listen(1)
        port = blocker.getsockname()[1]
        prefix = shlex.split(os.environ.get("WSCHAT_PREFIX", ""))
        proc = subprocess.run(prefix + [SERVER_EXE, "-p", str(port), "-b", "127.0.0.1"],
                              capture_output=True, timeout=20, stdin=subprocess.DEVNULL)
        blocker.close()
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn(b"bind()", proc.stdout + proc.stderr)

    def test_log_file_option(self):
        path = tempfile.NamedTemporaryFile(suffix=".log", delete=False).name
        srv = Server(["-l", path])
        Client(srv).close()
        srv.stop()
        with open(path, errors="replace") as f:
            text = f.read()
        self.assertIn("listening on", text)
        self.assertIn("connected from", text)
        self.assertIn("server stopped", text)

    def test_log_cannot_be_forged_with_control_characters(self):
        srv = Server(["-v"])
        c = Client(srv, name="forger")
        c.join("logtest")
        c.say("logtest", "line one\nFAKE [ERROR] injected line")
        c.wait("msg")
        c.close()
        time.sleep(0.3)
        srv.stop()
        self.assertNotIn("\nFAKE [ERROR]", srv.log())


class TestGuiConnectionLayer(unittest.TestCase):
    """The GUI's networking class (gui/chat_connection.py) against the real C server."""

    @staticmethod
    def collect(conn, wanted_kind, timeout=4, pred=lambda d: True):
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                gen, kind, data = conn.events.get(timeout=0.2)
            except Exception:                           # queue.Empty
                continue
            if gen == conn.generation and kind == wanted_kind and pred(data):
                return data
        raise AssertionError(f"no {wanted_kind} event")

    def test_connect_login_chat_disconnect_reconnect(self):
        sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "gui"))
        from chat_connection import ChatConnection
        name, room = uname("gui"), uname("guiroom")
        conn = ChatConnection()
        conn.connect(SERVER.url, name)
        self.collect(conn, "connected")
        self.collect(conn, "message", pred=lambda m: m["type"] == "login_ok")
        self.assertTrue(conn.send(type="join", room=room))
        self.collect(conn, "message", pred=lambda m: m["type"] == "event" and m["event"] == "join")
        conn.send(type="msg", room=room, text="from the gui layer")
        got = self.collect(conn, "message", pred=lambda m: m["type"] == "msg")
        self.assertEqual(got["text"], "from the gui layer")
        conn.close()
        self.assertEqual(self.collect(conn, "closed"), "Disconnected")
        self.assertFalse(conn.send(type="rooms"))       # no connection -> False, no exception
        time.sleep(0.4)
        conn.connect(SERVER.url, name)                  # same name is free again
        self.collect(conn, "message", pred=lambda m: m["type"] == "login_ok")
        conn.close()

    def test_unreachable_server_reports_closed(self):
        sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "gui"))
        from chat_connection import ChatConnection
        conn = ChatConnection()
        conn.connect(f"ws://127.0.0.1:{free_port()}", "nobody")
        self.assertIn("Cannot connect", self.collect(conn, "closed", timeout=8))

    def test_server_shutdown_is_reported_to_gui(self):
        sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "gui"))
        from chat_connection import ChatConnection
        srv = Server()
        conn = ChatConnection()
        conn.connect(srv.url, uname("gui"))
        self.collect(conn, "message", pred=lambda m: m["type"] == "login_ok")
        srv.stop()
        self.assertIn("lost", self.collect(conn, "closed", timeout=8).lower())


@unittest.skipUnless(SLOW, "set WSCHAT_SLOW=1 to run the 30-60 s heartbeat tests")
class TestHeartbeat(unittest.TestCase):
    def test_idle_client_gets_ping_and_silent_client_is_dropped(self):
        r = RawWS()
        r.login(uname())
        t0 = time.time()
        f = r.recv_frame(40)                            # server pings after ~30 s of silence
        self.assertEqual(f[0], 9)
        self.assertGreater(time.time() - t0, 25)
        self.assertIsNone(r.recv_frame(25) and None)    # we never answer ...
        deadline = time.time() + 20
        closed = False
        while time.time() < deadline:                   # ... so it is dropped at ~45 s
            try:
                if r.sock.recv(10) == b"":
                    closed = True
                    break
            except socket.timeout:
                continue
            except OSError:
                closed = True
                break
        self.assertTrue(closed)
        r.close()


def main():
    global SERVER_EXE
    args = [a for a in sys.argv[1:] if not a.startswith("-")]
    exe = os.environ.get("WSCHAT_SERVER") or (args[0] if args else None)
    if exe and exe in sys.argv:
        sys.argv.remove(exe)
    if not exe:
        for guess in ("build/Release/wschat_server.exe", "build/Debug/wschat_server.exe",
                      "build/wschat_server.exe", "build-mingw/wschat_server.exe"):
            if os.path.exists(guess):
                exe = guess
                break
    if not exe or not os.path.exists(exe):
        sys.exit("Server executable not found. Usage: python tests/test_integration.py <path-to-wschat_server>")
    SERVER_EXE = os.path.abspath(exe)
    unittest.main(verbosity=2)


if __name__ == "__main__":
    main()
