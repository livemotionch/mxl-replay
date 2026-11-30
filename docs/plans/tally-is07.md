# Tally over NMOS IS-07 (design note)

Status: draft for discussion. Nothing here is implemented. The replay's TSL receiver (`SPECIFICATION.md`
§8.8) stays as it is. This note covers more than the replay: a new Rust service, the *tally gateway*,
small changes to lm-mxl-mixer and mxl-decklink, and the replay as the first consumer. It moves to the
gateway's repository once that exists.

## 1. Goal

- A replay channel learns that it is on air, whatever switcher puts it there: lm-mxl-mixer in the MXL
  stack, or an ATEM on the SDI side of mxl-decklink (replay standalone).
- No hand-kept number maps in the consumers (today: `TSL_MAP`). Tally follows the video routing.
- One protocol between the functions: AMWA NMOS IS-07 v1.0 (Event & Tally). Switcher protocols (ATEM,
  TSL, GPI) are spoken in one place only, the gateway.

## 2. Model

**Tally belongs to a switcher input.** An input is on programme or preview. Whatever video reaches that
input inherits its tally.

**A feed point is the NMOS receiver whose video reaches a switcher input:**

| Switcher | Feed point | How it is known |
|---|---|---|
| lm-mxl-mixer | the mixer's own input receiver (`in-3`) | the mixer tags it (§4.1) |
| ATEM, or any SDI switcher | the mxl-decklink output receiver whose SDI port is cabled to that input | the cable is tagged on the receiver (§4.1) |

**Following the video:** a video sender S is on programme when any feed point currently subscribed to S
(IS-04 receiver `subscription.sender_id == S`, `active: true`) belongs to a switcher input on
programme. Several feed points (replay A on mixer in-3 and on ATEM in-5) are ORed.

```
replay ch A video sender ──IS-05──▶ mixer in-3 receiver           [switcher-input: lm-mixer-1/3]
                         └─IS-05──▶ mxl-decklink out-2 receiver ══SDI══▶ ATEM in 5
                                                                   [switcher-input: atem-1/5]

tally gateway:  programme(A) = programme(lm-mixer-1/3) OR programme(atem-1/5)
                ──IS-07──▶ replay ch A tally receivers
```

Version 1 follows **one hop**: a sender straight into a feed point. A processor in between (replay →
colour corrector → mixer) does not pass tally on (§9).

## 3. Event shape

Two `boolean` sources per tallied thing, as in IS-07's own example ("Vision Mixer In 5 Active"):

| Source | `event_type` | `true` when |
|---|---|---|
| `… Program` | `boolean` | on the programme: cut, during a transition, as the source of a keyer while it is up (lm-mxl-mixer §2.5 already means this by `program`) |
| `… Preview` | `boolean` | on the preview bus of the main ME |

Two booleans and not one `number/enum/Tally`: generic IS-07 tools and controllers understand `boolean`,
and the replay's play-on-red needs only the programme one. Amber or other states are out of scope.

- Transport: **WebSocket** (`urn:x-nmos:transport:websocket`). It needs no broker, one connection per
  device carries every subscription, health messages detect a dead link, and the server sends the
  current state on subscription (late joiners). MQTT can come later if the source count grows.
- Timing: `creation_timestamp` is when the gateway issues the event (TAI). `origin_timestamp` is when the
  switcher reported the change, where the adapter knows it. The replay logs the difference, which gives
  the tally latency.
- Every source is also served by the Events API (`/x-nmos/events/v1.0/sources/{id}/state` and
  `/type`), advertised as the device control `urn:x-nmos:control:events/v1.0`.

## 4. NMOS conventions (Livemotion tags)

Free-form IS-04 `tags` (each value is an array of strings). Keys sit under `urn:x-livemotion:tag:`, in
the same form as BCP-002-01's `urn:x-nmos:tag:grouphint/v1.0`.

### 4.1 `urn:x-livemotion:tag:switcher-input/v1.0` on a feed point (video receiver)

Value: `["<switcher>/<input>"]`, for example `["atem-1/5"]`. `<switcher>` is the switcher's id in the
gateway config (§5.2). `<input>` is the switcher's own input number: the ATEM source id, the mixer input
number, the TSL display index for a TSL switcher. Set by:

- **mxl-decklink:** a generic tag option per channel, `CH<n>_NMOS_TAGS`. It knows nothing about tally;
  it describes the cable. (Upstream change to `LeeO86/mxl-decklink`, which already links nmos-cpp.)
