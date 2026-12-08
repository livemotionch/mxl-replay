# mxl-replay — Specification

Status: Draft v0.1 (for implementation by Claude Code or Cursor in a new, empty repository)
Repository: `LeeO86/mxl-replay` (name can still change)
License: **GPL-3.0-or-later** (this repo reuses the algorithm of Futatabi, part of Nageru, GPL-3.0-or-later)
Aligns with: `LeeO86/mxl-decklink`, `LeeO86/mxl-st2110-gateway`, `LeeO86/mxl-fabrics-agent`,
`LeeO86/mxl-multiviewer`, `LeeO86/mxl-webrtc-monitor`, `LeeO86/mxl-test-player`,
`LeeO86/mxl-srt-gateway`, `LeeO86/mxl-color-corrector`, the (private) platform repository

The key words MUST, MUST NOT, SHOULD, SHOULD NOT and MAY are used as in RFC 2119.

---

## 1. Purpose and scope

`mxl-replay` is a live slow-motion (LSM) replay server and clip player for MXL:

- **Records** several MXL inputs continuously and in sync on the TAI timeline into a
  ring buffer on local NVMe.
- **Replays** from the buffer on one or more **playout channels**: scrub, mark in/out
  live, play at any speed from 0 % to 200 %, switch camera angle at the same moment,
  back to live.
