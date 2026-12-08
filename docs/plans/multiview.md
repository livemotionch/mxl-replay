# Operators and the replay multiview (plan)

> Written before 1.8.7-lm.15: the `/api/v1` paths, the events WebSocket and the built-in web UI described here were removed then (SPECIFICATION.md §14.11). The replay is operated through the Livemotion stack with instance sync and the commands of `/api/v2` (§14.8, §14.9).

Status: implemented (branch `feat/operators-multiview`). The specification is `SPECIFICATION.md` §8.9; the
decisions and the deviations from this plan are `IMPLEMENTATION_PLAN.md` deviation 64, the measured cost README
"Multiview". This file is kept as the design record. Modelled on EVS LSM: an LSM remote owns
outputs, controls some of them, and has its own multiviewer head; record trains and clips are shared.
EVS's multiviewer can "follow the controlled PGM"; MultiReview browses all angles on one playhead.

## 1. Operators (server state)

An operator is a control position.

```
Operator
  index, label         "Operator 1"
  channels   [1, 2]    channels it owns; a channel has at most one owner; unowned = automation channel
  controlled [1]       channels it controls now, in order; the first is the primary. Always ⊆ channels,
                       never empty while the operator owns a channel (default: its first channel)
  multiview  bool      its own multiview sender (status: `multiview.enabled`)
```

- Pure model in `src/control/operators.{hpp,cpp}` (no engine dependency, unit tested).
- `controlled` is a list from the start (controlling several channels together comes later, EVS
  Multi-PGM). Today the UI sets exactly one.
- Control changes only by an explicit action on that operator: the picker, a key, a HID button, the API.
  Tally plays, idle playlists, auto-advance and channel commands do not change it.
- `controlled` is kept in `REPLAY_STATE_DIR/config.json` as `OP<n>_CONTROLLED` (comma list), like the
  idle playlist; an invalid stored value falls back to the default.

Configuration:

| Key | Default | |
| --- | --- | --- |
| `REPLAY_OPERATORS` | 1 | 1–8 |
| `OP<n>_LABEL` | `Operator <n>` | |
| `OP<n>_CHANNELS` | operator 1: all channels | e.g. `1,2`. With more than one operator every operator must set it |
| `OP<n>_MULTIVIEW` | `false` | its multiview sender |

Exit 78 (key named): a channel owned twice, an operator with no channels, a channel outside
1..`REPLAY_CHANNELS`, an empty element in `OP<n>_CHANNELS` (`1,`), more than one operator without
`OP<n>_CHANNELS`, an `OP<n>_LABEL|CHANNELS|MULTIVIEW` of an operator that does not exist (n above
`REPLAY_OPERATORS`; an import answers 400). A stored `OP<n>_CONTROLLED` of such an operator is dropped. Operator
count and ownership need a restart (import: `restart_required`); `controlled` applies at once; a label applies at
once to the status and the overlay, and `restart_required` when that operator has a multiview sender (its MXL flow
and NMOS labels are made at start). The export writes `OP<n>_CHANNELS` whenever it is not every channel in order.

API (channel API unchanged):

- `GET /api/v1/operators`, `GET /api/v1/operators/{o}`
- `POST /api/v1/operators/{o}/control {"channels":[2]}`: 400 for a channel the operator does not own or an
  empty list, 404 for an unknown operator. Answers the status.
- Status: `operators: [{index,label,channels,controlled,primary,multiview}]`, per channel `operator`
  (null when unowned), and per operator a `multiview` object (§2).
- Prepared, not built: `POST /api/v1/operators/{o}/transport|speed|position|marks|angle` (all controlled
  channels together).

## 2. Synced pick

The multiview's camera tiles follow the operator's primary channel. One position `P` per composed picture:
the channel's scheduler position at its last rendered grain (in a mix: the incoming entry's); live, the TAI of
the stored frame that grain showed (taken after the grain's wait for the recorder, so near output time minus the
live delay).

