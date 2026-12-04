#!/usr/bin/env python3
"""A small IS-07 source for the tests: boolean sources on the IS-07 WebSocket, standard library only.

Usage: is07_fake_source.py <port> [<source id>=true|false ...]

- ws://127.0.0.1:<port>/x-nmos/events/ws: a "subscription" command gets the current state of each source it
  lists at once, a "health" command a "health" reply (IS-07 §5.2).
- GET /set?source=<id>&value=true|false: sets a state and pushes it to the connections subscribed to it.
- GET /mute: from now on nothing is sent (no state, no health reply); GET /unmute: sends again, and the current
  state to every subscription at once.
- GET /log: {"subscriptions": [[source ids], ...], "health": <count>, "connections": <count>}.
"""

import base64
import hashlib
import json
import socket
import struct
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
LOCK = threading.Lock()
STATES = {}
CONNECTIONS = []  # [Connection]
LOG = {"subscriptions": [], "health": 0, "connections": 0}
MUTED = [False]


def tai_now():
    now = time.time() + 37
    seconds = int(now)
    return f"{seconds}:{int((now - seconds) * 1e9)}"


def state_message(source):
    stamp = tai_now()
    return {
        "message_type": "state",
        "event_type": "boolean",
        "identity": {"source_id": source, "flow_id": None},
        "timing": {"origin_timestamp": stamp, "creation_timestamp": stamp},
        "payload": {"value": STATES.get(source, False)},
    }


class Connection:
    def __init__(self, sock):
        self.sock = sock
        self.sources = []
        self.write = threading.Lock()

    def send(self, obj):
        data = json.dumps(obj).encode()
        if len(data) < 126:
            header = struct.pack("!BB", 0x81, len(data))
        elif len(data) < 65536:
            header = struct.pack("!BBH", 0x81, 126, len(data))
        else:
            header = struct.pack("!BBQ", 0x81, 127, len(data))
        with self.write:
            try:
                self.sock.sendall(header + data)
            except OSError:
                pass

    def frame(self, opcode, data):
        with self.write:
            try:
                self.sock.sendall(struct.pack("!BB", 0x80 | opcode, len(data)) + data)
            except OSError:
                pass


def read_exact(sock, n):
    out = b""
    while len(out) < n:
        chunk = sock.recv(n - len(out))
        if not chunk:
            raise ConnectionError
        out += chunk
    return out


def read_frame(sock):
    b0, b1 = read_exact(sock, 2)
    opcode = b0 & 0x0F
    length = b1 & 0x7F
    if length == 126:
        (length,) = struct.unpack("!H", read_exact(sock, 2))
    elif length == 127:
        (length,) = struct.unpack("!Q", read_exact(sock, 8))
    mask = read_exact(sock, 4) if b1 & 0x80 else b"\0\0\0\0"
    payload = bytearray(read_exact(sock, length))
    for i in range(len(payload)):
        payload[i] ^= mask[i % 4]
    return opcode, bytes(payload)


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def reply(self, obj, code=200):
        body = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("content-type", "application/json")
        self.send_header("content-length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        url = urlparse(self.path)
        if url.path == "/x-nmos/events/ws" and self.headers.get("upgrade", "").lower() == "websocket":
            return self.websocket()
        query = parse_qs(url.query)
        if url.path == "/set":
            source = query["source"][0]
            with LOCK:
                STATES[source] = query["value"][0] == "true"
                targets = [] if MUTED[0] else [c for c in CONNECTIONS if source in c.sources]
                message = state_message(source)
            for connection in targets:
                connection.send(message)
            return self.reply({"pushed": len(targets)})
        if url.path in ("/mute", "/unmute"):
            with LOCK:
                MUTED[0] = url.path == "/mute"
                pushes = [] if MUTED[0] else [(c, state_message(s)) for c in CONNECTIONS for s in c.sources]
            for connection, message in pushes:
                connection.send(message)
            return self.reply({"muted": MUTED[0]})
        if url.path == "/log":
            with LOCK:
                return self.reply(LOG)
        return self.reply({"error": "not found"}, 404)

    def websocket(self):
        key = self.headers["sec-websocket-key"]
        accept = base64.b64encode(hashlib.sha1((key + GUID).encode()).digest()).decode()
        self.send_response(101, "Switching Protocols")
        self.send_header("Upgrade", "websocket")
        self.send_header("Connection", "Upgrade")
        self.send_header("Sec-WebSocket-Accept", accept)
        self.end_headers()
        self.wfile.flush()
        sock = self.connection
        connection = Connection(sock)
        with LOCK:
            CONNECTIONS.append(connection)
            LOG["connections"] += 1
        try:
            while True:
                opcode, payload = read_frame(sock)
                if opcode == 0x8:
                    connection.frame(0x8, payload[:2])
                    break
                if opcode == 0x9:
                    connection.frame(0xA, payload)
                    continue
                if opcode != 0x1:
                    continue
                command = json.loads(payload.decode())
                with LOCK:
                    muted = MUTED[0]
                    if command.get("command") == "subscription":
                        connection.sources = list(command.get("sources", []))
                        LOG["subscriptions"].append(connection.sources)
                        replies = [] if muted else [state_message(s) for s in connection.sources]
                    elif command.get("command") == "health":
                        LOG["health"] += 1
                        stamp = tai_now()
                        replies = [] if muted else [{"message_type": "health", "timing": {"origin_timestamp": command.get("timestamp", stamp), "creation_timestamp": stamp}}]
                    else:
                        replies = []
                for reply in replies:
                    connection.send(reply)
        except (ConnectionError, OSError, ValueError):
            pass
        finally:
            with LOCK:
                if connection in CONNECTIONS:
                    CONNECTIONS.remove(connection)
            self.close_connection = True


class Server(ThreadingHTTPServer):
    allow_reuse_address = True
    daemon_threads = True


def main():
    port = int(sys.argv[1])
    for arg in sys.argv[2:]:
        source, value = arg.split("=")
        STATES[source] = value == "true"
    server = Server(("127.0.0.1", port), Handler)
    print(f"is07 fake source on {port}", flush=True)
    server.serve_forever()


if __name__ == "__main__":
    main()
