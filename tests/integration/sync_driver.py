#!/usr/bin/env python3
"""Drives tests/integration/sync.sh: <api base>. Instance sync over a real WebSocket (SPECIFICATION.md §14.3):
426 to a plain GET, hello, sub and its snapshot, ticks at 25/s, a write's change before the ticks that carry its rev,
an out-of-turn tick after a transport command, a resume with since, entry and tag ids, the plain read, pings, the
connection cap (4005), a message it cannot use (4000), and a client with a small receive window that stops reading
for longer than a ping interval (no 4003, no backlog of ticks)."""

import base64
import json
import os
import socket
import struct
import sys
import time
import urllib.error
import urllib.request

API = sys.argv[1]
HOST, PORT = API.split("//")[1].split(":")
PORT = int(PORT)


def request(path, method="GET", body=None):
    data = None if body is None else json.dumps(body).encode()
    req = urllib.request.Request(API + path, data=data, method=method, headers={"content-type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=5) as response:
            text = response.read().decode()
            return response.status, (json.loads(text) if text else None)
    except urllib.error.HTTPError as error:
        text = error.read().decode()
        return error.code, (json.loads(text) if text else None)


class Socket:
    """A WebSocket client: masked text frames out, pings answered, messages as JSON."""

    def __init__(self, answer_pings=True, rcvbuf=None):
        if rcvbuf is None:
            self.sock = socket.create_connection((HOST, PORT), timeout=5)
        else:
            # Set before it connects, so the window it offers stays small.
            self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
            self.sock.settimeout(5)
            self.sock.connect((HOST, PORT))
        key = base64.b64encode(os.urandom(16)).decode()
        self.sock.sendall(
            (
                f"GET /api/v2/sync HTTP/1.1\r\nHost: {HOST}:{PORT}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n"
            ).encode()
        )
        head = b""
        while b"\r\n\r\n" not in head:
            chunk = self.sock.recv(1)
            if not chunk:
                raise AssertionError("closed during the handshake")
            head += chunk
        assert head.startswith(b"HTTP/1.1 101"), head
        self.buffer = b""
        self.answer_pings = answer_pings
        self.close_code = None
        self.pings = 0

    def send(self, message):
        payload = json.dumps(message).encode() if not isinstance(message, (bytes, str)) else (message.encode() if isinstance(message, str) else message)
        self.frame(0x1, payload)

    def frame(self, opcode, payload):
        mask = os.urandom(4)
        head = bytes([0x80 | opcode])
        if len(payload) < 126:
            head += bytes([0x80 | len(payload)])
        elif len(payload) < 65536:
            head += bytes([0x80 | 126]) + struct.pack(">H", len(payload))
        else:
            head += bytes([0x80 | 127]) + struct.pack(">Q", len(payload))
        self.sock.sendall(head + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(payload)))

    def _read(self, n, deadline):
        while len(self.buffer) < n:
            self.sock.settimeout(max(0.01, deadline - time.monotonic()))
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError
            self.buffer += chunk
        out, self.buffer = self.buffer[:n], self.buffer[n:]
        return out

    def next(self, timeout=2.0):
        """The next text message as JSON; None at the server's close."""
        deadline = time.monotonic() + timeout
        while True:
            b0, b1 = self._read(2, deadline)
            length = b1 & 0x7F
            if length == 126:
                length = struct.unpack(">H", self._read(2, deadline))[0]
            elif length == 127:
                length = struct.unpack(">Q", self._read(8, deadline))[0]
            payload = self._read(length, deadline)
            opcode = b0 & 0x0F
            if opcode == 0x9:
                self.pings += 1
                if self.answer_pings:
                    self.frame(0xA, payload)
                continue
            if opcode == 0x8:
                self.close_code = struct.unpack(">H", payload[:2])[0] if len(payload) >= 2 else 1005
                return None
            if opcode == 0x1:
                return json.loads(payload)

    def next_of(self, kind, timeout=2.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            message = self.next(deadline - time.monotonic())
            if message is None:
                raise AssertionError(f"closed ({self.close_code}) waiting for {kind}")
            if message["t"] == kind:
                return message
        raise AssertionError(f"no {kind} within {timeout} s")

    def close(self):
        try:
            self.frame(0x8, struct.pack(">H", 1000))
        except OSError:
            pass
        self.sock.close()


def check(condition, what):
    if not condition:
        raise AssertionError(what)


# 1. A plain GET: 426 and the protocols spoken.
status, body = request("/api/v2/sync")
check(status == 426 and body == {"proto": [1]}, f"plain GET: {status} {body}")

# 2. hello, then sub: the snapshot of every collection.
ws = Socket()
hello = ws.next()
check(hello["t"] == "hello" and hello["proto"] == 1, hello)
check(hello["server"].startswith("mxl-replay 1.8.7-lm."), hello["server"])
check(hello["collections"] == ["config", "channels", "cameras", "operators", "clips", "playlists", "tags", "marks", "audio"], hello["collections"])
check(list(hello["motion"]) == ["channels", "cameras", "meters", "picks", "stats", "storage"], hello["motion"].keys())
check(hello["motion"]["channels"]["hz"] == 25 and len(hello["motion"]["channels"]["cols"]) == 14, hello["motion"]["channels"])
check(hello["motion"]["channels"]["advance"]["pos_ns"] == {"rate": "pos_rate", "min": "pos_min_ns", "max": "pos_max_ns"}, hello["motion"]["channels"])
check(hello["ring_ms"] == 10000 and hello["idle_ms"] == 500, hello)
epoch = hello["epoch"]
ws.send({"t": "sub", "proto": 1, "motion": {"channels": {}}, "agent": "sync_driver"})
snapshot = ws.next_of("snapshot")
check(snapshot["epoch"] == epoch, snapshot["epoch"])
state = snapshot["state"]
check(sorted(state) == sorted(hello["collections"]), state.keys())
check([c["id"] for c in state["channels"]] == [1, 2], state["channels"])
check(all(t["id"].startswith("tag-") and t["pos"] == i for i, t in enumerate(sorted(state["tags"], key=lambda t: t["pos"]))), state["tags"])
rev = snapshot["rev"]

# 3. Ticks at 25/s, a row per channel with the id and 14 columns.
ticks = 0
began = time.monotonic()
while time.monotonic() - began < 1.0:
    tick = ws.next_of("tick")
    check(tick["rev"] >= rev, tick)
    rows = tick["s"].get("channels")
    if rows:
        ticks += 1
        check(all(len(row) == 15 for row in rows), rows)
check(20 <= ticks <= 28, f"{ticks} ticks in a second")

# 4. A write: its change (the next rev), then ticks carrying that rev; the plain read agrees.
status, mark = request("/api/v2/marks", "POST", {"channel": 1, "name": "sync"})
check(status in (200, 201), (status, mark))
change = ws.next_of("change")
check(change["rev"] == rev + 1, (change["rev"], rev))
check(any(op["c"] == "marks" and op["op"] == "put" for op in change["ops"]), change["ops"])
rev = change["rev"]
tick = ws.next_of("tick")
check(tick["rev"] == rev, (tick["rev"], rev))
status, read = request("/api/v2/state?c=marks&motion=channels")
check(status == 200 and read["epoch"] == epoch and read["rev"] >= rev, read)
check(list(read["state"]) == ["marks"] and read["motion"]["channels"]["cols"][0] == "pos_ns", read)
status, one = request("/api/v2/state/channels/1")
check(status == 200 and one["entity"]["id"] == 1, one)

# 5. A transport command: the change first, then a tick out of turn with that channel's row (paused: rate 0).
status, _ = request("/api/v2/channels/1/transport", "POST", {"command": "pause"})
check(status == 200, status)
change = ws.next_of("change")
check(change["rev"] == rev + 1 and any(op["c"] == "channels" and op["id"] == 1 for op in change["ops"]), change)
rev = change["rev"]
for _ in range(50):
    tick = ws.next_of("tick")
    if tick.get("oot"):
        break
check(tick.get("oot") is True and tick["rev"] >= rev, tick)
row = [r for r in tick["s"]["channels"] if r[0] == 1][0]
check(row[2] == 0, row)

# 6. A clip with a tag and a playlist: tag ids on the clip, entry ids on the playlist.
request("/api/v2/channels/1/transport", "POST", {"command": "live"})
time.sleep(0.3)
for which in ("in",):
    request("/api/v2/channels/1/marks", "POST", {"which": which})
time.sleep(0.3)
request("/api/v2/channels/1/marks", "POST", {"which": "out"})
status, clip = request("/api/v2/clips", "POST", {"channel": 1, "tag_ids": ["tag-1"]})
check(status == 201, (status, clip))
status, tagged = request(f"/api/v2/clips/{clip['id']}/tags", "POST", {"name": "Brand new"})
check(status == 200, (status, tagged))
status, playlist = request("/api/v2/playlists", "POST", {"name": "p", "entries": [{"clip_id": clip["id"]}, {"clip_id": clip["id"]}]})
check(status == 201, (status, playlist))
deadline = time.monotonic() + 3
seen_clip = seen_playlist = None
while time.monotonic() < deadline and not (seen_clip and len(seen_clip["tags"]) == 2 and seen_playlist):
    message = ws.next_of("change")
    rev = message["rev"]
    for op in message["ops"]:
        if op["c"] == "clips" and op["id"] == clip["id"] and op["op"] == "put":
            seen_clip = op["v"]
        if op["c"] == "clips" and op["id"] == clip["id"] and op["op"] == "patch" and seen_clip:
            seen_clip.update(op["set"])
        if op["c"] == "playlists" and op["id"] == playlist["id"] and op["op"] == "put":
            seen_playlist = op["v"]
check(seen_clip and all(t.startswith("tag-") for t in seen_clip["tags"]) and len(seen_clip["tags"]) == 2, seen_clip)
check(seen_playlist and [e["id"][:2] for e in seen_playlist["entries"]] == ["e-", "e-"], seen_playlist)
check(len({e["id"] for e in seen_playlist["entries"]}) == 2 and all(e["rev"] == seen_playlist["rev"] for e in seen_playlist["entries"]), seen_playlist)

# 7. Away and back within the ring: the changes since.
ws.close()
request("/api/v2/marks", "POST", {"channel": 1, "name": "while away"})
ws = Socket()
ws.next_of("hello")
ws.send({"t": "sub", "proto": 1, "since": {"epoch": epoch, "rev": rev}})
changes = ws.next_of("changes")
check(changes["from"] == rev and changes["to"] > rev and any(op["c"] == "marks" for op in changes["ops"]), changes)
# A rev the ring never had: a snapshot.
other = Socket()
other.next_of("hello")
other.send({"t": "sub", "proto": 1, "since": {"epoch": epoch, "rev": 10**9}})
other.next_of("snapshot")
other.close()

# 8. A message it cannot use: an error, then 4000.
bad = Socket()
bad.next_of("hello")
bad.send({"t": "nonsense"})
error = bad.next_of("error")
check(error["code"] == "bad_message", error)
check(bad.next() is None and bad.close_code == 4000, bad.close_code)

# 9. 32 connections at most: the 33rd is closed with 4005 (ws is one of the 32).
extra = []
for _ in range(31):
    s = Socket()
    s.next_of("hello")
    extra.append(s)
over = Socket()
message = over.next()
while message is not None and message["t"] != "error":
    message = over.next()
check(message is not None and message["code"] == "too_many", message)
check(over.next() is None and over.close_code == 4005, over.close_code)
for s in extra:
    s.close()

# 10. Pings every 5 s, answered by the client: it stays.
began = time.monotonic()
while ws.pings == 0 and time.monotonic() - began < 7:
    ws.next(1.0)
check(ws.pings >= 1, "no ping within 7 s")
check(ws.next_of("tick", 1.0)["t"] == "tick", "ticks stopped after the ping")
ws.close()

# 11. A client with a 4 KiB receive window and every stream that reads nothing for 5.5 s (past a ping), then reads:
# not closed (its pong is due a ping interval after the ping went out, and the ping goes ahead of what is queued), and
# no backlog of the ticks taken meanwhile (one pending tick; the socket keeps little unsent). Before 1.8.7-lm.17 it
# got every tick of those 5.5 s (about 140) first, and a ping behind them could close it with 4003.
slow = Socket(rcvbuf=4096)
hello = slow.next_of("hello")
slow.send({"t": "sub", "proto": 1, "motion": {name: {} for name in hello["motion"]}, "agent": "sync_driver slow"})
slow.next_of("snapshot")
offset = None
began = time.monotonic()
while time.monotonic() - began < 1.0:
    tick = slow.next_of("tick")
    seen = tick["tai_ns"] - time.time_ns()
    offset = seen if offset is None else max(offset, seen)
time.sleep(5.5)
resumed = time.time_ns() + offset
stale = fresh = 0
pings = slow.pings
began = time.monotonic()
while time.monotonic() - began < 8.0:
    message = slow.next(2.0)
    check(message is not None, f"the slow client was closed ({slow.close_code}) after {stale} stale and {fresh} fresh ticks")
    if message["t"] == "tick":
        if message["tai_ns"] < resumed - 500_000_000:
            stale += 1
        else:
            fresh += 1
check(slow.pings > pings, "no ping while the slow client read again")
check(stale <= 40, f"{stale} ticks older than the pause came first (one pending tick per connection)")
check(fresh >= 150, f"{fresh} fresh ticks in 8 s")
print(f"slow client: {stale} stale ticks after 5.5 s without reading, {fresh} fresh")
slow.close()
print("sync driver ok")
