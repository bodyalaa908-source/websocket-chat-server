"""
chat_connection.py - the network half of the GUI client (no Tkinter in here).

A background thread owns the WebSocket and receives messages; everything it
learns is put into a thread-safe queue as (generation, kind, data) tuples.
The Tkinter window polls that queue from its own thread - widgets must only
ever be touched by the GUI thread, which is why we use a queue.

Event kinds:
    "connected"  data=None            WebSocket handshake finished, login sent
    "message"    data=dict            one decoded JSON message from the server
    "closed"     data=str             connection ended (reason for the user)
"""
import json
import queue
import threading

import websocket  # pip install websocket-client


class ChatConnection:
    def __init__(self):
        self.events = queue.Queue()
        self.generation = 0            # bumped on every connect(); stale events are ignored
        self._ws = None
        self._thread = None
        self._stop = threading.Event()
        self._send_lock = threading.Lock()
        self._closed_reported = False

    # ---------------------------------------------------------------- public
    def connect(self, url, username):
        self.close()
        self.generation += 1
        self._stop = threading.Event()
        self._closed_reported = False
        self._thread = threading.Thread(
            target=self._run, args=(self.generation, self._stop, url, username), daemon=True)
        self._thread.start()

    def send(self, **obj):
        """Sends one JSON command. Returns False if there is no usable connection."""
        ws = self._ws
        if ws is None:
            return False
        try:
            with self._send_lock:
                ws.send(json.dumps(obj))
            return True
        except (websocket.WebSocketException, OSError) as exc:
            self._report_closed(self.generation, f"Send failed: {exc}")
            return False

    def close(self):
        self._stop.set()
        ws, self._ws = self._ws, None
        if ws is not None:
            try:
                ws.close()                  # sends a proper close frame
            except Exception:               # noqa: BLE001 - already broken is fine
                pass

    @property
    def connected(self):
        return self._ws is not None

    # --------------------------------------------------------------- private
    def _put(self, gen, kind, data=None):
        self.events.put((gen, kind, data))

    def _report_closed(self, gen, reason):
        if not self._closed_reported and gen == self.generation:
            self._closed_reported = True
            self._put(gen, "closed", reason)

    def _run(self, gen, stop, url, username):
        try:
            ws = websocket.create_connection(url, timeout=5)
        except (websocket.WebSocketException, OSError, ValueError) as exc:
            self._report_closed(gen, f"Cannot connect to {url}: {exc}")
            return
        if stop.is_set():
            ws.close()
            return
        self._ws = ws
        try:
            ws.send(json.dumps({"type": "login", "user": username}))
            ws.settimeout(1)                # wake up once a second to notice stop requests
            self._put(gen, "connected")
            while not stop.is_set():
                try:
                    raw = ws.recv()         # pings are answered automatically by the library
                except websocket.WebSocketTimeoutException:
                    continue
                if not raw:
                    raise websocket.WebSocketConnectionClosedException("server closed the connection")
                try:
                    self._put(gen, "message", json.loads(raw))
                except ValueError:
                    pass                    # ignore anything that is not JSON
            self._report_closed(gen, "Disconnected")
        except (websocket.WebSocketException, OSError) as exc:
            if stop.is_set():
                self._report_closed(gen, "Disconnected")
            else:
                self._report_closed(gen, f"Connection lost: {exc}")
        finally:
            if self._ws is ws:
                self._ws = None
            try:
                ws.close()
            except Exception:               # noqa: BLE001
                pass