- **Slow motion** by frame repeat, frame blend, or **optical-flow interpolation** on
  the GPU (CUDA port of Futatabi's algorithm).
- **Clips**: marked ranges become protected clips; files can be uploaded and are
  converted at upload. A **shotbox** UI plays clips with one click.
- **High frame rate**: native HFR flows and **phased** HFR (e.g. 3 × 50p phases =
  150 fps) are recorded and replayed with real frames instead of interpolated ones.

Every playout channel is an NMOS sender pair, every input an NMOS receiver pair; both
are routed by the platform crosspoint like any other media function.

Out of scope for v1: hardware controllers (other than keyboard and optional WebHID
jog/shuttle, §8.4), EVS/IPDirector integration, multi-server clip sharing, editing
of sequences beyond playlists, compressed outputs, HDR.

---

## 2. Architecture

```
 INPUTS (per camera / phase group)
   MXL readers (v210, float32) ─► GPU JPEG encode (nvJPEG | CPU) ─► recorder ─► NVMe ring buffer
                                                                 └► frame index (SQLite/WAL)
 PLAYOUT CHANNEL
   control (scrub / play / speed / angle) ─► frame scheduler (TAI output clock)
      ─► fetch source frames (NVMe) ─► GPU JPEG decode ─► {repeat | blend | interpolate}
      ─► v210 pack ─► MXL writer (video) ; audio path ─► MXL writer (audio) ; ANC timecode
 INTERPOLATION ENGINE (CUDA)
   flow module: {DIS-CUDA (Futatabi port) | OFA (hardware optical flow, Vulkan)} ─► interpolation (occlusion-aware)
 per process: nmos-cpp node, web server (shotbox, LSM, library, settings), REST, WebSocket, /metrics
```

- All per-frame image work stays on the GPU from JPEG decode to v210 pack; no
  host round trips except reading compressed frames from NVMe and writing MXL grains.
- One CUDA context per process; each playout channel uses its own CUDA streams so
  channels overlap.

---

## 3. Technology and build

- C++20, CMake ≥ 3.24, Ninja; GCC ≥ 12 or Clang ≥ 16; CUDA ≥ 12.4.
- MXL `release/v1.1` at `218ddaa` (platform pin), Fabrics OFF; nmos-cpp at the
  siblings' commit.
- **nvJPEG** for GPU JPEG encode/decode (4:2:2, 8-bit; record whether 10-bit or
  12-bit JPEG is usable); **libjpeg-turbo** as CPU fallback.
- Optical flow: own CUDA kernels (§6). Optional OFA module via Vulkan
  `VK_NV_optical_flow` with CUDA–Vulkan interop (external memory/semaphores).
- SQLite (WAL mode) for frame index, clips, playlists and state.
- FFmpeg libraries for file upload conversion and audio file decode.
- Audio time-stretch: phase vocoder with WSOLA fallback, own implementation or a
  compatible library (license check; GPL-compatible is enough).
- Web UI: Vue 3 SPA embedded, no CDN.
- Tests: doctest (vendored), shell integration tests, the interpolation reference
  harness (§6.4).
- **Attribution**: README and `NOTICE` credit Futatabi/Nageru (Steinar H. Gunderson)
  and the papers its algorithm is based on (Kroeger et al., *Fast Optical Flow using
  Dense Inverse Search*; and the occlusion-reasoning temporal interpolation method it
  follows). Ported files keep the original copyright headers in addition to ours.
- Record every deviation in `IMPLEMENTATION_PLAN.md`.

---

## 4. Inputs and recording

### 4.1 Inputs

- `REPLAY_INPUTS` inputs (default 4, max 16).
  Each input is a **camera** with one video receiver and one audio receiver
  (BCP-007-03), group hint `<camera label>:Video` / `:Audio`.
- Receiver behaviour as all media functions: activation accepted before the flow
  exists (`waiting`, retry), IS-04 `subscription` updated, domain scan of the MXL
  root including mirror domains.
- Interlaced video and its ANC follow the shared MXL interlaced convention:
  https://github.com/LeeO86/mxl-multiviewer/blob/main/docs/mxl-interlaced.md
  MXL keeps an interlaced flow as fields: one field per grain (half the lines), grain 2k
  the first field of frame k, the ring at twice the declared (frame) rate.
- Interlaced inputs (1.8.0) are recorded as **frames**: in an interlaced house format
  (`1080i25`, `1080i2997`, §5.1) an `interlaced_tff` flow at the house frame rate is read
  field by field, grains 2k (the top field, the even lines) and 2k+1 (the odd lines) are
  woven into frame k, and the frame is stored at the frame rate like a progressive one.
  Clips, positions, jog and slow motion therefore work on frames. A progressive flow at
  the house frame rate is recorded too. Bottom field first is refused (as on the other
  LeeO86 functions). The video receivers' caps (BCP-004-01) say `interlace_mode`
  `progressive`, and in an interlaced house also `interlaced_tff`, with `grain_rate`,
  `frame_width` and `frame_height` limited to the house's.
- Shared convention compliance (the convention's table lives in mxl-multiviewer): replay
  is a reader and a writer of interlaced video, **tff only** (1.8.0): it weaves
  `interlaced_tff` inputs and writes `interlaced_tff` outputs; `interlaced_bff` is refused.
- A routed flow that cannot be recorded is not read: the route state is `unsupported`,
  `mxl_video_unsupported` is logged and `record_unsupported_total{camera,reason}` counted
  once per flow, and the flow is checked again once a second (a writer that makes it again
  in a recordable format is recorded). Reasons: `interlaced` (an interlaced flow in a
  progressive house, 1.7.1, or `interlaced_psf`), `interlaced_bff` (bottom field first),
  `interlaced_rate` (an interlaced flow at another frame rate than the house's), and in an
  interlaced house `rate` (a progressive flow at another rate) and `raster` (another
  `frame_width` or `frame_height`). A progressive house does not check rate or raster yet
  (nor does a native HFR camera): a separate change.
- A connected input that records nothing for `REPLAY_INPUT_STALL_S` (its writer
  stopped, the flow was removed, a fabrics mirror lost its link) logs
  `recording_stopped` once (camera, phase, reason). Recording resumes by itself when
  grains come back, also on a flow that was removed and created again (a writer or
  fabrics agent restart, new inode), and logs `recording_resumed` with the gap.
  Nothing is stored for a gap: a position inside it shows the nearest recorded
  frame, and its grains are not dropped ones (§10).
- A camera whose audio flow delivers no samples for `REPLAY_INPUT_STALL_S` worth of
  video frames while its video keeps recording logs `recording_audio_stopped` once
  (camera, reason: `flow_missing` or `no_samples`), and `recording_audio_resumed` with
  the gap when samples come back (1.4.0). The frames of the gap are stored without audio.
- All cameras are recorded against the **TAI timeline**: the stored timestamp of a
  frame is its TAI grain time. Positions in the UI are TAI times (shown as timecode),
  so all angles of a moment share the same position.
- Per camera: label, colour tag, record on/off, audio record on/off.

### 4.2 High frame rate inputs

- **Native HFR**: a video flow whose grain rate is above the house rate (e.g.
  100, 120, 150, 200 fps). Recorded as is; the camera's HFR factor is
  `flow rate / house rate`.
- **Phased HFR**: a camera configured as a **phase group** of N video receivers
  (N = 2…4; e.g. 3 × 1080p50 = 150 fps from an HFR camera's 3G-SDI phase outputs,
  arriving via mxl-decklink or mxl-st2110-gateway). Configuration: number of phases,
  phase order (receiver → phase index), and the phase offset (default `k/N` of the
  house frame period for phase k). The recorder interleaves the phases into one HFR
  timeline (frame time = grain TAI time + phase offset).
  - A phase that is missing or late is detected per grain; playback then repeats the
    neighbouring phase and counts it (metric). Recording continues.
  - The UI shows a phase-alignment check: a moving test pattern (e.g. from
    mxl-test-player) must move monotonically across interleaved frames.
- Audio of HFR cameras comes from one designated receiver (phase 1 by default).

### 4.3 Storage

- Ring buffer on a dedicated local NVMe volume (`REPLAY_STORAGE_DIR`, hostPath on the
  node; required, see §10),
  one segment file series per camera (e.g. 10 s segments) plus the SQLite index.
  RAM holds only a frame index; frames are read back from the segments. Expired
  segments are deleted unless a clip touches them; a restart indexes the existing
  segments again, from each segment's index file (`seg-<TAI>.idx`, written when the
  segment is finished) or, without a matching one, from its record headers.
- Video stored as **JPEG 4:2:2** per frame (intra-frame, so any frame decodes
  independently), quality configurable (default 92), via nvJPEG or CPU fallback.
  Audio stored as float32 PCM per camera.
- **Buffer duration** per camera configurable (default 2 h). On start the recorder
  checks free space and refuses buffer durations that do not fit, with a clear
  message. Sizing formula and measured bitrates per format documented in the README
  (expected order of magnitude: 1080p50 at quality 92 ≈ 150 Mbit/s ≈ 70 GB/h per
  camera; HFR scales with frame rate).
- **Protected ranges**: frames referenced by clips are never overwritten; the ring
  skips them. If protected ranges fill the storage beyond `REPLAY_PROTECT_MAX_PCT`
  (default 50 %), new clip creation warns and requires export or deletion.
- Write path is sequential and O_DIRECT-friendly; reads for playback are random by
  frame. Storage throughput is measured at start (warning if below the configured
  load) and exposed as metrics.

---

## 5. Playout channels

### 5.1 Channels

- `REPLAY_CHANNELS` playout channels (default 2), labelled `LSM A`, `LSM B`, `LSM C` … unless
  `CH<n>_LABEL` is set (1.5.0; before `PGM`, `PVW`, `CH3` …; the NMOS senders follow:
  `LSM A Video`, `LSM A Audio`, `LSM A Data`).
  Each is one video sender, one audio sender and one ANC (timecode) sender, grouped,
  writing into the replay's own domain (stable ID, never a mirror domain).
- Output format = house format (`REPLAY_FORMAT`, default 1080p50); all channels and
  inputs use the same raster. Inputs with another raster are scaled on decode
  (bilinear/bicubic on GPU), and this is shown as a warning.
- Interlaced house formats (1.8.0): `1080i25` and `1080i2997`, 1920×1080 only (the number is the frame rate,
  as in mxl-test-player's `PLAYER_FORMAT`; `1080i29.97` and a `tff` suffix are accepted,
  `bff` is refused). The engine works at the frame rate; each output frame is written as two
  fields (`interlaced_tff`, grain 2k the even lines, 2k+1 the odd lines, both written when the
  frame is), so downstream sees 1080i with the field order kept. A clip recorded from an
  interlaced input plays back as it was recorded. There is no format conversion between
  interlaced and progressive: an interlaced input in a progressive house is refused (§4.1).
- The output clock is TAI: one grain per output grain index, always. A channel more than
  two grains late continues at the current grain (a resync): counted per channel in
  `output_resyncs_total`, logged as `output_resync` at most once per 10 s (1.4.0). The playout
  never waits for an optical flow (§5.3, 1.4.1), and its GPU work goes before the recording's,
  which goes before the flows'. Nor does it wait for the disk at a transition (1.8.3): a loader
  thread reads the stored frames a channel needs soon (1 s ahead of its position, the first
  second of a cued shot, and from 2 s before OUT the first second of the clip it plays after OUT)
  into the page cache, counted in `read_ahead_bytes_total{channel}`. When nothing is
  playing, a channel shows its idle source (configurable: last frame, black, or a
  live input "E2E").
- A grain that shows the same stored picture as the previous grain (a repeated source frame
  of an upload at a lower frame rate, a paused or cued channel) does not decode it again
  (1.8.3), counted in `playout_repeated_pictures_total{channel}`. The GPU path decodes stored
  JPEGs with the Huffman decoding on the GPU (1.8.3). Each grain's render and write time is
  the histogram `playout_seconds{channel,stage}` (`render`, `publish`).
- A grain's audio is made and written to MXL before its picture is rendered (1.8.7). It needs
  only the channel's position, speed and transition state, not the picture, so a slow render
  no longer makes the audio late. A live channel makes it after its short wait for the newest
  recorded frame, as before.
- The stored pictures of a channel's next 2 grains are decoded ahead (1.8.5). From the position
  and speed the output thread knows the frames the next grains show (frame A, and B of a grain
  between two frames; a paused or cued channel: the first frame of a play) and posts those the
  current grain does not show to a worker per channel. The worker decodes them, in that order
  (not a repeat of the picture it read before them), into 10 slots (on the GPU on its own CUDA stream at the playout's priority, with its own nvJPEG
  state; without a GPU into v210 grains, single frames only). The output thread copies a decoded
  slot into its own picture instead of decoding. Since 1.8.6 the plan also has, from the
  playlist's longest transition plus 12 grains before OUT, the first 6 frames of the clip after
  OUT at its speed (the next entry, auto-advance or cued; the idle playlist's next or first
  entry; a loop's IN); during a mix the frames of the incoming entry's next 6 grains and the
  outgoing entry's next 2 (GPU); and a cue posts the cued frame and the first frame of its play
  at once. A plan has at most 8 frames, the soonest needed first, and the current grain keeps at
  most 2 it is about to take, so 10 slots never make the worker wait for one; a slot whose
  picture was taken is reused before one decoded for a later grain. It never waits on
  the worker for more than 5 ms: a frame the worker is still decoding then, one it was not given
  (a jump, a speed or angle change, a frame not recorded yet, as close to live), or one whose
  stored frame changed is decoded on the output thread as before. Counted per frame the output thread needs
  in `decode_ahead_frames_total{channel,result}` (`hit`, `late`, `miss`); the time it waited
  for the worker is the histogram `decode_ahead_wait_seconds{channel}`.

### 5.2 Live slow-motion control

- **Live / E2E**: channel follows a camera live (minimal delay).
- **Scrub**: move the play position back in the buffer by frames, seconds or with a
  jog control; the picture follows frame-accurately (paused). In an interlaced house a
  step is one frame (two fields); field-accurate jog and slow motion are out of scope: a
  paused or repeated woven frame shows both its fields, so fast motion combs, and `blend`
  and `interpolate` work on woven frames.
- **Mark IN / OUT** at the current position; **Go to IN**, **Go to OUT**; **Clear IN**, **Clear OUT**
  (1.8.7-lm.13). `POST /api/v1/channels/{n}/marks {"which"}` with `in`, `out`, `clear-in`,
  `clear-out`, `goto-in` or `goto-out` (400 otherwise). `clear-in` / `clear-out` clear only that
  mark (`has_in` / `has_out` false); the clip or playlist on the channel, its position and transport
  stay (a clip without OUT plays on past where it was). On a live channel they clear the mark and
  nothing else.
- **Play** from the current position at the current speed; **Pause**; **Back to live**.
- **Speed**: continuous 0–200 % via a speed fader (UI slider, mouse wheel, keys),
  plus presets 25, 33, 50, 66, 75, 100 %. Speed changes ramp over a configurable
  number of frames (default 3) to avoid jumps. Reverse playback (−100…0 %) MAY be
  supported if trivial; otherwise listed as a candidate.
- **Angle switch**: change camera at the same TAI position while paused or playing;
  the channel continues seamlessly from the other camera.
- **Lock channels** (optional): channel 2 follows channel 1's position with another
  camera (for split-screen or second angle).

### 5.3 Slow-motion modes

Per channel, `motion_mode`. A clip can have its own (empty: the channel's), which applies only while that clip is on the channel (IMPLEMENTATION_PLAN.md deviation 74):

| Mode | Behaviour |
| --- | --- |
| `repeat` | nearest source frame, repeated (no artefacts, judders at low speeds) |
| `blend` | linear blend of the two neighbouring source frames weighted by phase |
| `interpolate` (default when a GPU is present) | optical-flow interpolation at the exact phase (§6) |

- HFR cameras: as long as `speed ≤ 100 % / hfr_factor` is not needed, real frames
  are used; interpolation only fills the remaining phases (e.g. 25 % on a 150 fps
  camera: 3 real frames per 4 output frames, … – the scheduler picks the nearest real
  frame if it is within `hfr_snap` (default 0.1 frame) of the wanted time, else
  interpolates between real HFR frames).
- At 100 % speed on a house-rate camera no processing is done (source frames only).
- The interpolation engine is invoked only when needed; idle channels use no GPU.
- Flows are computed ahead (1.4.1). A worker per channel computes the flows of the source
  pairs the next 8 grains interpolate (a paused channel: its own pair, and the first pairs
  of a play), one at a time, on a CUDA stream below the playout's and the recording's. A
  command (cue, play, speed, angle, mode) plans them at once; a pair is planned once its
  frame B is recorded. A pair the worker cannot finish before its last grain (one flow takes
  the shortest of the last three) is skipped for the next one; when none can, one is
  computed once a second.
- The playout MUST NOT wait for a flow: a grain whose flow is not ready is rendered as
  `blend` and counted (`interpolation_fallbacks_total{channel}`, logged as
  `interpolation_fallback` at most once per 10 s with the count and the last flow's time).
  This is the degradation under GPU contention: the channel stays on time and the recording
  does not drop. Without contention steady play at 25 % and 50 % has no fallbacks. Two
  cases do: the first 1–3 grains of a play that starts within about two flow times of its
  cue (lab A16: 22 ms per flow), and a few grains when the replay alone saturates the GPU
  (75 % on an A16: 16 of 1100 grains in 30 s).

### 5.4 Audio

- At 100 %: audio plays normally, frame-accurate with video.
- Below 100 % (default `slowmo_audio=mute`): audio fades out over 2 frames. Options:
  `mute` (default), `stretch` (pitch-preserving time-stretch, phase vocoder with WSOLA
  fallback), `follow` (plain resample, pitch changes — for effect only).
- Above 100 %: `mute` or `stretch`.
- A channel that stands still (paused, cued, ended with *freeze* or *black*, speed 0) is
  silent in every mode: its audio fades out over 2 frames and fades in over 2 frames when
  it plays or goes live (1.5.0; it repeated the frame's samples before). Live is unchanged.
- Audio comes from the camera being played (angle switch switches audio), or from a
  fixed "atmos" camera (configurable per channel).
- **Audio channels**: `REPLAY_AUDIO_CHANNELS` (1–16, default 2) per camera and per channel.
  A camera's audio flow is read with that many channels (more are dropped, missing ones are
  silent, a mono flow fills channels 1 and 2), stored, played, crossfaded and stretched per
  channel, and each channel's audio flow and NMOS source have that many (`M1` for 1; else
  `L`, `R`, then undefined `U03`…). Stored frames keep the channels they were recorded with
  (the number is read from each frame's samples), so a recording or clip made with another
  setting plays: channels it has are kept, others are silent; uploads are stored as stereo.
  The aux track stays a stereo pair on channels 1 and 2 (the mean on a single channel). A
  clip's exported WAV has the setting's channels. The status has `audio_channels`.
- **Playlist transitions** (1.6.0, §7): a transition into an entry crossfades the two entries'
  audio over `audio_frames` with **equal power** (`out = cos(π/2·t)`, `in = sin(π/2·t)`,
  `t = (n + 0.5)/S` per sample over the crossfade's `S` samples). Two entries are different
  moments or cameras, uncorrelated programme: equal power keeps the loudness across the join,
  where a linear crossfade dips by 3 dB in the middle. Both gains are continuous and start and
  end within half a sample step of 1 and 0: no click. Each side reads its own audio at its own
  position with its own speed and mode; an entry with `own_audio` off is silent (with the 2-frame
  fade). A channel that stops during a crossfade ends it with a 1-frame fade of the outgoing side.
- **Aux track** (1.6.0): a playlist's `aux` plays under its entries while the channel is on
  the playlist and not live: a clip's audio (IN to OUT) or an **audio item** (§7). It starts at
  its beginning when the playlist starts (play, cue, shotbox, idle) and runs at 100 %, whatever
  the entries' speeds; with `loop` it starts again at its end, else it stops. Its gain per sample
  is `level_db` × duck × end fade × edge: the **duck** ramps in dB to `duck_db` (−60…0, default
  −12) over `attack_ms` (200) while the current entry's own audio is audible (own audio on, not
  muted by slow motion or a stop; the outgoing entry's during a crossfade) and back over
  `release_ms` (500); the **end fade** is linear to silence over the playlist's last
  `fade_out_frames` (50; from the countdown `playlist_remaining_ns`; a looped or idle playlist does
  not end, so it does not fade); the **edges** are 5 ms fades at the source's start, end and loop point. Paused, cued or
  stopped the aux pauses with the channel (2-frame fades). CPU only: per grain one read (a ring
  frame's audio or a `pread` of the item's file) and a few operations per sample.

### 5.5 Timecode

- The ANC sender carries SMPTE 12M timecode (ATC, same payload format as
  mxl-test-player/mxl-decklink; the grain is the RFC 8331 payload from the Length
  field on, as MXL docs/Architecture.md stores it: Length at byte 0, ANC_Count,
  F, reserved, the packet at byte 6; 1.7.2): either the **source** timecode (recording TAI time
  of the frame being shown — so downstream systems see when the action happened) or
  the **output** time of day; configurable per channel (default source).
- Interlaced house (1.8.0): the ANC flow runs at the field rate (declared 50/1 or
  60000/1001), one grain per field with the same index as the video field: grain 2k
  with F = 0b10 (line 10), grain 2k+1 with F = 0b11 and the field mark (line 572), the
  frame's timecode in both. The field mark is bit 59 at 25 frames and bit 27 at 29.97
  (SMPTE ST 12-1). The 29.97 timecode is non-drop-frame (as before; drop frame is not
  offered).
- The same value is shown in the UI.

---

## 6. Interpolation engine (CUDA port of Futatabi)

### 6.1 Algorithm

Port Futatabi's interpolation pipeline from OpenGL compute shaders to CUDA, keeping
the algorithm and its parameters:

1. image pyramid (grayscale/luma, several levels);
2. **Dense Inverse Search** patch optimisation per level (inverse compositional
   search on overlapping patches);
3. densification (patches → per-pixel flow);
4. **variational refinement** (iterative solver);
5. forward and backward flow between the two source frames;
6. **occlusion-aware interpolation** at phase `t ∈ (0, 1)`: splat/warp both frames
   to time t, handle holes and occlusions as Futatabi does, blend.

- Arbitrary `t` per output frame (no frame-doubling restriction).
- **Flow reuse**: the flow pair between two source frames is computed once and reused
  for every output frame between them (e.g. 3 output frames at 25 %); cached per
  channel.
- Operating resolution of the flow (full, half) and number of pyramid levels are
  configurable quality presets (`fast`, `balanced` default, `quality`).
- The port is a derivative work of Futatabi: GPL-3.0-or-later, original copyright
  headers kept.

### 6.2 Flow modules

The flow step (1–5) is a module behind one interface:

- `dis-cuda` (default): the CUDA port above.
- `ofa`: NVIDIA's hardware optical flow engine via the Vulkan extension
  `VK_NV_optical_flow` (the route used by FFmpeg's `fruc_vulkan` filter), grid 2×2
  or 4×4, upsampled to a dense flow; interpolation (step 6) stays in CUDA. Purpose:
  free the CUDA cores for other media functions sharing the GPU. Available on
  Ampere and newer (A4000, L4).
- Selectable per channel; the UI shows which module is active and its timing.

### 6.3 Performance targets (to be measured and recorded)

- A4000 and L4: number of concurrent 1080p50 `interpolate` channels with
  `dis-cuda` `balanced` and with `ofa`; feasibility of 2160p50.
- Per output frame: total GPU time (decode + flow + interpolation + pack) < 50 % of
  the frame period at the target channel count; zero late output grains over 1 h.
- GPU utilisation (SM, OFA engine, memory) per channel, published in the README.

### 6.4 Reference harness (required)

- Build original Futatabi (OpenGL/EGL) in a separate CI/test image (GPL, same license).
- A tool runs the **original** and the **port** on the same frame pairs and phases
  (test sequences: sports clips from Futatabi's sample data or own recordings,
  synthetic moving patterns) and compares output frames with PSNR and SSIM.
- Acceptance: port vs original PSNR ≥ 40 dB (or another threshold justified in
  `IMPLEMENTATION_PLAN.md` after first measurements) on all test sequences; any
  systematic difference explained.
- The same harness compares `dis-cuda` vs `ofa` (quality and speed) and writes a
  report to `docs/benchmarks/`.

---

## 7. Clips, library and files

- **Create clip** from IN/OUT on a channel: stores camera(s), IN, OUT, speed,
  name, colour, tags; its motion and audio mode are empty (the channel's when it
  plays) until set on the clip. Option "all angles": one clip per
  camera at the same range (grouped).
- Clips reference buffer frames (protected, §4.3); **Export** writes a clip to a
  file (intra-frame mezzanine, e.g. ProRes 422 HQ or JPEG MOV, plus WAV) for
  archiving; **Consolidate** copies a clip into library storage so the ring can be
  released.
- **Upload** files (video/still) like mxl-test-player: converted at upload to house
  format (raster and rate: house frame n shows the source frame whose start is nearest
  to n / rate, so the duration and the audio sync stay; a repeated frame is stored once
  in memory; a file that cannot be decoded or scaled fails with a reason; 1.8.1; streamed
  to disk and converted frame by frame with bounded memory, 1.8.2; logged as `upload_started`,
  `upload_stored` and `upload_failed` with the file name and no other client data, 1.8.3) and stored as JPEG frame sequence + PCM, so they behave exactly like buffer
  clips (any speed, interpolation, frame-accurate). A file with an audio stream and no
  video (WAV, MP3, AAC, FLAC: anything FFmpeg decodes) is an **audio item** (1.6.0):
  resampled to 48 kHz stereo float and kept as `<library>/audio/<id>.f32` (ids `audio-N`;
  `GET /api/v1/audio`, `GET`/`PUT {"name"}`/`DELETE /api/v1/audio/{id}`; deleting one removes
  it from the playlists that use it as aux). Items are files: they are not in the config export.
- **Playlists**: ordered clips with per-entry speed, end action, auto-advance;
  next clip preloaded; cut transitions in v1, **mix** transitions since 1.6.0. A playlist can **loop** (1.6.0): after its
  last entry it starts again at its first (`loop` in the API, the catalog and the config
  export). With `loop` on, the last playable entry's `freeze` or `black` acts as `next`
  (the list wraps and plays on); that entry's own `loop` (the clip repeats) and
  `return-to-live` still apply.
- End action per clip: `freeze` (default), `black`, `loop`, `next`, `return-to-live`.
- **Post-roll** per clip (1.8.7-lm.13, as on an EVS LSM): `post_roll` (bool, default true) in the
  clip JSON (`GET /api/v1/clips`, `GET /api/v1/clips/{id}`, the answers of `PATCH` and `copy`),
  `PATCH /api/v1/clips/{id}`, optionally `POST /api/v1/clips` (all its clips), the catalog
  (column `post_roll`, 1 for the clips of an older catalog) and the config export (an import
  without it: true). A new clip, an upload, a rendered clip and an import without the field get
  true; a copy keeps its clip's. When a clip with post-roll reaches its OUT playing forward and
  its end would be a **freeze**, the channel does not freeze: it plays on through the recording at
  the same speed, as if the clip had been uncued at that moment (§8.2a *Uncue*: clip and playlist
  let go, IN and OUT cleared, shot `playing`), until the operator pauses, cues something else or
  goes live. A freeze here is the clip's own `freeze` played alone, or the end of a playlist on its
  last playable entry's `freeze` (or `next` with no entry left; not looped). Not for `black`,
  `loop`, a next entry played or cued, `return-to-live`, a looped playlist's wrap, the idle
  playlist, or a freeze at which an idle playlist starts. Only where the recording goes on: the
  channel's camera has a frame within two frames after OUT and newer than OUT. A clip of an
  upload or a rendered clip (camera 0, the library), and a clip whose OUT is the newest recorded
  frame or beyond it, freeze as before. The frames after OUT are read ahead before OUT, and with
  no next clip planned the decode worker decodes on past OUT, so the channel does not stall
  there. With post-roll the countdowns are unchanged up to OUT; after it the channel has no clip,
  so `clip_remaining_ns` and `playlist_remaining_ns` are null. Logged as `post_roll`. With
  `post_roll` false the clip ends as before.
- **Skip**: an entry's `skip` (default false; the API, the catalog and the config export) makes
  playback pass over it as over a deleted clip: the end of the entry before, Next, a loop's wrap,
  the idle playlist and the first entry of a cue all take the entry after it; it is left out of
  `duration_ns` and the countdowns. Cueing it on purpose (`index`) still plays it.
- **Next**: transport command `next` (`POST /api/v1/channels/{n}/transport {"command":"next"}`)
  on a channel on a playlist cuts to the entry that plays next (skipped entries and deleted clips
  passed over; a looped or idle playlist wraps) at once: a playing channel plays it on, a paused
  or cued one is cued on it. 409 when the channel is not on a playlist or no entry follows. The
  status has `playlist_next` per channel: that entry, −1 none.
- **Edits while playing**: a playlist can be changed while a channel plays it (`PUT`, every
  field). The channel stays on its entry (the same clip nearest its old place) and its next
  entry, end action, transition and countdowns follow the new list from the next grain. When
  the playing entry is removed, its clip plays on to its OUT and the entry now in its place
  follows (it plays on); until then `playlist_index` is −1.
- **Marks** (like an EVS cue point): `POST /api/v1/marks {"channel": n}` marks the channel's
  position on its camera, `{"tai_ns", "camera"}` a given point (`name` optional, default
  `M<n>`); `GET /api/v1/marks` (`id`, `name`, `tai_ns`, `tc`, `camera`, `channel`,
  `created_ns`), `PUT /api/v1/marks/{id} {"name"}`, `DELETE /api/v1/marks/{id}`, `DELETE
  /api/v1/marks` (all). Shared by every operator and kept in the catalog; the newest 500 are
  kept. A mark older than the buffer stays listed.
- **Transitions** (1.6.0). Each entry has a transition **into** it from the entry before (the
  edit-list convention; the first entry's applies when a looped or idle playlist wraps to it):
  `transition` `cut` (default) or `mix`, `transition_frames` (a mix: 1–250, default 25),
  `audio_frames` (the audio crossfade, 0–250; −1, the default, is the mix's length, 2 frames on a
  cut, so a cut does not click; 0 is a hard audio cut)
  and `own_audio` (default true). A transition takes `L = max(transition_frames, audio_frames)`
  frames and starts on the grain where the outgoing entry has `L` grains left to its OUT at
  its speed, when that entry continues into the next one with *next* and auto-advance (or the
  loop wrap, or the idle playlist); otherwise the join is a cut as before. `L` is at most the
  incoming entry's length less 2 frames (so its own join still gets the default crossfade), and
  at most the outgoing grains left when it starts: a transition always completes. At that grain the
  channel **moves to the incoming entry** (clip, index, speed, modes, status, countdowns) and
  keeps the outgoing side as it plays on to its OUT (and holds there). The two entries overlap
  by `L`: the countdowns and `duration_ns` take it off. Grain `k` of an `N`-frame mix shows
  `(k+1)/(N+1)` of the incoming picture over the outgoing (never a pure picture inside the
  mix); each side shows its nearest source frame at its own position, as `repeat` (exact at
  100 % on a house-rate camera; a side is not interpolated inside a mix). On the GPU the two
  JPEGs are decoded and blended by the blend path without a flow (one extra nvJPEG decode per
  grain of a mix, nothing outside one); on the CPU in 1/1024 steps. A cut with `audio_frames`
  cuts the picture at the start of the overlap and crossfades the audio over it. The audio is in
  §5.4. Per channel the status has `own_audio`, `transition` (`null` or `kind`, `frames`,
  `audio_frames`, `done`) and `aux` (`null` or `source`, `gain_db`, `ducked`, `position_ns`);
  `mxl_replay_transitions_total{channel,kind}` counts them and `transition` logs each.
- **Aux track** per playlist (1.6.0, §5.4): `aux` `{source, level_db, loop, fade_out_frames,
  duck_db, attack_ms, release_ms}` in `POST`/`PUT /api/v1/playlists` (a partial object on `PUT`
  changes only its fields; `source` `""` removes it), the answers, the catalog and the config
  export. `GET /api/v1/playlists` adds each playlist's `aux_source`.
- **Idle playlist** (1.6.0): per channel `CH<n>_IDLE_PLAYLIST` (a playlist id; Settings;
  `POST /api/v1/channels/{n}/idle-playlist {"playlist": id}`, `""` clears it; kept in the
  state directory and the config export; deleting the playlist clears it). It plays, looped:
  - when it is set on an idle channel: stopped, ended or black, or playing its idle playlist.
    A live, scrubbed, playing, cued or paused channel keeps its shot; the idle playlist is armed and
    starts at the next clip end, stop or playlist end. Also at start, once the buffer is indexed;
  - when the channel is **stopped** (`stop`: `POST /api/v1/control {"action":"stop"}`,
    transport command `stop`, *Stop* in the shotbox and the transport widget; a paused idle
    playlist plays on). Without an idle playlist, `stop` ends the shot where it stands
    (`ended`, paused); a live channel stays live;
  - when a clip or a playlist ends: in place of `freeze` and `black`, and of the end of a
    playlist (`next` after the last entry, not looped). `loop` and `return-to-live` keep
    their behaviour; an entry without auto-advance still waits cued.
  In the idle playlist every entry plays on (end actions and auto-advance are not used) and
  it starts again after its last entry. A cue, a play, live or a pause take the channel as
  before. Status per channel: `idle_playlist`, `idle` (it plays now); log `idle_playlist`.
- Library search by name/tag/camera/time; thumbnails per clip.
- **Tag list** (docs/concepts/clip-tags.md): the tags shared by every screen, no groups.
  `GET /api/v1/tags` answers `{"tags":[{"name","clips"}]}`: every tag of the list or of a
  clip with the clips that have it, most used first; `POST {"name"}` adds one (nothing when
  it is there, any case); `PUT {"tags":[…]}` replaces the list (a tag is 1–40 characters
  without commas, none twice, case-insensitive; 400 otherwise); `PUT
  {"rename":{"from","to"}}` renames one on the list and on every clip (into an existing tag:
  the two become one; answers `renamed`, the clips changed). Kept in the catalog
  (`index.sqlite`) and the config export (`tags`); until one is stored the list is a default
  (Goal, Chance, Save, Foul, Card, Offside, Corner, Free kick, Home, Away, Crowd, Coach).
  Clips keep their `tags` as a comma list.
  A tag has a **colour** (1.8.7-lm.14): `colour` in each tag of `GET` (`"#rrggbb"`, `""`
  without one); `PUT {"colour":{"name","colour"}}` sets it (`""` takes it away; anything but
  `#rrggbb` is 400), `POST {"name","colour"}` adds a tag with one. Kept by the tag's
  lower-case name apart from the list; a rename takes it along (onto a tag without one);
  in the config export as `tag_colours` (`{"<tag>":"#rrggbb"}`).

---

## 8. User interface

### 8.1 Shotbox (main screen — clean and simple)

- A grid of large buttons, one per clip (or playlist), each with thumbnail, name,
  duration and speed badge. Grid size adapts to the screen; pages/banks of buttons.
- **Target channel** selector at the top (1 or 2), with a live thumbnail of that
  channel's output.
- One click on a button **cues** the clip (button turns yellow), a second click
  **plays** (green, with progress bar); while playing, a click **pauses**. When it
  ends: grey with the end action applied. Option "play on first click".
- Nothing else on this screen except: big **Back to live** and **Stop** buttons, speed preset
  buttons, the countdowns, the filter, and a small status line (recording OK, storage, GPU).
- Keyboard: number keys select buttons, Space play/pause, Enter cue/play.
- **Countdowns** (1.6.0) for every channel: the playing time to the clip's OUT and to the
  playlist's end at the speed set (status `clip_remaining_ns`, `playlist_remaining_ns`; null
  when there is nothing to count or the speed never gets there: 0, or an entry that loops).
  The playlist ends after the first entry that does not end with `next`, else after its last
  (looped or idle: the end of this pass); the time an entry waits cued is not counted. The
  countdown turns red under 5 s while the channel plays. Also in the transport widget.
- **Filter** (1.6.0): all, clips, or playlists (kept in the browser).
- A playlist's button stacks the thumbnails of its first three clips (1.6.0;
  `GET /api/v1/playlists` gives each playlist's `clip_ids`).
- **Stop** (1.6.0) next to *Back to live*: the idle playlist (§7).

### 8.2 LSM / edit screen

- Camera row with live thumbnails (low-rate) and recording state; click selects the
  camera for the active channel (angle switch). In JPEG mode, while the channel is not
  live, the row is **synced**: every camera shows its stored frame at the channel's
  position (the synced pick of §8.9, `…/preview.jpg?tai_ns=`), with that frame's
  timecode or NO FRAME, the whole row swapped together. Live, or in WebRTC mode, the
  row shows the live pictures.
- The page's channel is its operator's primary channel (§8.9); the channel picker sets
  the operator's control.
- Channel monitor (low-rate JPEG preview, or the full-motion WebRTC mosaic of §8.6;
  full-motion preview also via mxl-webrtc-monitor routed to the channel output).
- Timeline of the buffer with markers for clips; scrubbing by drag, mouse wheel
  (frame/second), keyboard (←/→ frame, shift = second).
- Buttons: IN, OUT, Go IN, Go OUT, Play, Pause, Live, Create clip (the channel's camera,
  all angles, or a chosen set of angles), speed fader with presets. The channel modes are in Settings (§8.3, 1.5.0).
- Clip inspector: edit IN/OUT frame-accurately, speed, modes, end action, name,
  colour, tags.

### 8.2a Operator screen (`/operator`)

A second page, made for one operator at an LSM position: no navigation, one 1920×1080
stage scaled to the screen (F: full screen). It is its own Vue 3 + TypeScript app in
`operator-ui/`, embedded like the main UI when `operator-ui/dist/index.html` exists, and
uses only the API of §8.5 and §8.9.

- `GET /operator?operator=<n>` (default 1). With operators (§8.9) it shows that
  operator's channels and control is the server's (`POST /api/v1/operators/{o}/control`);
  on a server without operators it shows every channel and keeps control in the browser.
- Top: one monitor per channel with its header (letter A, B, … in the operator's order,
  label, a mode word: LIVE, CUED, PLAY, PAUSED, END or BUFFER; what it is on: playlist and
  entry, clip, following live, or how far behind live). On the monitor, as plain text
  without boxes: the camera top left, and at the bottom, small and half transparent, the
  loaded clip's name with the time from its IN and to its OUT (source time; "+" once past
  OUT, red in the last 5 s while it plays) and the speed while playing. An inner frame says
  the mode (yellow cued, green playing a clip); the tally stays the outer border. The
  channel's timecode is in the strip under the transport buttons.
- Uploads: *Upload* in the clip bin's header (several files) or files dropped on the bin
  send each file in turn to `POST /api/v1/uploads` (named after the file) with a card in the
  bin showing the sent percentage, then *Converting…*. A video or still becomes a clip and is
  selected; an audio file becomes an audio item.
- Aux track: the settings button (⚙) at the end of the playlist bar (a dot when the playlist
  has an aux track) opens a panel under the bar with the aux source, level and loop: pick the source (audio items, then clips), *Upload audio* (the uploaded
  file becomes the aux track), level, duck and loop (`PUT /api/v1/playlists/{id}` with a
  partial `aux`). A clip or an audio file dropped on the open panel sets it as the aux track.
- Audio meters: plain white bars, low on the right of each channel's monitor above the OSD
  line (its output, after the speed's audio mode, the mix and the aux track; about a quarter
  of the picture's height) and small on each camera tile (its input), one bar per audio
  channel (`REPLAY_AUDIO_CHANNELS`, §5.4) in pairs, thinner with more channels; with more
  than two, the monitor's meter numbers each pair with its first channel (1, 3, 5, …) under
  it. A meter's size is fixed for the setting. With operators (§8.9) a camera tile's meter is
  the camera at the synced pick (`multiview.cameras[].audio_peak_db`): its stored audio where
  the channel plays, none while it stands still. The status has `audio_peak_db` per camera and per channel,
  one value per audio channel: the sample peak over the last grains of about 150 ms (4 at
  25p, 8 at 50p or more), in dBFS with one decimal, −100 when silent or when no grain came
  for 0.5 s. The page rises at once, falls at 20 dB/s and holds the highest peak for 1.5 s as
  a line. Scale −60 to 0 dBFS.
- No layout shifts: cueing, playing, uncueing, selecting or a speed change move nothing
  else on the screen. A control that changes its words keeps the width of its longest one
  (IN / Trim IN, OUT / Trim OUT / OUT · new clip, the mode word), one that comes and goes
  keeps its place (*Save*, the OSD lines), the header has a fixed height, a clip's or an
  entry's state tag sits on its thumbnail, and the selected clip's panel has one height
  (its tags scroll sideways on one line). Only the timeline's contents move, when it zooms
  to a clip.
- Timers (timecodes, the time from IN and to OUT, the timeline's position, a clip's
  progress) count frame by frame: each status push is applied when it arrives, and between
  pushes the page carries a channel's position on from its speed, in whole frames, once per
  house frame; a playing clip's estimate stops at its OUT until the push says what came next.
  A push slightly behind what is shown (up to 3 frames) holds the display instead of stepping
  it back; a larger jump shows at once. The pushes still carry every state change (another
  screen, tally, a playlist's next entry, the end of a clip) and correct the estimate.
  and a playback strip: the recent buffer (20 min, longer when the position or IN is
  older; clip markers, IN–OUT range; click or drag seeks; with a clip or playlist entry
  loaded, that clip and 10 s around it, its stored IN/OUT dashed), IN, OUT, Go IN, Go OUT,
  back 5 s, Play/Pause, Live, the speed fader and the speeds 25–100 %. Red border:
  the channel's tally is red. Blue header: the channel under control.
- Speed fader, mouse only (no keys): 0–100 %, or 0–200 % with the *200%* setting (kept in
  the browser; 0–100 % then keeps two thirds of the travel); snaps to 25, 33, 50, 75, 100 %
  within ±2 % (Alt: no snapping); wheel ±1 % (Shift ±10 %); at most 20 speeds a second
  while it moves. On a cued, paused or ended channel the first move plays, as a lever does.
  When the speed differs from the loaded clip's (or playlist entry's), *Save … to clip*
  (*to entry*) stores it, as an LSM's lever and ENTER.
- Behringer X-Touch One (Web MIDI, Mackie Control mode; *X-Touch* in the tools, the page
  reconnects it without a prompt) on the channel under control: fader speed (the motor
  follows); wheel 1 frame, 5 frames or 1 s a detent (*Scrub* cycles); arrows select a clip
  in the bin, the middle button cues it; Play play/pause, Stop pause, Record live; ◀◀ ▶▶
  spool by steps of the position (2×, 5×, 10×, each press the next); Fader bank ◀ ▶ camera;
  Channel ◀ ▶ control A/B; Marker IN, Nudge OUT; Cycle MARK (REC held: go to mark), Drop / Replace the
  previous / next mark, Click Next, Solo Skip next (their LEDs lit when there is a mark in the
  buffer or a next entry); F1–F6 cameras 1–6, with the top REC held
  7–12. The scribble strip shows channel, speed and camera or what a button did (red on air),
  the timecode display the channel's timecode; LEDs show the state. `operator-ui/src/lib/xtouch.ts`.
- Marks: *MARK* (key M) marks the channel's point on air; Shift + MARK (Shift+M, a Shift-click,
  or Cycle with the X-Touch's REC held) goes to the newest mark, and pressed again within 4 s to
  the one made before it (it wraps), as an LSM recalls its last cue; ‹ › (keys `,` `.`) go to the mark
  before or after the channel's position, the list button lists every mark (newest first; one
  out of the buffer dimmed; × deletes, *Clear all*). Marks in view are yellow flags on each
  channel's timeline; a click on one goes there. Going to a mark lets go of a loaded clip, puts
  the mark's camera on the channel and pauses on its frame (Space plays from it).
- Playlist on air: the header says the next entry; *Skip next* (key S) skips it (again: the one
  after), *NEXT* (key N) cuts to it now. In the sidebar ⊘ skips an entry or plays it again (a
  skipped entry is dimmed and struck through, tagged SKIP); NEXT tags the entry from
  `playlist_next`. Every playlist edit works while it plays.
- *Uncue* in the header of a channel with a clip or playlist: transport command `uncue`
  (`POST /api/v1/channels/{n}/transport {"command":"uncue"}`): the channel lets go of its clip
  or playlist and stays where it is (a playing one plays on in the buffer, otherwise paused);
  its IN and OUT are cleared, as an LSM's uncue does. A live channel is unchanged. Going live
  (or a clip ending to live) with a clip or playlist loaded uncues it the same way, IN and OUT
  included; an IN or OUT marked in the buffer without a clip stays on live.
- A camera (a tile, keys 1–9) on a channel with a clip loaded and its marks within 10 s of it
  puts the clip on that camera too (`PATCH /api/v1/clips/{id} {"camera"}`: the same range on
  the other angle, landing on its recorded frames, in every playlist with the clip).
- OUT after an IN makes the clip and cues it on the channel, paused at its IN: IN,
  OUT, Space plays it.
- IN/OUT of a clip: with a clip (or playlist entry) loaded on the channel and the marks
  within 10 s of it, IN and OUT are the clip's. Marking IN or OUT stores it in the clip at
  once (`PATCH /api/v1/clips/{id}`), with no save step; the toast names the other playlists
  that have the clip. OUT before IN is refused and the clip stays. Marks further from the
  loaded clip are a new shot: the clip stays, and OUT makes and cues a new one. To change one entry only, *Make a copy* first (an entry of
  the open playlist on a channel: a new clip from the channel's marks named
  "<clip> (<playlist>)" with the clip's speed, colour, tags and end; the entry plays it and
  is cued again at its IN). There is no separate *Clip* button or C key.
- Every camera below, small. In JPEG mode with operators, the operator's synced pick at
  the position of the channel under control (`multiview.cameras`); otherwise the live
  pictures. A tile marks the operator's channels on that camera; a click sets the angle
  on the channel under control.
- Clip bin (newest first; each clip with its IN time, hh:mm:ss; filters by tag, search; the tag chips are the 8 most used tags,
  several filter with AND; other tags through the search): a click selects, a double-click or
  Enter cues on the channel under control (a shotbox click, not repeated on a clip
  already cued there). Each clip's speed is a badge: a click opens the presets. Its ⋯ menu:
  *Duplicate* (`…/copy`; the copy is selected) and *Delete* (a second click confirms; it
  says which playlists have the clip, whose entries are then skipped, and which channels
  have it loaded).
- Under the bin, the **selected clip** (a click; the clip OUT made is selected): its name
  (Enter or leaving the field renames it), camera, IN, length and speed, the channels it is
  on; its tags (× removes), the 8 most used tags it does not have (+ adds), and a box that
  lists the tags containing what is typed (↑/↓, Enter) or *Create* a new one, which joins
  the shared list.
- Sidebar: the open playlist (entries with state, drag clips in, reorder, remove, loop; while
  dragging, a line with "Add here · n" or "Move here · n" shows where it lands, none where a
  moved entry would stay, the dragged entry is dimmed and the list scrolls near its edges;
  add the selected clip, cue on each channel) or, from the picker, the list of every
  playlist in its place. Each entry's speed is a badge with the presets and *Clip* (the
  clip's speed; dashed with a link while equal to it); *All speeds* sets every entry (an
  LSM's "edit all"). A pill between two entries sets the transition into the second: cut,
  or a mix of 12, 25, 50 or any 1–250 frames. A click opens an entry: its clip's IN/OUT,
  end, auto-advance, *Cue on A/B* from that entry, *Make a copy* (when it is on a channel).
  Entry edits read the playlist, change the entry and store all entries (`PUT`).
- Keys on the channel under control: A/B and Tab control, 1–9 angle, Space, I/O, [ ],
  L, P, Enter, ←/→ (Shift 1 s), F, ?; feedback appears on that channel's monitor.

### 8.3 Other pages

Library (clips, uploads, conversion queue, export; audio items, 1.6.0), Playlists (per
entry the clip's IN thumbnail, the transition in and own audio; the aux track, 1.6.0), Cameras (inputs,
phase groups, buffer settings, storage status), NMOS, Settings (per channel: motion,
audio and timecode mode, lock to the first channel, play on red light (§8.8) and the
tally; config import/export as one JSON document) — like the siblings.

### 8.4 Controllers

- Keyboard shortcuts (configurable map).
- Optional: USB jog/shuttle controllers via the browser's WebHID API (e.g.
  Contour ShuttlePro), mapped to scrub, speed and buttons; a Behringer X-Touch One
  (Mackie Control) via Web MIDI: fader for speed, wheel for jog and shuttle. Out of scope: dedicated
  LSM remote panels.

### 8.5 API

REST under `/api/v1/…` (cameras, channels: transport/position/speed/angle, clips,
playlists, library, uploads, exports, config) and WebSocket `/api/v1/events`
(positions, states, thumbnails at low rate, alarms) so several UIs stay in sync and
other systems (e.g. a control surface or a vision mixer macro) can drive the replay.
Clips are read with `GET /api/v1/clips/{id}` (404 for an unknown id), edited with `PATCH /api/v1/clips/{id}` (also `camera`, one of the inputs; not for an upload's clip; `post_roll`, §7), duplicated with `POST /api/v1/clips/{id}/copy {"name"?}` (the
same fields under a new id, named "<name> (copy)" by default, protecting the same range; deleting either keeps the
other's) and playlists read, replaced and
deleted at `/api/v1/playlists/{id}` (with the entries' transitions and the `aux` track, 1.6.0);
audio items are listed at `/api/v1/audio` and renamed or deleted at `/api/v1/audio/{id}`; `POST /api/v1/playlists/{id}/play {"channel"}` plays one
and `…/cue` cues its first clip, paused (a shotbox click on it then plays); both take an optional `index` (0-based) to start at that entry instead. Low-rate JPEG previews are served per channel,
per camera and per clip (`…/preview.jpg`, `/api/v1/clips/{id}/thumbnail.jpg`; in the
WebRTC mode of §8.6 only the clip thumbnails, and `/api/v1/preview/map`); the
status carries the timecodes the UI shows (§5.5), formatted by the server.
Operators and their multiview have their own endpoints (§8.9).
`/livez`, `/readyz`, `/statusz`, `/metrics` on `WEB_PORT`. HTTP starts before the
retained segments are indexed: `/livez` answers at once, while `/readyz` and the API stay
503 until the index is built and, when a registry address is set, until the node is
visible on the Query API.
`GET /api/v1/config/export` and `POST /api/v1/config/import` exchange one JSON
document. The one secret setting is `REPLAY_WORKER_TOKEN` (below): it can be set (environment, config file,
import) but is never read back, logged or exported.

**Render and export workers** (`docs/plans/remote-workers.md`, protocol `docs/worker-protocol.md`). With
`REPLAY_WORKERS` set, RIFE clip renders and clip exports run on an `mxl-replay-worker`; without it everything runs
here as before.

- `POST /api/v1/clips/{id}/render` and `POST /api/v1/clips/{id}/exports` take an optional
  `"where": "auto" | "local" | "<worker name>"` (default `auto`; 400 for an unknown worker name, for a worker with an
  engine other than `rife`, and for `local` when this server cannot run RIFE).
  - `auto`: a usable worker that offers the job: `rife` for a render, the export's format in its `formats` with
    export slots for an export. Renders take `ok` before `busy`, then the shorter render queue; exports a free
    export slot first, then the shorter export queue; then the order of `REPLAY_WORKERS`. None: here with
    `REPLAY_LOCAL_JOBS=fallback`, else the job stays `queued`.
  - `local`: here, also with `REPLAY_LOCAL_JOBS=never`.
  - a name: that worker; an `unauthorized` or `incompatible` one, or one that answers but does not offer the job
    (no `rife`, or not the export's format), fails the job; an unreachable one is handled as `auto` finding none.
- Render and export jobs (`GET /api/v1/renders`, `GET /api/v1/exports`) carry `"where"` (`"local"`, a worker
  name, or `null` while queued), `"worker"` (the worker's name or `null`) and `"phase"` (`queued`, `sending`,
  `rendering`, `encoding`, `fetching`, `done`, `failed`, `cancelled`). A local render is `rendering`, a remote one
  `sending` while sources go up and `rendering` while its results stream; a local export is `encoding`, a remote
  one `sending` while its pictures and audio go up, `encoding` while the worker queues or encodes it (`frames_done`
  follows the worker's frames encoded) and `fetching` while the file comes down.
- `GET /api/v1/workers` → `[{"name", "url", "state", "protocol", "version", "gpu", "queue": {"renders",
  "exports"}, "last_seen_ns", "error"}]`; `state` is `ok`, `busy` (no free render slot), `unreachable` (3 polls in
  a row without an answer, or none yet), `unauthorized` (401) or `incompatible` (protocol major, or neither `rife`
  nor an export format);
  `protocol`, `version`, `gpu`, `last_seen_ns` (TAI) and `error` are `null` when unknown. Polled every 5 s. The
  status carries the same array as `workers` and `"local_jobs": "fallback" | "never"`.
- A remote render's job key is `<NMOS node id>.<boot nonce>.<render id>`; the nonce is random hex made at each start,
  so a job of this run never meets a job an earlier run left on a worker with the same id. The replay picks the frames, makes the result clip and
  pushes the stored pictures itself; only the in-betweens' sources go up (`REPLAY_WORKER_MAX_MBPS`) and the
  in-betweens come back, in order, so the clip plays while it renders as before. A network error, a timeout, 502 or
  503 is retried after 1 s, 4 s and 15 s; 401, 409 and a worker's `failed` are not. A worker that restarted (404)
  gets the job again from the render head (`start_index`) with only the sources that rest needs. When the retries
  run out the render continues from the render head on the next usable worker, else here (`fallback`), else it
  fails and its clip is removed. The on-air policy (`REPLAY_JOBS_ON_AIR`) applies to local work only.
- A remote export's job key is `<NMOS node id>.<boot nonce>.<export id>`. The replay decides each output frame as a local export
  does (the stored frame A, and B with the phase where it blends) and sends each picture once, keyed
  `<camera>:<tai>`, and each frame's audio (`audio/<n>`; empty: silence) when the clip's audio is kept, with
  `REPLAY_JPEG_QUALITY`, `REPLAY_CODEC` and `allow_gpu` as here; the worker blends, encodes and muxes, so the file
  is the one a local export with the same encoder writes. Once the worker is done, the replay checks its free
  space for the file as for an upload (the file, the camera buffers' growth and 1 GiB; not enough fails the export
  with the reason and the worker keeps the file for `WORKER_KEEP_FILES_H`), downloads it to
  `<storage>/exports/<id>.<ext>.part` (a cut-off download resumes with `Range`), checks its size and SHA-256
  (`Digest`), renames it, writes the sidecar and deletes the job on the worker. Retries as for a render; a worker
  lost on the way starts the export again (from the first frame) on the next usable worker, else here
  (`fallback`), else it fails. Cancel (`DELETE /api/v1/exports/{id}`) deletes the job on the worker and the
  partial file.
- An export's sidecar (`<storage>/exports/<id>.json`) carries `"worker": "<name>"` when a worker made it; after a
  restart such an export reads back with `where` and `worker` set to that name, else `where: "local"`.

---

### 8.6 Previews: JPEG or one WebRTC mosaic (1.4.0)

`REPLAY_PREVIEW_MODE` selects how the UI shows cameras and channels. Never both.

- `jpeg` (default, unset): the pictures of §8.5, made on request.
- `webrtc`: **one mosaic** of every channel output and every camera input (phase 1),
  composed on the GPU (on the CPU without one) and encoded **once** as H.264 with NVENC;
  libx264 only when NVENC cannot be opened, which is logged (`preview_nvenc_unavailable`).
  The live camera and channel JPEG pictures answer 404; clip thumbnails and the camera
  picture at a position (`?tai_ns=`) stay. No audio.
  - Layout: channels at 640×360, three a row, then cameras at 480×270, four a row; the
    canvas is as wide as its widest row and is scaled down to fit 1920×1080 when taller.
    `PREVIEW_MOSAIC_SCALE` (1, or 2: read at start) multiplies every tile and that bound
    (channels 1280×720, cameras 960×540, within 3840×2160).
    Every edge is even. `GET /api/v1/preview/map` gives the mode, canvas size, frame rate,
    stream path, the WHEP and HLS URLs and each tile (`id` `ch<n>` / `cam<n>`, `kind`,
    `index`, `label`, `x`, `y`, `w`, `h`).
  - Rate: every house grain up to 30 per second, every second one above (25 at 50p).
    Each camera's reader and each channel's playout thread draw their own tile when their
    grain is due: from the grain already on the GPU (area average), else point-sampled on
    the CPU. Nothing waits for anything else; a tile may show parts of two pictures.
  - The UI opens one WHEP session per page and shows each picture as a `<video>` on that
    one `MediaStream`, cropped to its tile in every browser: a box with the tile's aspect
    ratio and `overflow: hidden`, the video in it scaled and moved by a CSS transform
    (CSS `object-view-box` crops only in Chrome and Edge).
  - The operators' multiviews (§8.9) are not in the mosaic: each operator with
    `OP<n>_MULTIVIEW` publishes its own stream `<prefix>/multiview-<n>` (below); their JPEG
    preview answers in both modes. The camera picture at a position (`?tai_ns=`, the synced pick) is a stored
    frame, not in the mosaic: it answers in both modes, so the LSM camera row stays synced;
    the live camera tiles come from the mosaic.
- **Preview contract** (platform §11.5 / D-185, as mxl-webrtc-monitor 1.3.0):
  - `PREVIEW_PUBLISH_URL` (`rtsp://` or `rtsps://` base, no path or credentials): set,
    the mosaic is published there (RTSP over TCP) and no MediaMTX is started; empty, the
    image's MediaMTX runs as a supervised child (restarted 1 s after it exits, doubling to
    10 s; SIGTERM and after 3 s SIGKILL on shutdown; SIGTERM when the replay dies), with
    RTSP ingest on `127.0.0.1:MEDIAMTX_RTSP_PORT`.
  - `PREVIEW_PATH_PREFIX` (default `mxl-replay`): the stream is `<prefix>/mosaic`, an
    operator's multiview `<prefix>/multiview-<n>`.
  - `PREVIEW_BITRATE_KBPS` (default 5000) and `PREVIEW_MULTIVIEW_BITRATE_KBPS` (default
    10000): the CBR bitrates of the mosaic and of each multiview stream, 500–50000;
    `PREVIEW_MULTIVIEW_MAX_HEIGHT` (default 1080, even, 360–2160): a multiview stream fits
    into a 16:9 box this many lines high. Read at start.
  - `PREVIEW_WHEP_URL` / `PREVIEW_HLS_URL`: public bases, `<base>/<prefix>/mosaic/whep`
    and `.../index.m3u8`; empty: the own MediaMTX on `NMOS_HOST_ADDRESS` (the page puts in
    its own host name).
  - The own MediaMTX's ports (8854 RTSP on localhost, 8689 WHEP, 8688 HLS, 8489 ICE UDP
    and TCP; no API or metrics) avoid mxl-webrtc-monitor (8554/8889/8888/8189/9997/9998),
    the FlowXer engine (8654/8989/8988/8289/9897) and mxl-multiviewer 1.4.0
    (8754/8789/8788/8389). They may not equal the web or NMOS ports (exit 78).
  - `/statusz` (and the status) has `preview`: `mode`; in WebRTC mode `publish` (`own` or
    `shared`), `publish_url`, `path_prefix`, `path`, `state` (`connecting`, `publishing`,
    `error`), `error`, `encoder` (`nvenc`, `x264`), `frames`, in own mode `mediamtx`
    (`running`, `restarts`), and `streams`: the mosaic (`kind` `mosaic`, `path`, `state`,
    `error`, `encoder`, `frames`), then each multiview stream (`kind` `multiview`,
    `operator`, the same fields, `width`, `height`). Metrics in §10.
- **Multiview streams** (WebRTC mode, one per operator with `OP<n>_MULTIVIEW`): the composed
  picture (§8.9) at the composer's rate (25/s at 50p), scaled (bilinear) to fit a 16:9 box
  of `PREVIEW_MULTIVIEW_MAX_HEIGHT` lines (default 1080: 1920×1080, not scaled for a 1080
  house) with its aspect kept, never larger than the house raster, even edges, H.264 with
  libx264 at `PREVIEW_MULTIVIEW_BITRATE_KBPS` CBR (default 10 Mbit/s; the picture is in host
  memory: no NVENC), published as
  the mosaic is. After each compose the composer hands the stream its latest picture and
  goes on (latest wins: a picture that arrives while the last is still encoded replaces it);
  the stream's thread (nice +10, as the composer) scales, converts and encodes it, its
  timestamps on the tile grid, and sends the last picture again after 500 ms without one.
  `GET /api/v1/preview/map` lists them in `multiview` (`operator`, `path`, `whep`, `hls`,
  `width`, `height`, `fps`; empty in JPEG mode).

### 8.7 Widgets (1.4.0, operator screens)

The contract of mxl-webrtc-monitor 1.3.0 §6.6.

- `GET /widgets` answers `[{id, title, params, min_size: {w, h}, version}]` (`params` a
  JSON schema of the query). It carries `Access-Control-Allow-Origin` for an `Origin`
  that `WIDGET_FRAME_ANCESTORS` lists (or `*`), and `Vary: Origin`; GET only.
- One list of widgets serves both routes: `/widgets` answers it and `/widget/<id>` accepts
  only its ids and checks the query against its `params`. A `channel` is an integer
  1..`REPLAY_CHANNELS`, a boolean `true`, `false`, `1` or `0` (schema `"type":"boolean"` with
  its `default`), a `playlist` a playlist id (`^[A-Za-z0-9._-]{1,64}$`; one that does not
  exist is shown as such, it may be deleted later).
- `transport` (`channel`, required; `clip`, default false; `presets`, default true;
  `min_size` 480×180, 480×160 before 1.6.0): one channel's label, state and timecode, the
  countdowns (§8.1), Cue (to its IN, paused), Play / Pause, Stop (§7), Live (E2E), the speed
  fader 0–200 % and, with `presets`, the presets. With `clip`: IN, OUT, Go IN, Go OUT, the
  marks and their length, and Create clip (IN to OUT on the channel's camera with the
  automatic name; at the protection cap, 409, the operator confirms and it is sent with
  `force`). Without the new params it looks as before.
- `clip-list` (`channel`, optional; `min_size` 400×300): the shotbox's buttons (§8.1) for the
  channel since 1.7.0: clips and playlists in shotbox order, with the shotbox's filter (all,
  clips, playlists; kept in the browser), thumbnails (a playlist's first three clips stacked),
  the state on the channel and the progress. A click is a shotbox click: it cues the clip or
  the playlist's first clip, the next click plays, the next pauses. Without `channel` the
  widget has a channel picker. (Before 1.7.0: clips only, newest first, with Load.)
- `playlist-editor` (`playlist`, optional; `min_size` 480×320): one playlist's entries, each
  with its clip's IN thumbnail, length, speed (1–200 %), end action, transition (*Cut*,
  *Mix 12*, *Mix 25*, *Mix 50*; 1.6.0), own audio (♪), up, down and remove, the aux track's
  source and level (1.6.0), and *Add a clip* (newest first; a new entry ends with `next` and
  auto-advances). Every change is
  saved at once (`PUT /api/v1/playlists/{id}` with the entries). Loop on/off (the playlist's
  `loop`, 1.7.0). Without `playlist` the widget has a playlist picker. A channel on the
  playlist marks its entry.
- `playlist-player` (1.6.0 only): removed in 1.7.0. Playlists play from `clip-list` as in the
  shotbox; the countdowns are on the `transport` widget, Loop on/off in `playlist-editor`.
- `timeline` (`channel`, required; `min_size` 600×180): the LSM tab's timeline (§8.2) for
  the channel: its camera's buffer, the clips as marks, IN/OUT and the position; drag to
  seek, the wheel ±1 frame (Shift ±1 s), the zoom; IN, OUT, Go IN, Go OUT, ±1 frame and
  Play / Pause, with the marks' timecodes and length.
- `operator` (§8.9): an integer 1..`REPLAY_OPERATORS`. `transport` and `timeline` take
  `channel` or `operator` (the schema says `anyOf` instead of `required: [channel]`),
  `clip-list` either or neither; with `operator` the widget works on that operator's primary
  channel and follows its control. A widget with `channel` keeps its own channel.
- `multiview` (`operator`, optional, default 1; `min_size` 480×300): the operator's composed
  multiview (its JPEG preview), or without `OP<n>_MULTIVIEW` its layout drawn from the
  previews; a click on a channel tile sets control, on a camera tile the primary's angle,
  Shift-click chooses angles for *Create clip*.
- `GET /widget/<id>?<params>[&theme=dark|light|transparent]` is the embedded page with only
  that widget, no app chrome, on the replay's own API (same origin). An invalid parameter
  answers 400, an unknown widget 404. These routes carry `Content-Security-Policy:
  frame-ancestors <WIDGET_FRAME_ANCESTORS>` (default `'self'`; `;`, `,` or control
  characters exit 78) and no `X-Frame-Options`.
- The page posts `{type: "widget-ready"}` once it shows the replay's status, and
  `{type: "widget-size", w, h}` then and on every resize, to `window.parent`.

### 8.8 Tally (NMOS IS-07; TSL UMD 5.0, 1.5.0)

Two paths feed one tally per channel (and per camera, IS-07 only); the engine plays on red
with what the status shows. The contract is the Livemotion stack's `docs/tally-is07.md`
§4.2.1 (lm-mxl-stack).

- **IS-07 (the stack's tally).** Per channel two boolean IS-07 receivers `<channel label>
  Tally Program` and `<channel label> Tally Preview` (`LSM A Tally Program`), per camera
  `<camera label> Tally Program`/`Preview` (`Cam 1 Tally Program`), §9. A controller
  connects them over IS-05 to the Program/Preview sources of the Source the channel is
  (the camera carries); the replay opens a WebSocket to `connection_uri`, subscribes every
  `ext_is_07_source_id` on it, sends `health` every 5 s and takes `state` messages
  (`payload.value`). One connection per URI, shared by every receiver on it.
  - Late join: the state comes with the subscription; until then off (link `ok`).
  - Lost link: the connection fails or closes, or no message for 12 s: off, link
    `lost`; the receiver stays activated and connects again by itself (1 s, doubling to
    10 s) with the same subscriptions. A subscription whose state never comes is lost
    after 12 s too.
  - Not connected (IS-05 `master_enable: false`): off, link `none`.
  - Numeric `tally`: Program 1 (red), Preview only 2 (green), both 1, else 0.
  - While a channel's IS-07 receivers are activated, its TSL tally is ignored (kept, and
    used again when they are disconnected).
- **TSL** (the replay without the stack):

- The receiver of mxl-webrtc-monitor 1.2.0 (a port of mxl-multiviewer's): `TSL_ENABLE`
  (default false), UDP on `TSL_UDP_PORT` (8914) and TCP with DLE/STX framing on
  `TSL_TCP_PORT` (8915), UTF-16 or ASCII text, `TSL_SCREEN` (-1: every screen) and
  `TSL_MAP` (`display:channel,…`; empty: display `i` is channel `i+1`). The ports sit next
  to the multiviewer's (8910/8911) and the monitor's (8912/8913). A port that cannot be
  bound exits 75. The source is the platform's tally controller.
- On the rising edge of red (LH, or the text tally) on a channel whose shot is cued or
  paused, the channel plays (the path of `POST /api/v1/control {"action":"play"}`), when
  `CH<n>_PLAY_ON_TALLY` is true (default; Settings, `POST
  /api/v1/channels/{n}/play-on-tally {"enable": bool}`, kept in the state directory and
  the config export). A steady red does not play again; live, playing, ended and idle
  channels are not touched. Each play logs `tally_play` with its `path`.
- With IS-07 only a red that rises on a live link plays: Program going from off to on
  between two states of one connection. The first state after an activation or after a
  lost link is the baseline and never plays (a reconnect that reports red again, or red
  that rose while the link was lost, does not play); a lost link never plays. Preview
  never plays.
- Status `lists_version` (1.8.7-lm.13): counts up at every change of the lists a client shows (clips, playlists,
  tags, marks, audio items; a successful write to their API, an import, a render's clip). A client reads its lists
  again when it changes, from the status the events WebSocket pushes, instead of polling them.
- Status (and the `/api/v1/events` WebSocket, which sends the status): `tsl_enable`; per
  channel `play_on_tally`, `tsl_lh`, `tsl_rh`, `tsl_text_tally`, `tally` (IS-07 as above;
  TSL: text, else RH, else LH), `tally_play_ns` (TAI of the last red-light play) and
  `tally_state` `{"program": bool, "preview": bool, "link": "ok"|"lost"|"none", "path":
  "is07"|"tsl"|"none"}`; per camera `tally` and `tally_state` (IS-07). Link changes log
  `tally_link`.
- Metrics: `tsl_packets_total`, `tsl_errors_total`, `tally_plays_total{channel,path}`
  (`path` `is07` or `tsl`), `tally_latency_seconds` (histogram: receipt − the state's
  `creation_timestamp`, IS-07).

### 8.9 Operators and multiview

Modelled on EVS LSM: a remote owns outputs, controls some of them, and has its own
multiviewer head; record trains and clips stay shared.

**Operators.** An operator is a control position: `index`, `label`, the `channels` it owns
(a channel has at most one owner; an unowned channel is an automation channel), the channels
it `controlled` now (in order; the first is the **primary**; always a non-empty subset of
`channels`; default its first channel) and `multiview` (its own multiview sender).

- `REPLAY_OPERATORS` (1–8, default 1), `OP<n>_LABEL` (`Operator <n>`), `OP<n>_CHANNELS`
  (a comma list; default for operator 1 every channel; with more than one operator every
  operator MUST set it) and `OP<n>_MULTIVIEW` (false). Exit 78 naming the key: a channel
  owned twice, an operator without channels, a channel outside 1..`REPLAY_CHANNELS`, an
  empty list element (`1,`), several operators without `OP<n>_CHANNELS`, an `OP<n>_*` key of
  an operator that does not exist (an import answers 400).
- Control changes only by an explicit action on that operator: the channel picker, the
  *next channel* key (default Tab), a WebHID button, `POST /api/v1/operators/{o}/control`.
  Tally plays, idle playlists, auto-advance and channel commands MUST NOT change it.
  `controlled` is kept in `REPLAY_STATE_DIR/config.json` as `OP<n>_CONTROLLED`; an invalid
  stored value falls back to the default, and that of an operator that does not exist is
  dropped.
- The operator count and ownership need a restart (import: `restart_required`); control
  applies at once; a label applies at once to the status and the overlay and needs a restart
  for the NMOS and MXL labels of a multiview sender. The export writes `OP<n>_CHANNELS`
  whenever it is not every channel in order.
- `controlled` is a list so that several channels can later be controlled together
  (EVS Multi-PGM); the UI sets exactly one.

**Synced pick.** The camera tiles follow the operator's primary channel at one position `P`
per composed picture: the channel's scheduler position at its last rendered grain (in a mix,
the incoming entry's); live, the TAI of the stored frame that grain showed (taken after the
grain's wait for the recorder).

- Each camera shows its stored frame nearest `P` within half its source period (an HFR
  camera: its nearest phase), else NO FRAME, never a distant frame.
- Live slack: a camera whose frame at `P` is not recorded yet (the recorder stores frame
  M−2 as grain M starts, and the pick samples at the grain boundary) shows its newest frame
  when that is at or before `P` and at most 4 house periods before it. A camera that stopped
  recording still shows NO FRAME. A replay (not live) keeps the strict rule.
- Camera 0 (uploads) has no TAI relation to the cameras: while the primary plays an upload
  clip, the camera tiles show NO FRAME.
- The pick is an index lookup (`FrameRing::nearestNs`); nothing is read from disk for it.
- `GET /api/v1/cameras/{c}/preview.jpg?tai_ns=P` (JPEG mode) is the camera's picked frame
  at `P` (a quarter-size decode, cached per stored frame), 404 when there is none, 400 for a
  value that is not a non-negative integer.

**Multiview** (per operator with `OP<n>_MULTIVIEW=true`):

- One v210 picture at the house raster. Writing and composing are separate: an output
  thread on its own grid writes the latest finished picture every house grain (two fields
  in an interlaced house) and never waits for a compose; a composer thread composes on the
  tile grid, every `mosaicStep` grains (25/s at 50p). A slow compose only shows a picture
  one tile period longer: a tile grain that begins while a compose still runs is skipped.
  Nobody waits for either (as a channel's playout). The composer and its workers run at a
  lower CPU priority than the channels' playout (nice +10).
- A compose draws only what changed: a tile whose picture changed, an overlay region
  (header left and right, a tile's frame, strip, caption and timecode) whose text changed;
  only those rectangles are packed into the new picture (a copy of the last one), the whole
  picture when they cover half of it or more. Tiles, bands of the large tiles and bands of
  the packing run on a few worker threads (a quarter of the CPUs, at most 3) while the
  composer thread draws the overlay.
- Layout (1080 reference, scaled to 720p and 2160p, even edges): a 60-line header; the
  operator's channels on top (two at 960×540; three or four a row when it owns more), each
  with a caption band under the picture (1/12 of its height: 44 lines); every camera below
  (four a row at 480×270; more a row, smaller, until the rows fit), each with a strip band
  above (1/12: 22 lines) and a caption band under the picture (1/8: 32 lines). The bands are
  outside the pictures and hide nothing. The lines left over are shared evenly before each
  row and after the last (two channels and four cameras: 36 lines each, 40 at the bottom).
- Channel tiles are scaled from the channel's last output picture (nothing is decoded
  again; an unchanged picture is not scaled again). Camera tiles are the synced pick,
  decoded scaled (JPEG DCT 1/4, VMX 1/8) through a decode cache shared by the operators; a
  tile whose `(camera, frame)` did not change is not decoded or scaled again.
- Overlays (a port of mxl-multiviewer's overlay; Blend2D and DejaVu Sans, an 8×8 bitmap
  font in a build without Blend2D), redrawn only when their text changes:
  - channel tile: the TSL tally border and a *controlled* outline (thicker on the primary)
    on the picture's edge; in the caption band its state (LIVE, PLAY with speed, PAUSE,
    CUE, …), label and output timecode;
  - camera tile: a thin border and NO FRAME on the picture; in the caption band its colour
    swatch, label and the shown frame's timecode; in the strip band a segment in a channel's
    colour for every channel (any operator's) showing this camera, red when that channel's
    tally is red;
  - header: `<operator label> · FOLLOWING <channel label>`, the followed channel's state as
    its tile shows it (the speed only while it plays) and the position's timecode.
- NMOS/MXL: one video sender `<operator label> Multiview` (`video/v210`, no audio, no ANC)
  in the replay's output domain, grouped `<operator label>:Multiview` (§9).
- Without `OP<n>_MULTIVIEW` nothing is composed and no sender exists; the status still has
  the operator's `multiview` object.

**API.** The channel API is unchanged.

- `GET /api/v1/operators` and `GET /api/v1/operators/{o}`: `index`, `label`, `channels`,
  `controlled`, `primary`, and `multiview`: `enabled`, `follow` (the primary), `position_ns`,
  `live`, `cameras: [{camera, frame_ns, offset_ns, tc, on, audio_peak_db}]` (`frame_ns`, `offset_ns` and
  `tc` null for NO FRAME; `on` every channel showing the camera now; `audio_peak_db` the camera's
  meter at the pick, as §8.2a's: while the primary is live its input's, else its stored audio
  on the house frame of the primary's position (a frame within half a frame of it, else silent),
  and −100 while the primary stands still: paused, cued, at a clip's end, black or at speed 0,
  as its output is silent then. A camera tile shows this meter when the multiview is not live).
- `POST /api/v1/operators/{o}/control {"channels":[2]}` answers the status; 400 for an empty
  list or a channel the operator does not own, 404 for an unknown operator. Only the exact
  paths answer; anything else under `/api/v1/operators/{o}` is 404.
- `GET /api/v1/operators/{o}/multiview/layout`: `operator`, `enabled`, `width`, `height`,
  `header` and `tiles: [{kind: channel|camera, index, x, y, w, h}]` on the house raster
  (also without `OP<n>_MULTIVIEW`, for the UI's layout from the previews).
- `GET /api/v1/operators/{o}/multiview/preview.jpg`: the last composed picture, 1280 wide,
  kept 150 ms for other viewers; 404 without `OP<n>_MULTIVIEW`.
- The status has `operators` (as above) and per channel `operator` (its owner, null when
  unowned).
- `POST /api/v1/clips` takes `angles: [cameras]` next to `all_angles`: one clip per camera
  in one group, as all angles.
- Metrics (§10): `multiview_tiles_total{operator,result}` (`drawn`, `repeat`, `missing`),
  the histogram `multiview_compose_seconds{operator}`, `multiview_late_total{operator}` (a
  grain written after the next grain began, or a resync of the output thread's grid; a
  compose no longer delays it) and `multiview_compose_skipped_total{operator}` (tile grains
  skipped because the previous compose still ran).

**UI.**

- A page is an operator: `?operator=<n>` (kept in the browser, default 1; a picker only with
  several operators). The page's channel is that operator's primary (the status's
  `operators[].primary`); a pick posts `control` (one request after the other) and holds the
  page on the newest pick until its answer, and an older status does not move it back.
- The *next channel* key (default Tab) and the ShuttlePRO's button 13 step to the
  operator's next channel. A stored keymap that already binds Tab keeps its action, and
  *next channel* is then unbound.
- `#multiview` page and the `multiview` widget (§8.7): the composed picture; in WebRTC mode
  the operator's multiview stream (§8.6) over WHEP (one session per stream and page, shared
  by its views, connected again 2 s after a drop), with the JPEG preview while it connects;
  in JPEG mode the JPEG preview five times a second. Clicks are mapped with the layout,
  through the rectangle the video shows its picture in (`object-fit: contain`). Without `OP<n>_MULTIVIEW` the same layout is
  drawn from the channel previews and the synced camera pictures (live pictures in WebRTC
  mode or while the primary is live).

## 9. NMOS

- One Node, one Device; deterministic UUIDv5 IDs from `NMOS_SEED`, including the
  default output domain id. `NMOS_LABEL` sets the node label and the device label.
  `NMOS_TAGS` is added to the node and the device. Group hints stay on the resources.
- Inputs: per camera video + audio receivers; phase groups: N video receivers + one
  audio receiver, grouped (`<camera>:Video Phase k`). Video receivers' caps:
  `interlace_mode` `progressive`, in an interlaced house also `interlaced_tff` (§4.1).
  In an interlaced house the caps also limit `grain_rate`, `frame_width` and
  `frame_height` to the house's. The video flows say `interlaced_tff` at the frame rate and the
  data flows and sources the field rate (§5.5).
- Outputs: per channel video, audio and data (`video/smpte291`) senders with Sources
  and Flows, grouped (`<channel>:Video|Audio|Data`). Each sender's active connection
  carries `mxl_domain_id` and `mxl_flow_id`. Flow IDs change only when the
  house format changes.
- Multiviews (§8.9): per operator with `OP<n>_MULTIVIEW` one video sender, source and flow
  (`video/v210` at the house format, no audio, no data), labelled `<operator label> Multiview`
  and grouped `<operator label>:Multiview`, in the replay's output domain. Their ids derive
  from the operator index (`operator/<n>/multiview/…`), so they stay the same when operators
  are added; the flow id changes with the house format, as a channel's.
- Receivers accept an IS-05 PATCH (`sender_id`, `master_enable`, `transport_params`,
  `activate_immediate`). `master_enable: false` stops reading. The active connection
  is restored from `REPLAY_STATE_DIR` after a restart.
- Tally (§8.8): per channel and per camera two IS-07 receivers (IS-04 v1.3), `format`
  `urn:x-nmos:format:data`, `transport` `urn:x-nmos:transport:websocket`, `caps`
  `{"media_types": ["application/json"], "event_types": ["boolean"]}`, no interface
  bindings, no tags (no group hint), labelled `<label> Tally Program|Preview`; ids
  `out/<channel>/tally/program|preview` and `in/<camera>/tally/…` from the seed. IS-05:
  one leg, constraints `connection_uri`, `connection_authorization`, `ext_is_07_source_id`,
  `ext_is_07_rest_api_url`, none constrained. Their activations are not kept over a
  restart: the controller (the stack) connects them again.
- Static registry. `NMOS_DNS_SD` defaults to false and then disables DNS-SD browse
  and mDNS advertisement. Query API defaults to the registry address on
  registration port + 1. The node href and API endpoints use `NMOS_HOST_ADDRESS`.
- The Node API listens on `NMOS_PORT`. The events WebSocket listens on `NMOS_PORT + 1`.

---

## 10. Configuration, metrics, deployment

| Key | Default |
| --- | --- |
| `REPLAY_FORMAT` | `1080p50` (interlaced: `1080i25`, `1080i2997`; §5.1) |
| `REPLAY_INPUTS` / `REPLAY_CHANNELS` | 4 / 2 |
| `REPLAY_STORAGE_DIR` | `/data/replay` (local NVMe) |
| `REPLAY_BUFFER_HOURS` | 2 (per camera, overridable) |
| `REPLAY_JPEG_QUALITY` | 92 |
| `REPLAY_UPLOAD_MAX_MB` | 8192 (largest upload body, 413 above; 0: no limit) |
| `REPLAY_PROTECT_MAX_PCT` | 50 |
| `REPLAY_FLOW_MODULE` | `dis-cuda` (`ofa` optional) |
| `REPLAY_INTERP_PRESET` | `balanced` |
| `REPLAY_SLOWMO_AUDIO` | `mute` |
| `REPLAY_AUDIO_CHANNELS` | 2 (audio channels per camera and channel, 1–16; §5.4) |
| `REPLAY_INPUT_STALL_S` | 2 (seconds without a recorded grain before `recording_stopped`) |
| `REPLAY_GPU_FLOWS` | `auto` (GPU copies of MXL flows, below; `off`: none) |
| `REPLAY_JOBS_ON_AIR` | `throttle`: local clip renders and exports while a channel plays a clip or a playlist; `run` (as fast as they go), `throttle` (renders paced to `REPLAY_RENDER_MAX_FPS`, exports to real time) or `pause` (they wait). Playing a render's own clip does not hold that render |
| `REPLAY_RENDER_MAX_FPS` | 4 (output pictures a second of a throttled render; 0: no cap) |
| `REPLAY_WORKERS` | empty (every job here). `name=http://host:port,…`: render and export workers (§8.5); a name is 1–64 of `A–Z a–z 0–9 _ -`, not `auto` or `local`; plain HTTP only |
| `REPLAY_WORKER_TOKEN` | empty; required with `REPLAY_WORKERS`. The bearer token for the workers. Secret: never logged or exported |
| `REPLAY_LOCAL_JOBS` | `fallback`: a job no worker can take runs here; `never`: it waits for a worker, and a render whose worker is lost fails |
| `REPLAY_WORKER_MAX_MBPS` | 0 (no cap). Uploads to workers in Mbit/s |
| `REPLAY_STATE_DIR` | `/config` (catalog, imported settings, IS-05 routes) |
| `MXL_DOMAIN_SCAN_PATH` / `MXL_OUTPUT_DOMAIN_DIR` / `MXL_OUTPUT_DOMAIN_ID` | `/Volumes/mxl` / `/Volumes/mxl/replay-<seed-short>` / UUIDv5 from `NMOS_SEED` |
| `MXL_HISTORY_DURATION` / `MXL_CLEANUP_ON_EXIT` | 2000000000 ns / false |
| `NMOS_REGISTRY_ADDRESS` / `_PORT`, `NMOS_QUERY_ADDRESS` / `_PORT` | empty / 3210, registry address / registry port + 1 |
| `NMOS_DNS_SD`, `NMOS_PORT`, `NMOS_SEED`, `NMOS_LABEL`, `NMOS_TAGS`, `NMOS_HOST_ADDRESS` | false, 3302, `HOST_ID-replay`, unset, `{}`, first non-loopback IPv4 |
| `WEB_PORT` / `SHUTDOWN_TIMEOUT_S` | 8150 / 10 |
| `REPLAY_PREVIEW_MODE` | `jpeg` (`webrtc`: §8.6) |
| `PREVIEW_PUBLISH_URL` / `PREVIEW_PATH_PREFIX` | empty (own MediaMTX) / `mxl-replay` |
| `PREVIEW_WHEP_URL` / `PREVIEW_HLS_URL` | empty (the own MediaMTX) |
| `MEDIAMTX_RTSP_PORT` / `_WHEP_PORT` / `_HLS_PORT` / `_ICE_UDP_PORT` | 8854 / 8689 / 8688 / 8489 |
| `PREVIEW_BITRATE_KBPS` / `PREVIEW_MULTIVIEW_BITRATE_KBPS` / `PREVIEW_MULTIVIEW_MAX_HEIGHT` | 5000 / 10000 / 1080 |
| `PREVIEW_MOSAIC_SCALE` | 1 (2: twice the mosaic tiles) |
| `PREVIEW_OPERATOR_MOSAIC` | false (true: a mosaic per operator, camera tiles at its synced pick) |
| `WIDGET_FRAME_ANCESTORS` | `'self'` |
| `TSL_ENABLE` / `TSL_UDP_PORT` / `TSL_TCP_PORT` | false / 8914 / 8915 (§8.8) |
| `TSL_SCREEN` / `TSL_MAP` | -1 / empty (display `i` is channel `i+1`) |
| `CH<n>_PLAY_ON_TALLY` | true |
| `CH<n>_IDLE_PLAYLIST` | empty (none; §7) |
| `REPLAY_OPERATORS` | 1 (1–8; §8.9) |
| `OP<n>_LABEL` / `OP<n>_CHANNELS` / `OP<n>_MULTIVIEW` | `Operator <n>` / operator 1: every channel (with several operators: required) / false |
| `OP<n>_CONTROLLED` | the operator's first channel (kept in the state directory; §8.9) |

GPU flows (`REPLAY_GPU_FLOWS=auto`, 1.8.7-lm.15; IMPLEMENTATION_PLAN.md deviation 81): with Livemotion's
mxl-gpu add-on (https://github.com/livemotionch/mxl-gpu, protocol version 1; libmxl-gpu loaded at run time) an
MXL flow may have a GPU copy next to its host flow. Each channel is the native writer of its output video's GPU
copy on the replay's GPU: every output grain is written into its slot (from the packed picture on the device, or
uploaded when it was made on the host; interlaced: each field uploaded) and published after the copy completed,
while a reader holds the copy's demand; the host grain is written as before, always. A recorded progressive
camera with one phase, coded with nvJPEG, holds the demand of its input's GPU copy on this GPU and encodes each
grain from the slot (wait up to 2 ms, encode, check that the slot still holds the grain, else encode the host
grain: no gap when the copy is missing, late or overwritten). Interlaced, HFR, VMX and CPU recording, inputs not
recorded and inputs in a fabrics mirror stay on the host grain. Without a GPU, without libmxl-gpu, with
`REPLAY_GPU=rife` or `off` nothing changes. The status has `gpu_flows` (state, per output and per input their
state and counters); logs `gpu_flows`, `gpu_flow_output`, `gpu_flow_input`.

Metrics (prefix `mxl_replay_`): per camera `record_fps`, `record_dropped_total`
(grains the source wrote that were not recorded; grains it never wrote, before it
started or while it stopped, do not count),
`storage_write_failed_total` (frames lost to a full disk or an I/O error),
`phase_missing_total`, `record_unsupported_total{camera,reason}` (a routed flow that
cannot be recorded, once per flow: `interlaced`, 1.7.1; `interlaced_bff`, `interlaced_rate`, `rate`, `raster`, 1.8.0), `buffer_seconds`, `jpeg_encode_seconds`,
`record_last_frame_age_seconds` (since the newest recorded frame, counted from the
process start at most; also `last_frame_age_s` per camera in the status); per channel
`channel_state`, `speed`, `motion_mode` (info), `late_grains_total`,
`frame_gpu_seconds` (histogram by stage: decode, flow, interpolate, pack; only `flow` is
measured, 1.4.1), `playout_seconds{channel,stage}` and `playout_repeated_pictures_total` (§5.1, 1.8.3),
`decode_ahead_frames_total{channel,result}` and `decode_ahead_wait_seconds{channel}` (§5.1, 1.8.5),
`flow_cache_hits_total`; storage `write_bytes_per_second` (what the recorder writes,
0 when nothing records), `storage_measured_bytes_per_second` (the write test at
start), `read_bytes_per_second`, `free_bytes`, `protected_bytes`; GPU SM/memory/OFA
utilisation; per channel `output_resyncs_total` and `read_ahead_bytes_total` (§5.1) and `interpolation_fallbacks_total`
(§5.3); previews `preview_mode{mode}`,
and in WebRTC mode `preview_publish_mode{mode}` (own, shared),
`preview_publish_state{stream,state}`, `preview_encoder{encoder}`, `preview_frames_total`,
`preview_encode_seconds` (histogram: copy, encode, send of one picture), per multiview stream
`preview_publish_state{stream,state}`, `preview_multiview_frames_total{operator}` and
`preview_multiview_encode_seconds{operator}` (histogram: scale, convert, encode, send), and in own mode
`preview_mediamtx_restarts_total`; tally `tsl_packets_total`, `tsl_errors_total`, per
channel `tally_plays_total{channel,path}` and the histogram `tally_latency_seconds` (§8.8); multiview `multiview_tiles_total{operator,result}`,
`multiview_compose_seconds{operator}` (histogram), `multiview_late_total{operator}` and
`multiview_compose_skipped_total{operator}` (§8.9); jobs `jobs_held_seconds_total{kind}` (`render`,
`export`: the time the on-air policy held a local job back); workers (§8.5) `worker_up{worker}`,
`worker_jobs_total{worker,kind,result}` (kind `render` or `export`; `done`, `failed`, `cancelled`, `unavailable`: the retries ran out),
`worker_bytes_total{worker,direction}` (`up`, `down`) and `worker_fallbacks_total{kind}` (a job that went to
another worker or ran here because its worker could not take it); GPU flows `gpu_flow_record_grains_total{camera,source}`
(`gpu`, `host`, `fallback`) and `gpu_flow_output_grains_total{channel,result}` (`device`, `upload`, `skipped`,
`failed`). Grafana dashboard in `deploy/grafana/`.

Deployment:
- Pod network; MXL root `hostPath`; **node-pinned** with local NVMe `hostPath` for
  storage. A dedicated NVMe is a requirement, not a recommendation: the OS disk, a
  rotating disk or network storage stalls the recorder (§4.3).
- GPU required for `interpolate` (CPU fallback only offers `repeat`/`blend` and
  fewer inputs): `nvidia.com/gpu: 1`, `runtimeClassName: nvidia`,
  `NVIDIA_DRIVER_CAPABILITIES=compute,video,utility` (add `graphics` only for the
  `ofa` module if the Vulkan path needs it — verify and record).
- Compose demo: registry, two mxl-test-player outputs as "cameras" (motion and
  field-order patterns), the replay, mxl-webrtc-monitor on the channel outputs; and a
  Kubernetes Deployment that `mxl-poc-platform` can vendor.
- CI publishes `ghcr.io/leeo86/mxl-replay`: `nightly-dev` and `git-<sha7>` from `main`,
  and `X.Y.Z` / `X.Y` / `X` from a `vX.Y.Z` tag. Labels include
  `org.opencontainers.image.source`, `.revision`, `.licenses`, and `io.dmf.mxl.revision`.
  The reference-harness image is built in CI but not published by default.
  The image carries the official MediaMTX binary (pinned, MIT, with its licence) for the
  own preview mode (§8.6); NVENC needs `video` in `NVIDIA_DRIVER_CAPABILITIES`.
- Pod network, uid 1000, no `hostIPC`. On SIGTERM: release MXL readers and writers,
  DELETE the node from the registry, and with `MXL_CLEANUP_ON_EXIT=true` remove only
  the function's own output domain, and stop the own MediaMTX. Exit codes 0, 75
  (including a port that will not bind), 78, 143.

---

## 11. Testing

- Unit: frame scheduler (speed → source time per output grain, ramps, angle
  switch continuity), HFR phase interleaving and missing-phase handling, ring buffer
  with protected ranges, clip/playlist state machine, audio cadence and time-stretch
  length, JPEG round trip, config precedence, ID derivation.
- Interpolation: the reference harness (§6.4) in CI on a small sequence set (GPU
  runner if available; otherwise documented manual run), full set before releases.
- Integration (CI, CPU paths where possible): record two test-player flows for 60 s;
  create a clip; play at 50 % in `repeat` and `blend`; verify output grain count
  equals TAI elapsed, frame-accurate IN/OUT, angle switch at the same TAI position,
  timecode ANC matches source time; upload a file and play it as a clip; NMOS IS-05
  activation of an input before the flow exists.
- NMOS conformance: AMWA IS-04-01, IS-05-01, IS-05-02, BCP-007-03-01.
- Tally over IS-07: unit tests for the mapping, the rising edge, a reconnect that does not
  replay, a lost link that never plays and TSL ignored while IS-07 is connected, and for
  the receivers' resources; `tests/integration/tally_is07.sh` runs the replay against a
  fake IS-07 source (`is07_fake_source.py`): activation over IS-05, subscription, state,
  play on a rising red, lost (source gone, 12 s silent), reconnect, deactivation.
- Previews (1.4.0): unit tests for the mode selection, never both, the tile map, the
  canvas, `/widgets`, the CSP and CORS headers, the resync counter and the audio stall
  watch; `tests/integration/preview.sh` runs the JPEG mode, the WebRTC mode with the
  own MediaMTX and with a separate (shared) one that goes away and comes back.
- Flows ahead (1.4.1): unit tests for the pairs ahead (25/50/75 %, reverse, a ramp, a
  paused channel, the angle in the key), the worker (order, a new plan, a pair it cannot
  finish skipped) and a grain blended and counted while its flow is not ready, then
  interpolated, also after an angle switch.
- Hardware (documented): performance targets (§6.3), storage throughput with all
  cameras recording while two channels play, phased HFR with a real HFR camera or a
  simulated phase set.

## 12. Implementation order

1. Skeleton, config, ops, metrics, CI; recorder with CPU JPEG and SQLite index.
2. Playout channel with `repeat` and `blend`, live/scrub/IN/OUT/speed, TAI output.
3. NMOS receivers/senders, ANC timecode.
4. nvJPEG paths; clips, protection, shotbox UI, LSM screen.
5. Reference harness with original Futatabi; CUDA port of the flow and
   interpolation; `interpolate` mode.
6. Audio modes (mute, stretch), playlists, uploads, export.
7. HFR native and phased.
8. `ofa` flow module and benchmarks.

## 13. Candidates for later

Reverse playback, mix/wipe transitions in playlists, multi-server clip sharing,
LSM remote panel support, EVS-style "highlight" auto-clip from tally/markers,
compressed (proxy) export, 10-bit intra storage (e.g. JPEG XS) if 8-bit JPEG
shows banding on gradients. Field-accurate jog and slow motion of interlaced
recordings (per-field positions, field-based interpolation), bottom field first,
and interlaced ↔ progressive conversion.
Operators (§8.9): operator-level ganged transport (`POST /api/v1/operators/{o}/transport|speed|position|marks|angle`
on every controlled channel, EVS Multi-PGM), a per-operator keymap kept on the server, PRV
(preview) channels, access control per operator, the multiview in the WebRTC mosaic, multiview
audio, a per-camera time offset in the synced pick, and a separate review playhead that browses
every angle without moving a channel (EVS MultiReview).