- Each camera shows its stored frame nearest `P` within half its source period (HFR: its nearest phase),
  else *NO FRAME*, never a distant frame. Live only: a camera whose frame at `P` is not recorded yet (the
  recorder stores frame M−2 just as grain M starts, and the composer samples at the grain boundary) shows its
  newest frame when that is at or before `P` and at most 4 house periods before it; a camera that stopped
  recording still shows NO FRAME. A replay keeps the strict rule. Camera 0 (uploads) has no TAI relation to the cameras: while the
  primary plays an upload clip, the camera tiles show NO FRAME (the channel tile shows the upload).
- Pure function `multiviewPick` in `src/playout/multiview.{hpp,cpp}`, index only (`nearestNs`), no reads.
- Status per operator: `multiview: {follow, position_ns, live, cameras:[{camera, frame_ns|null,
  offset_ns, tc, on:[channels showing this camera now], audio_peak_db}]}`.
- The pick's audio meters (1.8.7-lm.10): the primary's playout thread reads, each grain while it is not live
  and moves, every recording camera's stored audio on the house frame of its position (audio only, no picture;
  a frame within half a frame, else silence) into a meter per camera (`feedPickMeters`, the engine lock released
  for the reads); standing still it feeds silence, as its output is silent. Live, the tiles' meters are the
  inputs'. Only operators' primaries read: per grain one audio read per camera.

## 3. Composer and sender (per operator with `OP<n>_MULTIVIEW`)

- One v210 picture at the house raster, written each house grain by an output thread on its own grid (as a
  channel's playout; nobody waits for it, it waits for nobody). Composing runs apart on a lower-priority
  composer thread (and a few workers) at the tile rate; the output writes the latest finished picture, so a
  slow compose only shows a picture longer. Only changed tiles and overlay regions are drawn and packed.
- Layout (`multiviewLayout`, pure, tested): header strip; the operator's channels on top (two at 960×540
  in 1080) with a caption band under each, the cameras below (four a row at 480×270 for ≤4 cameras; more
  cameras smaller tiles) with a strip band above and a caption band under each; the lines left over shared
  evenly between the rows; even edges; scaled for 720p/2160p rasters. `GET /api/v1/operators/{o}/multiview/layout` lists tiles
  (`kind` channel|camera, `index`, x,y,w,h, canvas size) for click mapping.
- Channel tiles: scaled from the channel's last output picture (`lastV210`), nothing decoded again. The picture is
  a `shared_ptr` replaced each grain and never written into: the composer takes a reference under the engine lock
  (with the labels it draws) and compares and scales it without the lock.
- Camera tiles: the synced pick, decoded scaled (`decodePicturePreview`: JPEG DCT 1/4, VMX 1/8) and
  scaled into the tile. A tile whose `(camera, frame_ns)` did not change is not decoded again (paused ≈
  free). A shared small decode cache between operators. Tiles refresh at most at the mosaic rate
  (`mosaicStep`, 25/s at 50p); the picture is written every grain.
- Overlays drawn into the picture: port of mxl-multiviewer's `src/media/overlay.{hpp,cpp}` (Apache-2.0,
  Blend2D 0.21.2 via FetchContent, DejaVu Sans, font8x8 fallback); credit in `NOTICE`. RGBA overlay
  blended onto v210; redrawn only when its text changes (timecodes at the tile rate).
  - Channel tile: label, state (LIVE/PLAY/PAUSE/CUE/…) and speed, output timecode, TSL tally border, a
    "controlled" outline on controlled channels (thicker on the primary).
  - Camera tile: label and colour swatch, timecode of the frame shown, `NO FRAME`, a strip in each
    playing channel's colour for every channel showing this camera (any operator; red when that channel's
    tally is red).
  - Header: `<operator label> · FOLLOWING <channel label>`, position timecode, the followed channel's state as
    its tile shows it (LIVE/PAUSE/CUE/…; the speed only while it plays).
- MXL/NMOS: video sender `<operator label> Multiview` (`video/v210`) in the replay's output domain, ids
  from the operator index (`NmosIds::multiviewSender(op)` / flow), stable when operators are added.
  No audio, no ANC in this version.
