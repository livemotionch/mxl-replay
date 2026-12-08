#!/usr/bin/env python3
"""Drives tests/integration/v2.sh: <api base>. The v2 commands (SPECIFICATION.md §14.8, §14.9) over HTTP while a client
follows /api/v2/sync: every answer is {epoch, rev[, …]}, and its change arrives on the socket with that rev (the client
shows the write once it applied rev >= the answer's); transport commands tick out of turn; if_rev 409 with current;
errors with epoch and rev; an import closes the old epoch (4006)."""

import base64
import io
import json
import os
import socket
import struct
import sys
import time
import urllib.error
import urllib.request
import wave

API = sys.argv[1]
HOST, PORT = API.split("//")[1].split(":")
PORT = int(PORT)


def request(path, method="GET", body=None, raw=None, query=""):
    data = raw if raw is not None else (None if body is None else json.dumps(body).encode())
    url = API + "/api/v2" + path + (("?" + query) if query else "")
    req = urllib.request.Request(url, data=data, method=method, headers={"content-type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=10) as response:
            text = response.read().decode()
            return response.status, (json.loads(text) if text else None)
    except urllib.error.HTTPError as error:
        text = error.read().decode()
        return error.code, (json.loads(text) if text else None)


class Socket:
    """A WebSocket client: masked text frames out, pings answered, messages as JSON."""

    def __init__(self):
        self.sock = socket.create_connection((HOST, PORT), timeout=5)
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
        self.close_code = None

    def send(self, message):
        self.frame(0x1, json.dumps(message).encode())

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
                self.frame(0xA, payload)
                continue
            if opcode == 0x8:
                self.close_code = struct.unpack(">H", payload[:2])[0] if len(payload) >= 2 else 1005
                return None
            if opcode == 0x1:
                return json.loads(payload)

    def close(self):
        try:
            self.frame(0x8, struct.pack(">H", 1000))
        except OSError:
            pass
        self.sock.close()


def check(condition, what):
    if not condition:
        raise AssertionError(what)


class Client:
    """A client's view, as the widget SDK keeps it: the snapshot, then every change applied in rev order."""

    def __init__(self):
        self.ws = Socket()
        hello = self.ws.next()
        check(hello["t"] == "hello", hello)
        self.epoch = hello["epoch"]
        self.ws.send({"t": "sub", "proto": 1, "motion": {"channels": {}}, "agent": "v2_driver"})
        while True:
            message = self.ws.next()
            if message["t"] == "snapshot":
                break
        self.rev = message["rev"]
        self.state = {c: {str(e["id"]): e for e in entities} for c, entities in message["state"].items()}
        self.oot = []  # the out-of-turn ticks seen: (rev, rows)
        self.ticks = []

    def apply(self, message):
        check(message["rev"] == self.rev + 1, f"change {message['rev']} after {self.rev}")
        for op in message["ops"]:
            entities = self.state.setdefault(op["c"], {})
            key = str(op["id"])
            if op["op"] == "put":
                entities[key] = op["v"]
            elif op["op"] == "del":
                check(entities.pop(key, None) is not None, f"del of {key} it does not have")
            else:
                check(key in entities, f"patch of {op['c']}/{key} it does not have")
                entities[key].update(op["set"])
                entities[key]["rev"] = op["rev"]
        self.rev = message["rev"]

    def until(self, rev, timeout=3.0):
        """Reads until the change of `rev` is applied (ticks are kept)."""
        deadline = time.monotonic() + timeout
        while self.rev < rev:
            check(time.monotonic() < deadline, f"no change of rev {rev} within {timeout} s (at {self.rev})")
            message = self.ws.next(deadline - time.monotonic())
            check(message is not None, f"closed ({self.ws.close_code}) waiting for rev {rev}")
            if message["t"] == "change":
                self.apply(message)
            elif message["t"] == "tick":
                self.ticks.append(message)
                if message.get("oot"):
                    self.oot.append(message)

    def oot_after(self, rev, channel, timeout=2.0):
        """An out-of-turn tick with `channel`'s row at or after `rev` (after its change)."""
        deadline = time.monotonic() + timeout
        while True:
            for tick in self.oot:
                if tick["rev"] >= rev and any(row[0] == channel for row in tick["s"].get("channels", [])):
                    return tick
            check(time.monotonic() < deadline, f"no out-of-turn tick for channel {channel} after rev {rev}")
            message = self.ws.next(deadline - time.monotonic())
            if message["t"] == "change":
                self.apply(message)
            elif message["t"] == "tick" and message.get("oot"):
                self.oot.append(message)

    def channel(self, n):
        return self.state["channels"][str(n)]


client = Client()
commands = 0


def command(method, path, body=None, expect=(200, 201), raw=None, query=""):
    """A v2 command: its answer has the epoch and a rev; its change is shown by the follower at that rev."""
    global commands
    status, answer = request(path, method, body, raw, query)
    check(status in expect, f"{method} {path}: {status} {answer}")
    check(isinstance(answer, dict) and answer.get("epoch") == client.epoch and isinstance(answer.get("rev"), int), answer)
    if status < 300:
        client.until(answer["rev"])
        commands += 1
    else:
        check("error" in answer and answer["error"]["code"], answer)
    return answer


# Positions in the buffer: the camera's newest frame (the motion read).
time.sleep(1.5)
status, read = request("/state", query="c=channels&motion=cameras")
check(status == 200, read)
newest = [row for row in read["motion"]["cameras"]["rows"] if row[0] == 1][0][2]
check(newest > 0, read["motion"]["cameras"])
second = 1_000_000_000
t0 = newest - second

# 1. A position: the channel leaves live (in the batch). IN, OUT with edit_clip: a new clip; the marks let go.
command("POST", "/channels/1/position", {"tai_ns": t0})
check(client.channel(1)["live"] is False, client.channel(1))
command("POST", "/channels/1/marks", {"which": "in"})
check(client.channel(1)["has_in"] is True, client.channel(1))
command("POST", "/channels/1/position", {"tai_ns": t0 + second // 2})
made = command("POST", "/channels/1/marks", {"which": "out", "edit_clip": True, "force": True})
check(made["did"] == "new" and made["clip_id"] in client.state["clips"], made)
clip = made["clip_id"]
check(client.channel(1)["has_in"] is False and client.channel(1)["has_out"] is False, client.channel(1))

# 2. Tags by id: made, on the clip by name and by id, 409 exists with current.
tag = command("POST", "/tags", {"name": "Integration"})["id"]
check(client.state["tags"][tag]["name"] == "Integration", client.state["tags"].get(tag))
exists = command("POST", "/tags", {"name": "integration"}, expect=(409,))
check(exists["error"]["code"] == "exists" and exists["current"]["id"] == tag, exists)
command("PUT", f"/clips/{clip}/tags/{tag}")
check(client.state["clips"][clip]["tags"] == [tag], client.state["clips"][clip])
made_tag = command("POST", f"/clips/{clip}/tags", {"name": "Fresh one"})
check(made_tag["id"] in client.state["tags"] and client.state["clips"][clip]["tags"] == [tag, made_tag["id"]], client.state["clips"][clip])

# 3. A playlist with entries; an entry first; an entry edit with if_rev (and a stale one: 409 changed, current).
playlist = command("POST", "/playlists", {"name": "Show", "entries": [{"clip_id": clip}, {"clip_id": clip}]})["id"]
check(len(client.state["playlists"][playlist]["entries"]) == 2, client.state["playlists"][playlist])
first = command("POST", f"/playlists/{playlist}/entries", {"clip_id": clip, "after": None})["id"]
entries = client.state["playlists"][playlist]["entries"]
check([e["id"] for e in entries][0] == first and len(entries) == 3, entries)
entry_rev = entries[0]["rev"]
command("PATCH", f"/playlists/{playlist}/entries/{first}", {"speed": 0.5, "if_rev": entry_rev})
entries = client.state["playlists"][playlist]["entries"]
check(entries[0]["speed"] == 0.5 and entries[0]["rev"] > entry_rev and entries[1]["rev"] < entries[0]["rev"], entries)
stale = command("PATCH", f"/playlists/{playlist}/entries/{first}", {"speed": 1, "if_rev": entry_rev}, expect=(409,))
check(stale["error"]["code"] == "changed" and stale["current"]["id"] == first and stale["current"]["speed"] == 0.5, stale)
bad = command("POST", "/playlists", {"name": "x", "if_rev": 1}, expect=(400,))
check(bad["error"]["code"] == "bad_request", bad)

# 4. Cue at an entry: cued, in the batch with the entry; a speed edit of the entry cues it again (out of turn).
cued = command("POST", "/channels/1/cue", {"playlist_id": playlist, "entry_id": first})
check(cued["shot"] == "cued" and client.channel(1)["shot"] == "cued" and client.channel(1)["entry"] == first, client.channel(1))
recue = command("PATCH", f"/playlists/{playlist}/entries/{first}", {"speed": 0.75})
client.oot_after(recue["rev"], 1)
check(client.channel(1)["shot"] == "cued", client.channel(1))

# 5. Transport: play, then a tick out of turn after its change (the row moving).
played = command("POST", "/channels/1/transport", {"command": "play"})
check(client.channel(1)["playing"] is True and client.channel(1)["shot"] == "playing", client.channel(1))
tick = client.oot_after(played["rev"], 1)
row = [r for r in tick["s"]["channels"] if r[0] == 1][0]
check(row[2] != 0, row)
paused = command("POST", "/channels/1/transport", {"command": "pause"})
row = [r for r in client.oot_after(paused["rev"], 1)["s"]["channels"] if r[0] == 1][0]
check(row[2] == 0, row)

# 6. Copy for this entry: the copy, the entry plays it, the channel cued on it again; one batch.
command("POST", "/channels/1/cue", {"playlist_id": playlist, "entry_id": first})
copy = command("POST", f"/playlists/{playlist}/entries/{first}/copy", {"channel": 1, "force": True})
check(copy["id"] in client.state["clips"] and client.state["clips"][copy["id"]]["name"].endswith("(Show)"), client.state["clips"].get(copy["id"]))
check(client.state["playlists"][playlist]["entries"][0]["clip_id"] == copy["id"], client.state["playlists"][playlist]["entries"][0])
check(client.channel(1)["clip"] == copy["id"] and client.channel(1)["shot"] == "cued", client.channel(1))

# 7. A mark, goto-mark: let go, paused at the mark; save-speed into a clip.
mark = command("POST", "/marks", {"tai_ns": t0, "camera": 2, "name": "M"})["id"]
check(mark in client.state["marks"], client.state["marks"])
gone = command("POST", "/channels/1/goto-mark", {"mark_id": mark})
check(client.channel(1)["clip"] == "" and client.channel(1)["camera"] == 2 and client.channel(1)["shot"] == "paused", client.channel(1))
client.oot_after(gone["rev"], 1)
command("POST", "/channels/2/cue", {"clip_id": clip})
command("POST", "/channels/2/speed", {"speed": 0.42})
saved = command("POST", "/channels/2/save-speed")
check(saved["clip_id"] == clip and client.state["clips"][clip]["speed"] == 0.42, client.state["clips"][clip])
lever = command("POST", "/channels/2/speed", {"speed": 0.5, "play": True})
check(client.channel(2)["playing"] is True, client.channel(2))

# 8. Delete a tag: off the clip, in the same batch.
command("DELETE", f"/tags/{tag}")
check(tag not in client.state["tags"] and tag not in client.state["clips"][clip]["tags"], client.state["clips"][clip])

# 9. An upload with aux_for: the audio item and the playlist's aux in the answer's rev.
pcm = io.BytesIO()
with wave.open(pcm, "wb") as out:
    out.setnchannels(2)
    out.setsampwidth(2)
    out.setframerate(48000)
    out.writeframes(b"\x00\x10" * 2 * 48000)
uploaded = command("POST", "/uploads", raw=pcm.getvalue(), query=f"name=bed&aux_for={playlist}")
check(uploaded["kind"] == "audio" and uploaded["id"] in client.state["audio"], uploaded)
check(client.state["playlists"][playlist]["aux"]["source"] == uploaded["id"], client.state["playlists"][playlist]["aux"])

# 10. Errors carry the epoch and the rev.
status, error = request("/channels/9/transport", "POST", {"command": "play"})
check(status == 404 and error["error"]["code"] == "not_found" and error["epoch"] == client.epoch and error["rev"] >= client.rev, error)

# 11. The config export (version 2) and its import: a new epoch; this connection closes with 4006.
status, exported = request("/config/export")
check(status == 200 and exported["version"] == 2 and any(e["id"] == first for e in exported["playlists"][0]["entries"]), exported.get("version"))
status, imported = request("/config/import", "POST", exported)
check(status == 200 and imported["ok"] is True and imported["epoch"] != client.epoch and imported["rev"] == 1, imported)
deadline = time.monotonic() + 3
while client.ws.close_code is None and time.monotonic() < deadline:
    message = client.ws.next(deadline - time.monotonic())
    if message is not None and message["t"] == "change":
        check(False, f"a change of the new epoch on an old connection: {message}")
check(client.ws.close_code == 4006, client.ws.close_code)
client = Client()
check(client.epoch == imported["epoch"] and first in [e["id"] for e in client.state["playlists"][playlist]["entries"]], client.epoch)
print(f"v2 driver ok ({commands} commands, each change seen at its answer's rev)")