- **lm-mxl-mixer:** on each input receiver, `lm-mixer-<MIXER_ID>/<n>`. The mixer knows this itself, so it
  is not configured. (Needs tags on receivers in `mxl-nmos`, §6.)
- **Fallback:** a table in the gateway config (`feeds`: receiver id or label → switcher/input) for a
  receiver that cannot carry tags.

### 4.2 `urn:x-livemotion:tag:tally-for/v1.0` on a tally consumer (IS-07 receiver)

Value: `["<video sender id>"]`. It means "this receiver wants the tally of that sender". The replay sets
it on each channel's tally receivers: it knows its own channel sender ids. The gateway uses it to connect
the consumer (§5.3).

## 5. The tally gateway (new service, Rust)

Working name `lm-tally-gateway`, its own repository. One process, one NMOS node.

### 5.1 What it publishes

One NMOS device per switcher, plus one device for derived tally:

- **Switcher input sources:** `<switcher> In <n> Program` / `Preview` for every input the adapter
  reports. Useful on their own: a third-party controller or a camera tally light can be connected to them
  by hand.
- **Derived sender sources:** `Tally <sender label> Program` / `Preview` for every video sender that
  reaches at least one feed point, or that some receiver asks for with `tally-for`. This is §2's OR.

Consumers are connected to the derived sources. A re-route changes what the derived source reports,
not the IS-05 connection. Connections are made once and stay stable. A re-route never leaves a moment
when the consumer is unconnected, and two feed points need no fan-in at the consumer.

### 5.2 Adapters in (switcher → gateway)

Configured as a list of switchers, each with an `id` and a `kind`:

