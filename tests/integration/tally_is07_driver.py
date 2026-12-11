#!/usr/bin/env python3
"""Drives tests/integration/tally_is07.sh: <api base> <nmos base> <fake source port> <is07_fake_source.py>."""

import json
import re
import subprocess
import sys
import time
import urllib.request

API, NMOS, SOURCE_PORT, FAKE = sys.argv[1], sys.argv[2], int(sys.argv[3]), sys.argv[4]
SOURCE = f"http://127.0.0.1:{SOURCE_PORT}"
WS = f"ws://127.0.0.1:{SOURCE_PORT}/x-nmos/events/ws"
PGM = "aaaaaaaa-0000-4000-8000-000000000001"
PVW = "aaaaaaaa-0000-4000-8000-000000000002"
SENDER_PGM = "bbbbbbbb-0000-4000-8000-000000000001"
SENDER_PVW = "bbbbbbbb-0000-4000-8000-000000000002"


def request(url, method="GET", body=None):
    data = None if body is None else json.dumps(body).encode()
    req = urllib.request.Request(url, data=data, method=method, headers={"content-type": "application/json"})
    with urllib.request.urlopen(req, timeout=5) as response:
        text = response.read().decode()
        return json.loads(text) if text else None


def status():
    """The channels and cameras of the state (rows by id, as the stack's Tally page reads them)."""
    return request(API + "/api/v2/state?c=channels,cameras")["state"]


def metric(name):
    text = urllib.request.urlopen(API + "/metrics", timeout=5).read().decode()
    match = re.search("^" + re.escape(name) + r" (\S+)$", text, re.M)
    return float(match.group(1)) if match else None


def wait(what, check, timeout=5.0):
    began = time.monotonic()
    last = None
    while time.monotonic() - began < timeout:
        last = check()
        if last is True:
            return time.monotonic() - began
        time.sleep(0.02)
    raise AssertionError(f"timed out ({timeout} s) waiting for {what}; last {last!r}")


def channel(key):
    return status()["channels"][0][key]


def tally_is(expected, camera=False):
    def check():
        item = status()["cameras" if camera else "channels"][0]
        state = item["tally_state"]
        return True if state == expected else state

    return check


def start_source(*states):
    process = subprocess.Popen([sys.executable, FAKE, str(SOURCE_PORT), *states], stdout=subprocess.PIPE, text=True)
    assert "fake source" in process.stdout.readline()
    return process


def connect(receiver, source, sender):
    params = {
        "connection_uri": WS,
        "connection_authorization": False,
        "ext_is_07_source_id": source,
        "ext_is_07_rest_api_url": f"{SOURCE}/x-nmos/events/v1.0/sources/{source}/",
    }
    body = {"sender_id": sender, "master_enable": True, "activation": {"mode": "activate_immediate"}, "transport_params": [params]}
    request(f"{CONNECTION}/single/receivers/{receiver}/staged", "PATCH", body)


def disconnect(receiver):
    body = {"sender_id": None, "master_enable": False, "activation": {"mode": "activate_immediate"}}
    request(f"{CONNECTION}/single/receivers/{receiver}/staged", "PATCH", body)


# The receivers as registered (IS-04) and their IS-05 constraints.
version = max((v.strip("/") for v in request(NMOS + "/x-nmos/connection/")), key=lambda v: tuple(int(x) for x in v[1:].split(".")))
CONNECTION = f"{NMOS}/x-nmos/connection/{version}"
receivers = {r["label"]: r for r in request(NMOS + "/x-nmos/node/v1.3/receivers")}
labels = ["LSM A Tally Program", "LSM A Tally Preview", "Cam 1 Tally Program", "Cam 1 Tally Preview"]
for label in labels:
    r = receivers[label]
    assert r["format"] == "urn:x-nmos:format:data", r
    assert r["transport"] == "urn:x-nmos:transport:websocket", r
    assert r["caps"] == {"media_types": ["application/json"], "event_types": ["boolean"]}, r["caps"]
    assert r["subscription"] == {"sender_id": None, "active": False}, r["subscription"]
    assert r["interface_bindings"] == [] and r["tags"] == {}, r
    constraints = request(f"{CONNECTION}/single/receivers/{r['id']}/constraints")
    assert constraints == [{"connection_uri": {}, "connection_authorization": {}, "ext_is_07_source_id": {}, "ext_is_07_rest_api_url": {}}], constraints
print("receivers:", ", ".join(labels))
devices = request(NMOS + "/x-nmos/node/v1.3/devices")
assert all(receivers[label]["id"] in devices[0]["receivers"] for label in labels)
program = receivers["LSM A Tally Program"]["id"]
preview = receivers["LSM A Tally Preview"]["id"]
camera = receivers["Cam 1 Tally Program"]["id"]