- Previews: JPEG mode `GET /api/v1/operators/{o}/multiview/preview.jpg` (scaled from the last composed
  picture, cached ~150 ms, 1280 wide). WebRTC mode: not added to the mosaic in this version (route the
  sender into mxl-webrtc-monitor for full motion); recorded as a later step.
- Metrics: `multiview_tiles_total{operator,result=drawn|repeat|missing}`,
  `multiview_compose_seconds{operator}` histogram, `multiview_late_total{operator}`,
  `multiview_compose_skipped_total{operator}`.
- The composer runs and the sender exists only with `OP<n>_MULTIVIEW=true`. Without it nothing is
  composed and the multiview preview answers 404 (the status `multiview` object is still there).

## 4. UI

- A page is an operator: `?operator=<n>` (kept in localStorage, default 1); with one operator nothing is
  shown. The page's channel is the server's primary of that operator (not localStorage any more); the
  `ChannelPicker` shows that operator's channels and posts `control`. Widgets keep `?channel=`; an optional
  `?operator=` follows that operator's primary.
- Key (default `Tab`) and a WebHID button step to the operator's next channel.
- `#multiview` page and `/widget/multiview?operator=<n>`: the composed picture (JPEG preview), clicks
  mapped with the layout: a channel tile sets control, a camera tile sets the angle on the primary,
  Shift-click selects angles for *Create clip*.
- LSM camera row: in JPEG mode each camera tile shows the synced frame
  (`/api/v1/cameras/{c}/preview.jpg?tai_ns=P`, cached by `(camera, frame_ns)`, the whole row swapped
  together), with the frame timecode.
- Clips with a chosen set of angles: `POST /api/v1/clips` takes `angles: [..]` (cameras) next to
  `all_angles`; one clip per camera with one `groupId`, as all-angles.

As built (UI):

- The channel follows the status (`operators[].primary`); a pick posts `control` (one request after the other) and
  holds the page's channel on the newest pick until its answer; a status older than the answer (`tai_ns`) does not
  move it back. A second pick is compared with the pick on its way, not the server's primary (a double Tab). A widget with `?channel=` keeps its own
  channel; `clip-list` without `channel`/`operator` keeps a local picker over all channels (it does not set
  control). `/widgets` lists `operator` (integer 1..operators) and, for `transport`/`timeline`, `anyOf`
  `channel`|`operator` instead of `required: [channel]`. `multiview` takes an optional `operator` (default 1),
  480×300.
- The WebHID button: every ShuttleXpress and ShuttlePRO button was taken; the ShuttlePRO's button 13 (bit 12,
  was "speed 100 %", the ring's position 6 gives it too) is *next channel*. The ShuttleXpress has none.
- The synced row asks `preview.jpg?tai_ns=<frame_ns>` (the status's pick, so `P` itself is not sent: the pick of
  a stored frame's own time is that frame, and the cache key is the URL). Rounds of at most ~5/s, one at a time;
  the row shows the live pictures until the first round has loaded. Live channel or WebRTC mode: live pictures.
- Without `OP<n>_MULTIVIEW` the page shows a hint and the layout from the previews: the channel previews and
  the synced camera pictures (live ones in WebRTC mode or when the primary is live), the same click mapping.
- The synced row's pictures are kept in a cache of their own (the newest 8 frames per camera), not the previews'
  cache of channel pictures and clip thumbnails.
- Keys: a stored keymap that already binds the new default's key (Tab) to another action keeps it, and *next
  channel* is shown unbound (one key, one action, as setting a key does).
- `REPLAY_SYNTHETIC` (no file) now stamps its frames on the grain grid (consecutive grains, as MXL grains are);
  before, wall-clock stamps were never within half a period of a grid position and the pick was always NO FRAME.

## 5. Out of scope now

Operator-level ganged transport, per-operator server keymap, PRV channels, access control per operator,
the multiview tile in the WebRTC mosaic, multiview audio, per-camera time offset, a separate review
playhead (MultiReview).
