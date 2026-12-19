#!/usr/bin/env python3
"""
load_test.py - measures concurrent connections and message throughput.

What it does
  1. Opens N WebSocket clients at the same time (measures connect+login time).
  2. Spreads them over R rooms; every client sends M messages at a polite pace
     (below the server's token-bucket limit of 5 msg/s).
  3. Every message is broadcast to its whole room, so each client must receive
     (clients_in_room * M) messages. The tool counts every one of them.
  4. Latency = time from "send" until the sender sees its OWN message come
     back from the server (same clock, so no clock-sync problem).

Usage (server must already be running):
    python tests\\load_test.py --url ws://localhost:9001 --clients 50 --rooms 5 --messages 20
"""
import argparse
import json
import statistics
import threading
import time

import websocket  # pip install websocket-client


def percentile(values, p):
    if not values:
        return float("nan")
    values = sorted(values)
    return values[min(len(values) - 1, int(round(p / 100 * (len(values) - 1))))]


def worker(idx, args, room, expected_in_room, start_barrier, results):
    name = f"load{idx:04d}"
    r = {"name": name, "connect": None, "sent": 0, "received": 0, "lat": [], "error": None}
    results[idx] = r
    try:
        t0 = time.perf_counter()
        ws = websocket.create_connection(args.url, timeout=10)
        ws.send(json.dumps({"type": "login", "user": name}))
        while json.loads(ws.recv()).get("type") != "login_ok":
            pass
        ws.send(json.dumps({"type": "join", "room": room}))
        while True:                                 # wait until the server confirms OUR join, otherwise a
            m = json.loads(ws.recv())               # message sent just before it would arrive as "history"
            if m.get("type") == "event" and m.get("event") == "join" and m.get("user") == name:
                break
        r["connect"] = time.perf_counter() - t0
        start_barrier.wait(60)                      # everybody joined: start together
        ws.settimeout(0.01)
        want = expected_in_room * args.messages
        interval = 1.0 / args.rate
        next_send = time.perf_counter()
        sent_at = {}
        deadline = time.perf_counter() + args.messages * interval + args.drain
        while time.perf_counter() < deadline and (r["sent"] < args.messages or r["received"] < want):
            now = time.perf_counter()
            if r["sent"] < args.messages and now >= next_send:
                seq = r["sent"]
                sent_at[seq] = now
                ws.send(json.dumps({"type": "msg", "room": room, "text": f"{name}|{seq}"}))
                r["sent"] += 1
                next_send += interval
            try:
                m = json.loads(ws.recv())
            except websocket.WebSocketTimeoutException:
                continue
            if m.get("type") == "msg" and not m.get("hist"):
                r["received"] += 1
                who, _, seq = m["text"].partition("|")
                if who == name:
                    r["lat"].append((time.perf_counter() - sent_at[int(seq)]) * 1000)
            elif m.get("type") == "error":
                r["error"] = m.get("code")
        r["want"] = want
        ws.close()
    except Exception as exc:                        # noqa: BLE001
        r["error"] = repr(exc)
        try:
            start_barrier.abort()
        except Exception:                           # noqa: BLE001
            pass


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--url", default="ws://localhost:9001")
    ap.add_argument("--clients", type=int, default=50, help="concurrent connections (server max is 64)")
    ap.add_argument("--rooms", type=int, default=5)
    ap.add_argument("--messages", type=int, default=20, help="messages sent by each client")
    ap.add_argument("--rate", type=float, default=4.0, help="messages/second per client (limit is 5)")
    ap.add_argument("--drain", type=float, default=5.0, help="extra seconds to wait for deliveries")
    args = ap.parse_args()

    rooms = [f"load_room{i}" for i in range(args.rooms)]
    per_room = {}
    for i in range(args.clients):
        per_room[rooms[i % args.rooms]] = per_room.get(rooms[i % args.rooms], 0) + 1

    results = [None] * args.clients
    barrier = threading.Barrier(args.clients)
    threads = []
    t_start = time.perf_counter()
    for i in range(args.clients):
        room = rooms[i % args.rooms]
        t = threading.Thread(target=worker, args=(i, args, room, per_room[room], barrier, results))
        t.start()
        threads.append(t)
    for t in threads:
        t.join()
    wall = time.perf_counter() - t_start

    ok = [r for r in results if r and r["connect"] is not None]
    failed = args.clients - len(ok)
    sent = sum(r["sent"] for r in ok)
    received = sum(r["received"] for r in ok)
    wanted = sum(r.get("want", 0) for r in ok)
    lat = [x for r in ok for x in r["lat"]]
    conn = [r["connect"] * 1000 for r in ok]
    errors = sorted({r["error"] for r in results if r and r["error"]})

    print("=" * 56)
    print(f" clients requested / connected : {args.clients} / {len(ok)}  (failed: {failed})")
    print(f" rooms                         : {args.rooms}")
    print(f" connect+login  mean / p95 / max: {statistics.mean(conn):.1f} / {percentile(conn, 95):.1f} / {max(conn):.1f} ms")
    print(f" messages sent                 : {sent}")
    print(f" deliveries received / expected: {received} / {wanted}  ({100 * received / max(1, wanted):.2f} %)")
    print(f" throughput (deliveries/s)     : {received / wall:.0f}")
    print(f" round-trip latency p50/p95/max : {percentile(lat, 50):.1f} / {percentile(lat, 95):.1f} / {max(lat) if lat else float('nan'):.1f} ms")
    print(f" wall-clock time               : {wall:.1f} s")
    print(f" errors reported               : {errors or 'none'}")
    print("=" * 56)
    raise SystemExit(0 if failed == 0 and received == wanted and not errors else 1)


if __name__ == "__main__":
    main()