assert channel("tally_state") == {"program": False, "preview": False, "link": "none", "path": "none"}
request(API + "/api/v2/channels/1/transport", "POST", {"command": "pause"})
wait("channel paused", lambda: channel("shot") == "paused" or channel("shot"))

source = start_source(f"{PGM}=false", f"{PVW}=true")
try:
    # Activate over IS-05: subscription, then the state (late join): preview only, green.
    connect(program, PGM, SENDER_PGM)
    connect(preview, PVW, SENDER_PVW)
    connect(camera, PGM, SENDER_PGM)
    active = request(f"{CONNECTION}/single/receivers/{program}/active")
    assert active["master_enable"] is True and active["sender_id"] == SENDER_PGM, active
    took = wait("green from IS-07", tally_is({"program": False, "preview": True, "link": "ok", "path": "is07"}))
    print(f"activated: state after {took * 1000:.0f} ms")
    assert channel("tally") == 2
    wait("camera off", tally_is({"program": False, "preview": False, "link": "ok", "path": "is07"}, camera=True))
    log = request(SOURCE + "/log")
    assert any(set(s) == {PGM, PVW} for s in log["subscriptions"]), log
    wait("IS-04 subscription", lambda: request(NMOS + f"/x-nmos/node/v1.3/receivers/{program}")["subscription"] == {"sender_id": SENDER_PGM, "active": True})

    # Program on: red, the paused channel plays (rising red on a live link), the camera is red too.
    began = time.monotonic()
    request(f"{SOURCE}/set?source={PGM}&value=true")
    wait("channel playing", lambda: channel("shot") == "playing" or channel("shot"))
    print(f"red to playing: {(time.monotonic() - began) * 1000:.0f} ms")
    assert channel("tally_state") == {"program": True, "preview": True, "link": "ok", "path": "is07"}
    assert channel("tally") == 1
    wait("camera red", tally_is({"program": True, "preview": False, "link": "ok", "path": "is07"}, camera=True))
    assert metric('mxl_replay_tally_plays_total{channel="1",path="is07"}') == 1
    # No TSL path any more (1.8.7-lm.27).
    text = urllib.request.urlopen(API + "/metrics", timeout=5).read().decode()
    assert "tsl_" not in text and 'path="tsl"' not in text
    assert metric("mxl_replay_tally_latency_seconds_count") >= 3

    # Health commands every 5 s.
    wait("health commands", lambda: request(SOURCE + "/log")["health"] >= 1 or request(SOURCE + "/log")["health"], timeout=7)

    # The source goes away: lost at once (connection closed), off, nothing plays.
    request(API + "/api/v2/channels/1/transport", "POST", {"command": "pause"})
    wait("channel paused", lambda: channel("shot") == "paused" or channel("shot"))
    source.kill()
    source.wait()
    took = wait("lost", tally_is({"program": False, "preview": False, "link": "lost", "path": "is07"}))
    print(f"source gone: lost after {took * 1000:.0f} ms")
    assert channel("tally") == 0
    # It comes back with Program still on: the link reconnects by itself, red again, no replay.
    source = start_source(f"{PGM}=true", f"{PVW}=false")
    took = wait("reconnected", tally_is({"program": True, "preview": False, "link": "ok", "path": "is07"}), timeout=15)
    print(f"source back: ok after {took * 1000:.0f} ms")
    time.sleep(0.3)
    assert channel("shot") == "paused", channel("shot")
    assert metric('mxl_replay_tally_plays_total{channel="1",path="is07"}') == 1

    # No message for 12 s (the source stops answering): lost, then back when it sends again, still no replay.
    request(SOURCE + "/mute")
    took = wait("lost after silence", tally_is({"program": False, "preview": False, "link": "lost", "path": "is07"}), timeout=20)
    print(f"silent source: lost after {took:.1f} s")
    assert took > 6, took
    request(SOURCE + "/unmute")
    wait("ok after silence", tally_is({"program": True, "preview": False, "link": "ok", "path": "is07"}), timeout=15)
    time.sleep(0.3)
    assert channel("shot") == "paused"
    assert metric('mxl_replay_tally_plays_total{channel="1",path="is07"}') == 1

    # Off, then on again: a rising red plays.
    request(f"{SOURCE}/set?source={PGM}&value=false")
    wait("off", tally_is({"program": False, "preview": False, "link": "ok", "path": "is07"}))
    request(f"{SOURCE}/set?source={PGM}&value=true")
    wait("channel playing again", lambda: channel("shot") == "playing" or channel("shot"))
    assert metric('mxl_replay_tally_plays_total{channel="1",path="is07"}') == 2

    # Deactivated over IS-05: not connected, off, link none.
    disconnect(program)
    disconnect(preview)
    wait("disconnected", tally_is({"program": False, "preview": False, "link": "none", "path": "none"}))
    active = request(f"{CONNECTION}/single/receivers/{program}/active")
    assert active["master_enable"] is False, active
finally:
    source.kill()
    source.wait()
print("ok")