| `kind` | Speaks | Notes |
|---|---|---|
| `atem` | the ATEM network protocol (UDP 9910), tally only: handshake, acks, the tally-by-source command | One connection per ATEM, shared by everything, which also respects the ATEM's limited client count. `<input>` is the ATEM source id. Use an existing Rust crate only if it is maintained and covers this; otherwise implement the subset. |
| `lm-mixer` | lm-mxl-mixer's tally: its WebSocket state or `GET /api/v1/tally`, else its TSL output | Until the mixer publishes IS-07 itself (§8, phase 5). Then the adapter is not needed. |
| `tsl` | a TSL UMD 5.0 receiver (UDP and TCP, as the replay's) | For Ross, Panasonic and other switchers that send TSL. `<input>` is the display index. |
| `virtual` | a REST endpoint that sets an input's programme and preview | For tests and mxl-test, where there is no ATEM. |
| `gpi` | later | |

A lost switcher connection sets that switcher's sources to `false` and logs it. Status and metrics say
it (§7).

### 5.3 Following the routing

- Watches the registry with a Query API WebSocket subscription: senders, receivers (their
  `subscription` and tags) and devices. It recomputes the derived sources on every change.
- **Auto-connect** (on by default, `AUTO_CONNECT=true`): for every IS-07 receiver with `tally-for: [S]`,
  the gateway connects it over IS-05 to the derived source of S. It does so when the receiver is not
  connected, or is connected to a gateway sender that no longer fits. It leaves a receiver alone if
  someone connected it by hand to another sender. A manual connection always wins.
- The gateway is a controller only for that one rule. Video routing stays with the crosspoint.

### 5.4 Adapters out (gateway → TSL)

IS-07 → TSL UMD 5.0 for what does not speak IS-07: mxl-multiviewer, mxl-webrtc-monitor, camera tally
lights and other third-party equipment. Each target is configured as a list of
`{host:port, display, sender or switcher/input}`. Later, the display could be derived from the target's
own NMOS receivers.

### 5.5 Building blocks

- **NMOS node:** `mxl-nmos` (Rust, tokio and axum, MIT OR Apache-2.0, LeeO86). Today it has IS-04, IS-05
  and the MXL transport, and its spec lists IS-07 as *out of scope*. Proposal: add an `events` feature
  upstream with the data format, `event_type` on sources and flows, the WebSocket transport and its
  `ext_is_07_*` transport parameters, a WebSocket events server, the Events API, the device control and
  tags on every resource. lm-mxl-mixer then gets IS-07 from the same crate later. If upstream declines,
  keep it as a module in the gateway.
- **Controller functions:** Query API client (REST and WebSocket) and IS-05 client. These are in the
  gateway, since `mxl-nmos` excludes controller functions.
- **Registry:** required, also standalone (a replay, an mxl-decklink, the gateway and an nmos-cpp registry
  on one host).

## 6. Changes per component

| Component | Owner | Change |
|---|---|---|
| tally gateway | Livemotion, new | everything in §5 |
| `mxl-nmos` | LeeO86 (upstream PR) | an `events` feature (§5.5); tags on receivers and senders |
| lm-mxl-mixer | Livemotion | tag its input receivers (§4.1). Later its own IS-07 sources (phase 5) |
| mxl-decklink | LeeO86 (upstream PR) | `CH<n>_NMOS_TAGS`, generic |
| mxl-replay | Livemotion | IS-07 receivers per channel (§6.1) |
| dmf-app-nmos-crosspoint | Qvest | nothing required. Nice to have: it shows and connects data senders and receivers, for manual connections and overview |
| multiviewer, monitor | LeeO86 | nothing. They get TSL from the gateway (§5.4) |

### 6.1 mxl-replay

- Per channel two IS-07 WebSocket receivers, `<channel label> Tally Program` and `… Preview`
  (`urn:x-nmos:format:data`, caps `event_types: ["boolean"]`), tagged `tally-for: [<the channel's video
  sender>]`. nmos-cpp has the IS-07 pieces (Events API, WebSocket events client), and the replay already
  links it.
- `TALLY_IS07_ENABLE` (default false while this is new). TSL stays; both feed the same per-channel red and
  green, and play-on-red works as in §8.8 whichever source changed.
- **Rising edge, strictly:** the programme state sent on a new subscription or after a reconnect sets the
  baseline. It never plays a channel. Only a live `false → true` plays. A link that is lost (no health
  response, closed socket) makes the channel's IS-07 tally *unknown*. Unknown is treated as off for the
  multiview border and never counts as a rising edge.
- Status per channel: `tally_is07_program`, `tally_is07_preview`, `tally_is07_link` (`none`,
  `connected`, `lost`). Metrics: `tally_is07_events_total`, `tally_is07_reconnects_total`. The latency
  log from §3.
- Later: the replay publishes its own IS-07 sources (channel state: cued, playing, live) for panels and the
  mixer.

## 7. Operation and failure

- The gateway is a single point of failure for tally. If it fails, the consumers' links go `lost`,
  play-on-red stops firing and the video is unaffected. Run it next to the registry, under the same
  supervision. Its state is all derived, so a restart rebuilds it from the switchers and the registry.
- Gateway status and metrics: per switcher connection state and last event, per derived source its value
  and contributing feed points, auto-connect actions and failures, the IS-07 client count.
- Security: production network only, like TSL today. IS-10 authorisation is out of scope (the
  `connection_authorization` parameter stays `false`).

## 8. Phases

1. **Settle this note:** event shape, tag names, the auto-connect rule. Check what the crosspoint does
   with data senders and receivers (nice to have, not blocking).
2. **Gateway skeleton:** `virtual` adapter, IS-07 sources over WebSocket, the Events API, registry
   watch, derived sources, auto-connect, against the `mxl-nmos` `events` feature (or a gateway module).
3. **Replay consumer** (§6.1). Then test on mxl-test end to end with the `virtual` adapter and a tagged
   receiver: route replay A to it, set its input to programme, and the cued channel plays.
4. **The two real paths:** the `atem` adapter and `CH<n>_NMOS_TAGS` in mxl-decklink (test needs an ATEM
   and a DeckLink host, not mxl-test), and the `lm-mixer` adapter with the mixer's receiver tags (testable
   on mxl-test).
5. Adapters `tsl` in and TSL out. lm-mxl-mixer publishes IS-07 itself, and the gateway reads it
   like any other IS-07 source.

## 9. Open questions

- **Tally through processors** (replay → colour corrector → mixer). Option: a processor declares which
  of its senders carries which of its receivers (a tag such as `urn:x-livemotion:tag:passes/v1.0` on the
  sender, listing receiver ids), and the gateway follows it. Not in version 1.
- **ATEM: network or SDI.** ATEMs also carry tally for Blackmagic cameras in the ancillary data of their
  SDI outputs. A DeckLink input on the programme return could read it, with no network connection. Not
  checked whether the DeckLink SDK exposes it usefully. The network protocol comes first.
- **Which inputs count:** an ATEM's aux outputs and multiple MEs. Version 1: the programme of ME 1, as
  lm-mxl-mixer defines it. Other buses can become extra sources later.
- **Many senders:** if derived sources for every video sender become too many, create them only for
  senders that some `tally-for` asks for.
- **Standalone without a registry:** possible with a static gateway config and a static replay
  connection. Not planned.
