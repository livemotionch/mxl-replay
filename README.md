# mxl-replay

Live slow-motion replay and clip player for [MXL](https://github.com/dmf-mxl/mxl). It records several inputs on the TAI timeline, plays them back from 0% to 200% with frame repeat, frame blend, or optical-flow interpolation, and exposes every input and playout channel as an NMOS receiver or sender pair.

Part of [mxl-stack](https://github.com/LeeO86/mxl-stack), a collection of open-source MXL media functions with Docker Compose and Kubernetes examples.

![mxl-replay shotbox: two channels and three clips](docs/images/web-ui.png)

The interpolation is a derivative of [Futatabi](https://nageru.sesse.net/doc/futatabi.html) (part of Nageru, GPL-3.0-or-later) by Steinar H. Gunderson. The algorithm is Dense Inverse Search (Kroeger, Timofte, Dai, and Van Gool, ECCV 2016) plus the occlusion-aware blend Futatabi uses. See `NOTICE`.

This program is free software under **GPL-3.0-or-later**. See `LICENSE`.

The published image also contains the [MediaMTX](https://github.com/bluenviron/mediamtx) 1.20.1 binary (MIT, licence in `/usr/share/doc/mediamtx/LICENSE`), a separate program the WebRTC preview runs, and NVIDIA `libcudart.so.12` and `libnvjpeg.so.12`. Those libraries are NVIDIA's, used under the NVIDIA software licence, and are loaded at runtime. `libcuda` is not in the image; the NVIDIA container toolkit injects it. The source can be built without CUDA, in which case JPEG uses libjpeg-turbo and interpolation falls back to repeat or blend.

## What it does

- Records up to 16 cameras (default 4) of one house raster (default 1080p50) into a local NVMe ring.
- Plays one or more channels (default labels `LSM A`, `LSM B`): scrub, mark in/out, speed ramp, angle switch at the same TAI time, back to live.
- Slow motion by `repeat`, `blend`, or `interpolate`.
- Native high frame rate and phased high frame rate (for example 3 × 50p). Missing phases repeat a neighbour and are counted.
- Clips, a shotbox, playlists, upload (FFmpeg), and export (JPEG sequence + WAV).
- NMOS IS-04/IS-05 node, REST, WebSocket, and Prometheus metrics on `WEB_PORT` (default 8150).
- UI previews as JPEG pictures, or as one WebRTC mosaic of every camera and channel encoded once (`REPLAY_PREVIEW_MODE=webrtc`, see "Previews").
- Operators: control positions that own channels, and per operator an optional multiview sender that follows its channel with every camera at the same instant (see "Multiview").
- Operator-screen widgets: `transport`, `clip-list` (clips and playlists, as the shotbox), `playlist-editor`, `timeline` and `multiview` (see "Widgets").

## Storage

Video is JPEG 4:2:2, 8-bit, default quality 92, encoded with nvJPEG when a GPU is visible and with libjpeg-turbo otherwise. One hour of 1080p50 at that quality is about **70 GB per camera**:

```
bytes/frame = width * height * (quality / 92) * 0.1875
```

High frame rate scales with the frame rate. Audio is float32 PCM, 48 kHz. The process refuses to start when `REPLAY_BUFFER_HOURS` does not fit on `REPLAY_STORAGE_DIR`, and it says how many bytes it needs. Its own segments from an earlier run count as available.

The buffer lives on `REPLAY_STORAGE_DIR`: one series of segment files (`cam<N>/seg-<TAI>.bin`, `REPLAY_SEGMENT_SECONDS` each) per camera. Memory holds only an index of about 32 bytes per frame (4 cameras × 1.5 h at 50p: about 35 MB) and a few open files. Segments whose newest frame is older than the camera's buffer duration behind its newest frame are deleted, so disk use stays at the configured duration. After a restart the existing segments are indexed again: the buffer and the clips survive. Each finished segment has an index file next to it (`seg-<TAI>.idx`, 24 bytes per frame), so a restart reads one small file per segment instead of every record header. Segments without a matching index file (from a crash, or recorded by an older version) are read record by record, and their index files are written for the next start. The cameras are indexed in parallel. HTTP starts first, so `/livez` answers while the index is built; `/readyz` and the API answer 503 until it is done. The buffers of cameras that are no longer configured are deleted at startup, unless a clip uses that camera.

**`REPLAY_STORAGE_DIR` must be on a dedicated local NVMe.** The operating-system disk, a rotating disk and network storage are not supported. The recorder writes every camera's frames as they arrive, and live playout shows a frame two grains after it arrived: on a 10k SAS disk a single write held the recorder up for 20–30 ms, and live channels then repeated a frame and skipped the next a few times in two minutes (none with the buffer in RAM). Protected clip ranges are never overwritten: a segment that a clip touches stays until the clip is deleted. New clips warn once the segments that clips keep exceed `REPLAY_PROTECT_MAX_PCT` (default 50%) of the budget. Each camera's frames go through a write queue in memory (`REPLAY_WRITE_QUEUE_MB`, default 128 MiB per camera, about 6 s of 1080p50): the recorder queues a frame and a writer thread per camera writes it, and a queued frame is found like a stored one, so a write the disk holds up delays only that thread, not the recorder or live playout. A disk that is too slow for the cameras on average still loses frames: once a camera's queue is full its frames are dropped and counted in `storage_write_queue_full_total` (log `write_queue_full`, then `write_queue_recovered` with the count). `REPLAY_WRITE_QUEUE_MB=0` writes on the recorder's thread, as before 1.8.7-lm.12. Frames that cannot be written (full disk or I/O error) are dropped and counted in `storage_write_failed_total`; the log has `segment_write_failed` once per run of failures and `segment_write_recovered` with the count.

**Stripes.** `REPLAY_STORAGE_STRIPES` names more directories, each on its own volume (comma-separated, absolute, none inside another or `REPLAY_STORAGE_DIR`). Each camera's segments then rotate over `REPLAY_STORAGE_DIR` and the stripes (`<dir>/cam<N>/seg-<TAI>.bin`), and each camera starts on a different one, so n volumes share the writes and the space about evenly: n network volumes give about n times the speed of one, without RAID on the host. A segment that cannot be created on its volume (full, failed, not mounted) goes to the next one (`segment_stripe_skipped` in the log). The start check counts the free space of every volume (stripes on the same filesystem count once, with a `storage_stripe_same_volume` warning), and the measured speed is the sum. The library, uploads, exports and caches stay in `REPLAY_STORAGE_DIR`. Removing a stripe from the list loses the part of the buffer and of the clips stored on it; adding one is safe.

Uploaded files are stored in their own library buffer (`REPLAY_STORAGE_DIR/library/frames`); their clips list camera `0`. A library segment stays as long as a clip uses it.

An upload's body is written to `REPLAY_STORAGE_DIR/incoming` as it arrives (emptied at start), then converted one frame at a time and stored frame by frame: memory does not grow with the length or size of the file (a 5 min 1080p50 H.264 file peaked at 110 MB of RSS in the lab). The disk needs room for the file and its JPEG frames: a busy 1080p50 test pattern took about 25 GB per hour at `REPLAY_JPEG_QUALITY` 92. A body larger than `REPLAY_UPLOAD_MAX_MB` (default 8192; 0: no limit) is answered 413, and one the disk cannot take (the body, about 8 times its size in frames, the camera buffers' remaining growth and 1 GiB) 507. One upload at a time: a second one gets 409. Other requests (`/livez`, the UI) are answered while an upload converts. A body that stops arriving for 30 s is dropped. A failed upload removes the frames it stored. A still image may have up to 64 MB; a damaged JPEG is answered 400. The request returns when the clip is stored, which takes about as long as the file plays on the CPU path.

Uploads are logged (1.8.3): `upload_started` (`name`, `bytes`, `content_type`) when the body starts to arrive; `upload_stored` (`id`, `kind` `clip` or `audio`, `name`, `bytes`, `frames`, `seconds`, `convert_ms`: the conversion after the body arrived, `peak_rss_mb`: the process's peak memory so far) when it is stored; `upload_failed` (`name`, `bytes`, `http_status`, `reason`) when it is answered with an error, before the body (400, 409, 411, 413, 507), after it (400, 413, 500) or dropped (`http_status` 0, after `upload_stalled`). `name` is the `?name=` of the request (the file name); nothing else from the client is logged.

10-bit and 12-bit JPEG are not used. nvJPEG's baseline 4:2:2 encoder is 8-bit. See `IMPLEMENTATION_PLAN.md`.

The container image is the GPU build. It still starts with no GPU, which is enough for recording and clip playback (`repeat` / `blend`): on 2× Xeon Gold 6136 without a GPU, 4 cameras at 1080p50 plus 4 channels blending at 0.5× take about 6 cores (libjpeg-turbo). Interpolation and nvJPEG run when the NVIDIA container toolkit injects a device (`docker run --gpus all` or the Kubernetes `nvidia` runtime). Set `NVIDIA_DRIVER_CAPABILITIES=compute,video,utility` (the image already does). The process runs as uid/gid 1000. One GPU is shared by every channel. The device holds three 4:2:2 frames and up to nine flow pairs: about 180 MB resident at 1080p and about 700 MB at 2160p, before nvJPEG's own workspace. A 4 GB GPU covers that path. These figures are the sizes of the allocations in `src/flow/dis_cuda.cu`, not a profile on an A4000 or an L4.

## VMX

`REPLAY_CODEC=vmx` stores pictures as [VMX](https://www.openmediatransport.org/), the intra-frame codec of Open Media Transport, instead of JPEG. The library is libvmx (MIT), vendored in `third_party/libvmx`. VMX codes the input's 10-bit 4:2:2 (v210, converted to P216) with no 8-bit step. It runs only on the CPU and needs AVX2 and BMI2, which every Haswell and Zen CPU has. Without them the process exits with code 78 at start. Each picture starts with a 12-byte header, so one buffer can hold both codecs. Uploads stay JPEG, and frames recorded before a change of `REPLAY_CODEC` still play.

VMX pictures don't use a GPU. nvJPEG decodes only JPEG, so recording, playout and previews run on the CPU, and `interpolate` falls back to blend unless `REPLAY_ALLOW_CPU_INTERP` is set.

At the default JPEG's quality (`REPLAY_VMX_QUALITY=95` against `REPLAY_JPEG_QUALITY=92`), VMX encodes and decodes a 1080p picture in about 30 % less time than libjpeg-turbo, at the same size. The `hq` default takes about 45 % less time and makes smaller pictures, close to JPEG q80 in quality. The measurements are in `docs/benchmarks/README.md` ("CPU codecs"). With 8 cameras and 2 channels on dedicated cores, the whole process uses 29 % less CPU with `hq` and 18 % less with quality 95 ("dedicated cores").

libvmx's profiles aim at a fixed size per frame, whatever the content. `hq` makes about 570 KB per 1080 picture, about 105 GB per hour per camera at 50p, and `sq` half of that. `REPLAY_VMX_QUALITY` fixes the quality instead, and the size then follows the content (98 gives about 1.5 MB per frame on busy pictures). The free-space check uses the profile's largest frame size.

## Build

C++20, CMake ≥ 3.24, Ninja, GCC ≥ 12 or Clang ≥ 16.

```
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
./build/unit-tests
./build/mxl-replay --help
```

Dependencies: libjpeg-turbo, SQLite, FFmpeg libraries (libavcodec, libavformat, libavutil, libswscale, libswresample). libmxl and nmos-cpp are optional and follow the pins in `IMPLEMENTATION_PLAN.md`. CUDA ≥ 12.4 enables `src/flow/dis_cuda.cu`. GPU flows load libmxl-gpu ([mxl-gpu](https://github.com/livemotionch/mxl-gpu) 0.1, MIT) at run time and never link it: its header comes from an installed mxl-gpu (`find_package(mxl-gpu CONFIG)`, the image builds tag `v0.1.0` into `/opt/mxl-gpu`) or from `third_party/mxl-gpu`.

The multiview's overlays use Blend2D 0.21.2, which CMake downloads at configure time (FetchContent). Offline, `-DFETCHCONTENT_SOURCE_DIR_BLEND2D_SRC=<dir>` builds it from an unpacked `blend2d-0.21.2` source tree instead; `-DREPLAY_WITH_BLEND2D=OFF` builds without it and draws the overlays with the 8×8 bitmap font.

```
tests/integration/replay.sh ./build/mxl-replay
MEDIAMTX_BIN=/path/to/mediamtx tests/integration/preview.sh ./build/mxl-replay
```

## Configuration

Precedence is environment, then `REPLAY_CONFIG_FILE`, then the imported state file `REPLAY_STATE_DIR/config.json`, then the defaults. The config file is a JSON object of strings or `KEY=value` lines. Unknown file keys are an error (exit 78). Unknown environment variables are ignored. Invalid values exit 78 with the key name.

Replay writes the state file itself (a settings save: *Play on red light*, the idle playlist, a config import) as a JSON object of strings. It holds only the keys the UI or the API set, not those from the environment or `REPLAY_CONFIG_FILE`: the platform's settings stay in the environment, and a key that is removed from the environment falls back to its default (unless the UI set it). At start, a key in the state file that the environment or `REPLAY_CONFIG_FILE` sets is dropped from it, logged as `state_config_platform_keys_dropped` (`keys`), and the file is written again (1.8.1 saved every key that was set). A state file that cannot be read or loaded (an empty one too) is renamed to `config.json.bad` (or `config.json.bad-<UTC time>` when an older one is there), logged as `state_config_invalid`, and replay starts without it (environment, config file, defaults). An invalid environment or `REPLAY_CONFIG_FILE` still exits 78.

There are no secret settings. Nothing in the configuration is a password, and configuration values are not written to the log. `GET /api/v1/config/export?include_secrets=true` returns the same document as the export without that query.

Process state (the SQLite catalog, imported settings, and IS-05 routes) lives in `REPLAY_STATE_DIR` (default `/config`). Media bytes stay in `REPLAY_STORAGE_DIR`. A catalog left in the storage directory from an older build is copied into the state directory on the first start.

| Key | Default |
| --- | --- |
| `HOST_ID` | hostname. Used in the default `NMOS_SEED`. If it is an IPv4 literal and `NMOS_HOST_ADDRESS` is unset, it is also the announced address |
| `REPLAY_CONFIG_FILE` | empty |
| `REPLAY_STATE_DIR` | `/config` |
| `REPLAY_FORMAT` | `1080p50`. Interlaced: `1080i25` or `1080i2997` (the frame rate; `1080i29.97` works too), 1920×1080 and top field first only |
| `REPLAY_INPUTS` / `REPLAY_CHANNELS` | 4 / 2 |
| `REPLAY_OPERATORS` | 1 (1–8). Control positions ("Multiview") |
| `REPLAY_STORAGE_DIR` | `/data/replay` |
| `REPLAY_STORAGE_STRIPES` | empty. More buffer directories, one per volume, comma-separated: the camera segments rotate over them and `REPLAY_STORAGE_DIR` |
| `REPLAY_BUFFER_HOURS` | 2 |
| `REPLAY_JPEG_QUALITY` | 92 |
| `REPLAY_CODEC` | `jpeg`. Set `vmx` for VMX, the codec of Open Media Transport, 10-bit, on the CPU (see "VMX" below) |
| `REPLAY_VMX_PROFILE` | `hq`. Also `sq`, `lq`, `omt_hq`, `omt_sq` and `omt_lq`, each with libvmx's rate control for that profile |
| `REPLAY_VMX_QUALITY` | 0 uses the profile's rate control. 1–98 sets a fixed quality |
| `REPLAY_VMX_THREADS` | 1. libvmx's threads per picture |
| `REPLAY_UPLOAD_MAX_MB` | 8192 (the largest upload body; 0: no limit) |
| `REPLAY_PROTECT_MAX_PCT` | 50 |
| `REPLAY_FLOW_MODULE` | `dis-cuda`; `nvof` uses NVIDIA's optical flow engine (libnvidia-opticalflow from the driver, Turing and newer; DIS where it is missing); `ofa` is accepted and still uses the DIS path. Per channel: `CH<n>_FLOW`, or live with `POST /api/v1/channels/{n}/mode {"flow"}` |
| `REPLAY_INTERP_PRESET` | `balanced` |
| `REPLAY_INTERP_METHOD` | `bidir`: forward and backward flow splatted to the output's moment with occlusion handling; `legacy`: one forward flow read at the output position (1.8.7) |
| `REPLAY_NVOF_GRID`, `REPLAY_NVOF_PERF` | NVOF output grid `1`, `2`, `4` (default: the finest the GPU offers) and perf level `slow` (default), `medium`, `fast` |
| `REPLAY_PREVIEW_ENCODER` | `auto` (default): the WebRTC preview streams (mosaic, operator multiviews) on NVENC where a GPU is, else x264; the multiview is scaled and converted on the GPU for it; `nvenc`: the same, a fallback to x264 is a warning; `x264`: CPU only. Measured on an RTX A4000 at 1080p50: the operator multiview stream on x264 took about one CPU core, on NVENC about a quarter |
| `REPLAY_RENDER_ENGINES` | `rife` (default): clip renders with RIFE only, and `nvof` not offered live; `all`: also `nvof` (live and renders) and `dis` renders, for comparison |
| `REPLAY_JOBS_ON_AIR` | `throttle` (default): while a channel plays a clip or a playlist, local renders are paced to `REPLAY_RENDER_MAX_FPS` and exports to real time; `pause`: they wait (the RIFE helper is stopped); `run`: no change. Playing a render's own clip does not hold that render |
| `REPLAY_RENDER_MAX_FPS` | 4. Output pictures a second of a throttled render (0: no cap) |
| `REPLAY_WORKERS` | empty: every render and export runs here. `name=http://host:port,…`: `mxl-replay-worker`s that run RIFE renders (plain HTTP, same LAN or host) |
| `REPLAY_WORKER_TOKEN` | the bearer token for the workers (required with `REPLAY_WORKERS`; must match one in the worker's `WORKER_TOKENS`). Secret: never logged, not in the config export |
| `REPLAY_LOCAL_JOBS` | `fallback` (default): a job no worker can take runs here; `never`: it waits for a worker (protects the outputs), and a render whose worker is lost fails |
| `REPLAY_WORKER_MAX_MBPS` | 0 (no cap). The upload rate to workers in Mbit/s (400 is a good value on a shared 1 GbE link) |
| `REPLAY_RIFE_MODEL` | the RIFE ONNX model for clip renders (default `/usr/local/share/mxl-replay/rife.onnx`, in images built with `ORT_VERSION`) |
| `REPLAY_RIFE_PROVIDER` | how the RIFE helper runs the model: `auto` (default: TensorRT FP16 when the image has TensorRT and the GPU is one of its `TENSORRT_SMS`, CUDA otherwise), `tensorrt` or `cuda` |
| `REPLAY_GPU` | what uses the GPU: `all` (default) or `rife`: the RIFE helper's clip renders, and NVENC for the WebRTC previews (the mosaic and the operator multiviews, composed on the CPU and encoded from host memory); recording, playout, interpolation (needs `REPLAY_ALLOW_CPU_INTERP=true`), multiviews and exports (x264) run on the CPU, as without a GPU. For a server whose GPU is too small for both (e.g. a GTX 1080 Ti) |
| `REPLAY_GPU_FLOWS` | `auto` (default) or `off`. GPU copies of MXL flows (Livemotion's [mxl-gpu](https://github.com/livemotionch/mxl-gpu) add-on, see GPU flows below): each channel publishes a GPU copy of its output video, and a recorded camera whose GPU copy is on this GPU is encoded from there. Without libmxl-gpu in the image, without a GPU, with `REPLAY_GPU=rife`, or with `off`, everything is as before |
| `REPLAY_SLOWMO_AUDIO` | `mute` |
| `REPLAY_AUDIO_CHANNELS` | 2. Audio channels per camera and per channel (1–16): read from each camera's audio flow (more dropped, missing silent, mono on 1 and 2), stored, played and sent on each channel's audio flow. Recordings made with another number play with the channels they have |
| `REPLAY_RAMP_FRAMES` | 3 |
| `REPLAY_HFR_SNAP` | 0.1 |
| `REPLAY_SEGMENT_SECONDS` | 10 |
| `REPLAY_LIVE_DELAY_FRAMES` | 2 |
| `REPLAY_OUTPUT_SLACK_GRAINS` | 2. How many grains a channel's output may fall behind its clock and still write every grain, back to back, until it has caught up; one more and it jumps to the current grain (`output_resync`). 1–25. Raise it together with a read offset on the consumer (the Livemotion stack's DeckLink output latency), so a short stall of the host is a late write the consumer does not see instead of a jump in the picture and a hole in the audio |
| `REPLAY_INPUT_STALL_S` | 2. A connected camera input that records nothing for this many seconds logs `recording_stopped` (0.1–3600) |
| `REPLAY_PLAY_ON_FIRST_CLICK` | false |
| `REPLAY_ALLOW_CPU_INTERP` | false |
| `REPLAY_STORAGE_MIN_MBPS` | 100 |
| `REPLAY_WRITE_QUEUE_MB` | 128. Per camera: frames queued in memory for the camera's writer thread (MiB, 0–65536); 0 writes on the recorder's thread |
| `REPLAY_ODIRECT` | false (ignored since 1.1.0, see the implementation plan) |
| `REPLAY_SYNTHETIC` | false |
| `REPLAY_SYNTHETIC_FILE` | empty. With `REPLAY_SYNTHETIC`, every camera loops the raw v210 pictures of the house raster in this file |
| `MXL_DOMAIN_SCAN_PATH` | `/Volumes/mxl` |
| `MXL_OUTPUT_DOMAIN_DIR` | `<scan>/replay-<short id>` |
| `MXL_OUTPUT_DOMAIN_ID` | UUIDv5 of `mxl-replay/<NMOS_SEED>/domain` |
| `MXL_HISTORY_DURATION` | `2000000000` nanoseconds, written only when the domain is created |
| `MXL_CLEANUP_ON_EXIT` | false |
| `SHUTDOWN_TIMEOUT_S` | 10 |
| `NMOS_ENABLE` | true |
| `NMOS_REGISTRY_ADDRESS` | empty |
| `NMOS_REGISTRY_PORT` | 3210 |
| `NMOS_QUERY_ADDRESS` | `NMOS_REGISTRY_ADDRESS` |
| `NMOS_QUERY_PORT` | `NMOS_REGISTRY_PORT + 1` |
| `NMOS_DNS_SD` | false. `pri`, `highest_pri`, and `authorization_highest_pri` are set to the maximum integer, so the process does not browse DNS-SD and does not advertise itself with mDNS. Avahi and D-Bus are not required |
| `NMOS_PORT` | 3302. The IS-04 events WebSocket listens on `NMOS_PORT + 1` |
| `NMOS_SEED` | `<HOST_ID>-replay` |
| `NMOS_LABEL` | unset. The node label stays `HOST_ID` and the device label stays `MXL Replay`. When set, it is the node label and the device label |
| `NMOS_TAGS` | empty JSON object. A JSON object of tag name to array of strings, added to the node and the device |
| `NMOS_HOST_ADDRESS` | first non-loopback IPv4. This is the only address announced (node href, API endpoints, IS-05 controls). `0.0.0.0`, `127.0.0.1`, and hostnames are rejected |
| `WEB_ENABLE` | true |
| `WEB_PORT` | 8150 |
| `REPLAY_PREVIEW_MODE` | `jpeg`: pictures on request. `webrtc`: one H.264 mosaic over WebRTC, no camera or channel JPEG ("Previews") |
| `PREVIEW_PUBLISH_URL` | empty: the image's own MediaMTX runs. An `rtsp://` or `rtsps://` base (no path, no credentials): publish to that shared MediaMTX, start none |
| `PREVIEW_PATH_PREFIX` | `mxl-replay`. The stream is `<prefix>/mosaic` |
| `PREVIEW_WHEP_URL` / `PREVIEW_HLS_URL` | empty: the own MediaMTX on `NMOS_HOST_ADDRESS`. Otherwise the public base the page plays from |
| `MEDIAMTX_RTSP_PORT` | 8854, RTSP ingest of the own MediaMTX on 127.0.0.1 |
| `MEDIAMTX_WHEP_PORT` / `MEDIAMTX_HLS_PORT` | 8689 / 8688 (own MediaMTX) |
| `MEDIAMTX_ICE_UDP_PORT` | 8489, WebRTC ICE of the own MediaMTX, UDP and TCP |
| `PREVIEW_BITRATE_KBPS` | 5000. The mosaic's H.264 bitrate (CBR, 500–50000) |
| `PREVIEW_OPERATOR_MOSAIC` | `false`. `true`: one mosaic per operator (`<prefix>/mosaic-op<n>`, in the map's `operators`) instead of the shared one, its camera tiles at the operator's synced pick while its channel is not live |
| `PREVIEW_MOSAIC_OUTPUT` | where the mosaics go (`REPLAY_PREVIEW_MODE=webrtc`): `webrtc` (default: encoded here and published through MediaMTX) or `mxl`: each mosaic (the shared one, or each operator's with `PREVIEW_OPERATOR_MOSAIC`) is an MXL video sender with NMOS at the mosaic's size and rate ("Replay Mosaic", "Operator 1 Mosaic"), for the platform's preview service to encode on demand; no MediaMTX, no encoder and no multiview streams here. `/api/v1/preview/map` gives `output: "mxl"` and the senders' NMOS ids |
| `PREVIEW_MOSAIC_SCALE` | 1. `2` doubles every mosaic tile (channels 1280×720, cameras 960×540, within 3840×2160) for large camera pictures; raise `PREVIEW_BITRATE_KBPS` with it (about 4×) |
| `PREVIEW_MULTIVIEW_BITRATE_KBPS` | 10000. Each multiview stream's H.264 bitrate (CBR, 500–50000) |
| `PREVIEW_MULTIVIEW_MAX_HEIGHT` | 1080. A multiview stream fits into a 16:9 box this many lines high (even, 360–2160), its aspect kept, never larger than the house raster |
| `PREVIEW_MULTIVIEW_STREAMS` | `true` (default): each operator's multiview also as a WebRTC stream (`multiview-<n>`); `false`: none, the multiview stays an MXL sender (`OP<n>_MULTIVIEW`) for a platform's preview service, and the built-in page shows its JPEG preview |
| `WIDGET_FRAME_ANCESTORS` | `'self'`. CSP `frame-ancestors` of the widget pages; `/widgets` answers these origins with CORS |
| `TSL_ENABLE` | `false`. The TSL UMD 5.0 tally receiver ("Tally" below) |
| `TSL_UDP_PORT` / `TSL_TCP_PORT` | 8914 / 8915 |
| `TSL_SCREEN` | -1 (every screen), else only that screen's messages |
| `TSL_MAP` | empty: display `i` is channel `i+1`. Otherwise `display:channel,…` (channel 1..`REPLAY_CHANNELS`) |
| `LOG_LEVEL` | `info` |
| `LOG_FORMAT` | `json` |

Per-camera keys are `CAM1_LABEL`, `CAM1_COLOUR` (alias `CAM1_COLOR`), `CAM1_RECORD`, `CAM1_AUDIO`, `CAM1_PHASES`, `CAM1_HFR_FPS`, `CAM1_BUFFER_HOURS`. Per-channel keys are `CH1_LABEL` (default `LSM A`, `LSM B`, `LSM C` …; until 1.4.1 `PGM`, `PVW`, `CH3` …), `CH1_IDLE` (`last`, `black`, `e2e`), `CH1_MOTION`, `CH1_AUDIO`, `CH1_TC` (`source` or `output`), `CH1_FLOW`, `CH1_ATMOS`, `CH1_LOCK`, `CH1_PLAY_ON_TALLY` (`true`: a red light plays the channel, "Tally" below), `CH1_IDLE_PLAYLIST` (a playlist id; empty: none; "Operation" below). Per-operator keys are `OP1_LABEL` (default `Operator 1`), `OP1_CHANNELS` (the channels it owns, `1,2`; default for operator 1 every channel; with more than one operator every operator sets it, a channel has at most one owner, and an unowned channel belongs to no operator) and `OP1_MULTIVIEW` (`false`; `true` composes its multiview and adds its sender). A channel owned twice, an operator without channels, a channel out of range, an empty element (`1,`), several operators without `OP<n>_CHANNELS` or an `OP<n>_*` of an operator that does not exist exit 78. The channels an operator controls are kept in `REPLAY_STATE_DIR/config.json` as `OP<n>_CONTROLLED`.

`GET /api/v1/config/export` returns one JSON document (`version`, `settings`, `clips`, `playlists`). `POST /api/v1/config/import` accepts that document. Channel and camera labels and modes, `CH<n>_PLAY_ON_TALLY`, `CH<n>_IDLE_PLAYLIST` (it plays from the next stop or end), `TSL_SCREEN`, `TSL_MAP`, operator labels and `OP<n>_CONTROLLED` apply immediately (a label of an operator with a multiview also needs a restart for its sender's labels). Ports (`TSL_*` too, and `TSL_ENABLE`), format, counts (`REPLAY_OPERATORS` too), channel ownership and `OP<n>_MULTIVIEW`, the seed, and the domain are stored and take effect on the next start (`restart_required` in the response). IS-05 activations are kept in `REPLAY_STATE_DIR/routes.json` and restored after a restart.

## Operation

The UI is served on `/`. The pages are tabs with their own address (`/#shotbox`, `#lsm`, `#multiview`, `#library`, `#playlists`, `#cameras`, `#nmos`, `#settings`):

- **Shotbox**: one button per clip and playlist. One click cues it (yellow), the next plays it (green, with progress), the next pauses, the next resumes; an ended shot is grey. *Back to live*, *Stop*, speed presets, the target channel, and every channel's countdowns at the top: the playing time to the clip's OUT and to the playlist's end at the speed set (red under 5 s while it plays; ↻ for a playlist that loops), and its idle playlist. *Show* filters the buttons: all, clips, or playlists (kept in the browser). A playlist's button stacks the thumbnails of its first three clips. Keys: 1–9 and 0 select a button of the bank, Enter cues/plays it, Space is play/pause, PgUp/PgDn change the bank.
- **Operator**: a page is an operator (`?operator=<n>`, kept in the browser, default 1; a picker in the header only with several operators). The page's channel is the server's control of that operator: the channel picker shows its channels and sets its control (`POST /api/v1/operators/{o}/control`), for every page and UI of that operator; Tab (Settings) and the ShuttlePRO's button 13 step to its next channel.
- **Multiview**: the operator's composed multiview (`OP<n>_MULTIVIEW=true`; its JPEG preview five times a second), or without it a hint and the same layout from the channel and camera previews. A click on a channel controls it, on a camera puts it on the primary channel; Shift-click chooses cameras for *Create clip* (outlined).
- **LSM**: the channel monitor (a JPEG preview five times a second, or the full-motion mosaic in WebRTC mode; full motion is also the WebRTC monitor on the channel output), the cameras (click or 1–9 switches the angle), IN/OUT, Go IN/OUT, frame and second steps, Play/Pause/Live, the speed fader with presets and reverse, and the buffer timeline (drag to scrub, wheel ±1 frame, Shift ±1 s). In JPEG mode, while the channel is not live, every camera shows its stored frame at the channel's position (the synced pick, with its timecode, or NO FRAME), the row swapped together. *Create clip* asks for name, the angles (the channel's camera, all, or a chosen set), colour and tags.
- **Library**: search, the clip inspector (IN/OUT frame by frame, speed, modes, end action, name, colour, tags), export, consolidate, delete, upload.
- **Playlists**: entries with their own speed, end action and auto-advance; play on the selected channel. When an entry ends with *next*, auto-advance plays the next clip at once, otherwise it is cued and waits for Play. *Loop* starts the playlist again at its first clip after its last.
- **Idle playlist** (Settings, per channel): the playlist a channel plays when nothing else does. Set on an idle channel (stopped, ended or black) it plays at once; a live, scrubbed, playing, cued or paused channel keeps its shot, and the idle playlist starts at the next clip end, stop or playlist end. It also plays at start, whenever the channel is stopped (*Stop*, `stop`), and when a clip or a playlist ends (instead of *freeze*, *black*, or the end of a playlist; *loop* and *return to live* keep theirs). It always loops, and every clip plays on: its entries' end actions and auto-advance are not used. A cue, a play, *Live* or a pause take the channel as before. Without an idle playlist, *Stop* ends the shot where it stands. The setting is kept in `REPLAY_STATE_DIR/config.json`; deleting the playlist clears it.
- **Cameras**, **NMOS**, **Settings** (per channel the motion, audio and timecode mode, lock to the first channel, the idle playlist, *Play on red light* and the tally; configuration export and import, the keyboard map, a WebHID jog/shuttle, a Web MIDI X-Touch One). The modes apply at once and are not kept over a restart (`CH<n>_MOTION`, `CH<n>_AUDIO`, `CH<n>_TC` set them at start); *Play on red light* and the idle playlist are kept in `REPLAY_STATE_DIR/config.json`.

A channel that stands still (paused, cued, at a clip's end with *freeze* or *black*, or at speed 0) is silent: its audio fades out over two frames, and fades in over two frames when it plays again or goes live. Before 1.5.0 it repeated the samples of the frame it stood on (a buzz).

The default keys are Space play/pause, I/O mark IN/OUT, Shift+I/O go to IN/OUT, ←/→ one frame, Shift+←/→ one second, ↑/↓ speed ±5 %, L live, C create clip, Tab the operator's next channel; the Settings page changes them (kept in the browser). WebHID works with a Contour ShuttleXpress, ShuttlePRO or ShuttlePRO v2 in Chrome or Edge, on a secure page (https or localhost): the ring sets the speed and plays, the jog wheel steps frames. Web MIDI works with a Behringer X-Touch One in its Mackie Control mode (Settings, Chrome, Edge or Firefox, on a secure page): the fader sets the speed from 0 to 100 % and plays (bottom pauses), the motor fader follows the speed, the wheel steps frames, and Scrub switches the wheel to shuttle (5 % a tick); Play, Stop and ◀◀ / ▶▶ work too.

HTTP on `WEB_PORT`:

| Method | Path |
| --- | --- |
| GET | `/livez`, `/readyz`, `/statusz`, `/metrics`, `/` |
| GET | `/api/v1/status`, `/api/v1/config`, `/api/v1/config/export`, `/api/v1/nmos`, `/api/v1/clips`, `/api/v1/playlists`, `/api/v1/playlists/{id}`, `/api/v1/audio`, `/api/v1/audio/{id}` |
| GET | `/api/v1/channels/{n}/preview.jpg`, `/api/v1/cameras/{n}/preview.jpg[?tai_ns=<P>]` (JPEG mode; with `tai_ns` the stored frame at that position, 404 when there is none), `/api/v1/clips/{id}/thumbnail.jpg`, `/api/v1/preview/map` |
| GET | `/api/v1/operators`, `/api/v1/operators/{o}`, `/api/v1/operators/{o}/multiview/layout`, `/api/v1/operators/{o}/multiview/preview.jpg` (with `OP<n>_MULTIVIEW`) |
| GET | `/widgets`, `/widget/transport?channel=<n>[&clip=true][&presets=false]`, `/widget/clip-list[?channel=<n>]`, `/widget/playlist-editor[?playlist=<id>]`, `/widget/timeline?channel=<n>`, `/widget/multiview[?operator=<n>]` (`transport`, `timeline` and `clip-list` take `operator=<n>` instead of `channel`; with `&theme=dark\|light\|transparent`) |
| POST | `/api/v1/channels/{n}/transport` (`command`: `play`, `pause`, `stop`, `live`), `/idle-playlist` (`playlist`: an id, `""` for none), `/speed` (`speed`, −1…2), `/position` (`frames`, `seconds` or `tai_ns`), `/marks` (`which`: `in`, `out`, `goto-in`, `goto-out`), `/angle` (`camera`), `/mode` (`motion`, `audio`, `timecode`: `source` or `output`), `/lock` (`enable`) |
| POST | `/api/v1/operators/{o}/control` (`channels`: the channels it controls, the first is the primary; today one) |
| POST | `/api/v1/clips` (`channel`, `name`, `all_angles` or `angles` (cameras), `force`, `colour`, `tags`), `/api/v1/clips/{id}/export`, `/api/v1/clips/{id}/consolidate`, `/api/v1/shotbox/{id}` (a clip or playlist; `channel`) |
| POST | `/api/v1/playlists` (`name`, `clips` or `entries`, `loop`, `aux`), `/api/v1/playlists/{id}/play` and `/cue` (`channel`), `/api/v1/uploads?name=…` (the file is the body; answers `id` and `kind`: `clip`, or `audio` for a file without video), `/api/v1/config/import`, `/api/v1/control` (`action`: `play`, `pause`, `stop`, `live`, `in`, `out`, `scrub`, `speed`; `channel`) |
| PATCH | `/api/v1/clips/{id}` (`name`, `in_ns`, `out_ns`, `speed`, `motion`, `audio`, `end`, `colour`, `tags`, `force`) |
| PUT | `/api/v1/playlists/{id}` (`name`, `loop`, `entries`: `clip_id`, `speed`, `end`, `auto_advance`, `transition` (`cut`, `mix`), `transition_frames`, `audio_frames`, `own_audio`; `aux`: `source`, `level_db`, `loop`, `fade_out_frames`, `duck_db`, `attack_ms`, `release_ms`), `/api/v1/audio/{id}` (`name`) |
| DELETE | `/api/v1/clips/{id}`, `/api/v1/playlists/{id}`, `/api/v1/audio/{id}` |
| WebSocket | `/api/v1/events` (the status, ten times a second) |

Request bodies are JSON objects. A missing or invalid value answers 400 with `{"error": …}`, an unknown channel, camera, clip or playlist 404, and `POST /api/v1/clips` answers 409 when clips already keep `REPLAY_PROTECT_MAX_PCT` of the storage (send `force: true` to create it anyway). Channel commands answer with the status. The status has each channel's timecode as the output carries it (`timecode`) and the source timecode of its position, IN and OUT (`position_tc`, `in_tc`, `out_tc`), all at the house rate, non-drop-frame, from the TAI time of day, and `target_speed`, the speed set on the channel (`speed` ramps to it while playing; a new clip takes `target_speed`). A new IN or OUT sent with `PATCH` needs a recorded frame within one frame period and lands on it (400 otherwise); a longer clip at the protection cap answers 409 unless `force` is set. Clip and playlist-entry speeds are 0.01–2: a clip plays forward. A playlist `PUT` keeps entries whose clip was deleted (playback skips them). Playlists have `loop`; the list `GET /api/v1/playlists` gives each one's entry count, its clips in order (`clip_ids`) and its `aux_source`. Since 1.6.0 an entry has a transition into it: `transition` `cut` or `mix` with `transition_frames` (1–250, default 25), an equal-power audio crossfade of `audio_frames` (−1: as the mix, 2 frames on a cut; 0: a hard audio cut), and `own_audio`; a playlist has an `aux` track (a clip's audio or an audio item, `level_db`, `loop`, `fade_out_frames`, ducked by `duck_db` over `attack_ms`/`release_ms` while an entry's own audio plays). A partial `aux` on `PUT` changes only its fields. Per channel the status adds `own_audio`, `transition` and `aux` (see the specification, §5.4 and §7). Per channel the status has the countdowns `clip_remaining_ns` (to OUT at `target_speed`) and `playlist_remaining_ns` (to the end of the playlist: after the first entry that does not end with *next*, else after the last; a looped playlist, the end of this pass; the time an entry waits cued is not counted), both `null` when there is nothing to count or the speed never gets there (0, or an entry that loops), and `playlist_loop`, `idle_playlist` and `idle` (the channel plays its idle playlist). Previews are made on request and kept a little while for other UIs: 640 pixels wide for a channel (its last output grain, 150 ms), a quarter-size decode of the stored JPEG for a camera (its newest frame, 1 s) and a clip (its IN frame, 404 when that frame is gone). The WebSocket never waits for a client: one that cannot take a status message at once is disconnected, and the UI reconnects.

`/livez` is 200 as soon as HTTP listens. `/readyz` and the API are 503 (`{"status":"indexing"}`) until the buffer is indexed, then `/readyz` is 200 when the process is serving. If `NMOS_REGISTRY_ADDRESS` is set and NMOS is enabled, it is 200 only after the Query API at `NMOS_QUERY_ADDRESS:NMOS_QUERY_PORT` lists this node. `/metrics` is Prometheus text with the prefix `mxl_replay_`.

On SIGTERM the process stops playout, releases MXL readers and writers, removes its NMOS resources so the registry receives DELETEs, and, when `MXL_CLEANUP_ON_EXIT=true`, deletes only its own output domain. It then exits 143. Work still running after `SHUTDOWN_TIMEOUT_S` is abandoned.

Playout channels are NMOS senders (video `video/v210`, audio `audio/float32`, data `video/smpte291`) in the replay's own domain, labelled `<channel label> Video`, `Audio` and `Data`. An operator with `OP<n>_MULTIVIEW=true` adds one video sender `<operator label> Multiview` (`video/v210` at the house format, no audio or ANC, grouped `<operator label>:Multiview`); its ids come from the operator number, and `GET /api/v1/nmos` lists it under `multiview_senders`. Inputs are receivers, labelled `<camera label> Video` and `Audio` the same way. A receiver accepts activation before the flow exists and stays `waiting` until the grain can be read. A connected camera input that records nothing for `REPLAY_INPUT_STALL_S` (its writer stopped or restarted, the flow was removed, a fabrics mirror lost its link) logs `recording_stopped` once, with `camera`, `phase` and `reason` (`no_grains`; `invalid_grains`: grains arrive but are invalid or incomplete; `flow_missing`: the flow cannot be opened). Recording resumes by itself when grains come back, also on a flow that was removed and created again, and logs `recording_resumed` with the `gap_ms`. Nothing is stored for the gap. Camera audio (`CAM<n>_AUDIO`, default on) is stored with each video frame: the frame's samples of a 48 kHz `audio/float32` flow, `REPLAY_AUDIO_CHANNELS` of its channels (2 by default; a mono flow fills the first two). Another sample rate leaves the audio receiver `unsupported`. Interlaced video (1.8.0) follows the [shared MXL interlaced convention](https://github.com/LeeO86/mxl-multiviewer/blob/main/docs/mxl-interlaced.md). With an interlaced `REPLAY_FORMAT` (`1080i25`, `1080i2997`) the replay records an `interlaced_tff` camera at the house frame rate as frames: it reads the two fields of each frame (grain 2k, the top field, and 2k+1) and weaves them into one frame, so clips, jog and slow motion work on frames as in a progressive house. The channels write each frame back as two fields (`interlaced_tff`, the same grain order) and their ANC timecode at the field rate (one grain per field, F bits 0b10 and 0b11), so downstream sees 1080i. Jog steps and positions are whole frames; field-accurate jog is not supported, and a paused or slowed woven frame shows both fields (combing on fast motion). The ANC field mark is bit 59 at 25 frames and bit 27 at 29.97 (non-drop-frame timecode). The video receivers' NMOS caps say `interlace_mode` `progressive`, in an interlaced house also `interlaced_tff`, with `grain_rate`, `frame_width` and `frame_height` limited to the house's. A routed flow that cannot be recorded is not read: an interlaced flow in a progressive house (`reason` `interlaced`), bottom field first (`interlaced_bff`), an interlaced flow at another frame rate (`interlaced_rate`), and in an interlaced house a progressive flow at another rate (`rate`) or any flow with another raster (`raster`). Its route state is `unsupported` (red on the Cameras and NMOS tabs), `mxl_video_unsupported` is logged once with `camera`, `phase`, `flow` and `reason`, and `record_unsupported_total` counts it. The flow is checked again once a second, so a writer that makes it again in a recordable format is recorded. An HFR camera takes its audio with phase 1. The process does not write into a mirror domain.

A camera whose audio delivers no samples for `REPLAY_INPUT_STALL_S` worth of video frames while its video records logs `recording_audio_stopped` (`camera`, `reason`: `flow_missing` or `no_samples`) once, and `recording_audio_resumed` with `gap_ms` when it is back; those frames are stored without audio. A channel that falls more than `REPLAY_OUTPUT_SLACK_GRAINS` (default two) grains behind its output clock continues at the current grain (a resync); up to that it writes the grains it missed back to back: `output_resyncs_total` counts it and the log has `output_resync` (`channel`, `resyncs` since the last line, `jumped_grains`) at most every 10 s. One at the start is normal (the first grains set up the GPU path). Since 1.8.3 the frames a channel needs next are read ahead on a loader thread: 1 s ahead of its position, the first second of a cued shot, and, 2 s before OUT, the first second of the clip it plays next (the next playlist entry, the idle playlist's), so a transition does not wait for the disk.

In `interpolate` the optical flow of each source pair is computed ahead, by a worker per channel, for the pairs the channel's next 8 grains need (a paused channel: its own pair and the first ones of a play; a command starts them at once). The playout never waits for a flow: a grain whose flow is not ready yet is blended, counted in `interpolation_fallbacks_total` and logged as `interpolation_fallback` (`channel`, `fallbacks` since the last line, `flow_ms`: the last flow's time) at most every 10 s. On a GPU shared with another process the channel then blends some grains instead of falling behind. Without such load the first 1–3 grains of a play that starts right after its cue can be blended (lab A16: 22 ms per flow), and so can a few grains on a GPU the replay saturates alone. GPU stream priorities: playout first, then the recording, then the flows.

Each grain's time is a histogram, `playout_seconds{channel,stage}` (`render`: the audio and the picture, `publish`: the MXL write of the picture and ANC; 1.8.3). Since 1.8.7 a grain's audio is written to MXL first, before its picture is rendered: the audio needs only the channel's position, so it no longer waits 10–20 ms for a busy GPU. It is still one write of the grain's samples (960 at 50p). At 50p a channel whose `render` takes more than 20 ms on average falls behind and resyncs, and the skipped grains' audio is missing from the output. At speed 1 most of `render` is the decode of the stored JPEG. The GPU build decodes it with nvJPEG's GPU Huffman decoder (lab A16: 9 ms for a detailed 1.7 MB 1080 frame, 21 ms with the CPU Huffman decoder it falls back to). A grain that shows the previous grain's stored picture does not decode it again (`playout_repeated_pictures_total{channel}`): a 25p upload in a 50p house decodes every second grain. A GPU that other processes keep busy still makes each decode slower: the GPU stream priorities order only the replay's own work.

The next 2 grains' stored pictures are decoded ahead (1.8.5): a worker per channel, with its own GPU stream and nvJPEG state, decodes the frames the position and speed say come next (frame A, and B of a grain between two frames) into 10 slots (a repeat of the picture before it is skipped: the output thread does not decode it either), and the output thread copies the decoded picture instead of decoding it. A slower decode on a busy GPU then overlaps the grains before it. Since 1.8.6 also the clip after OUT (the next playlist entry, auto-advance or cued, the idle playlist's next or first entry, a loop back to IN: its first 6 frames at its speed, from 12 grains before the playlist's longest transition starts), both entries of a mix on the GPU (the incoming one 6 grains ahead: a mix needs two new pictures a grain, and the frames decoded before it keep the worker ahead), and a cued shot's frame and the first frame of its play at the cue. The output thread waits at most 5 ms for a frame the worker is still decoding, and decodes a frame itself after a jump, a speed or angle change and close to live (the next frame is recorded just as it is needed). `decode_ahead_frames_total{channel,result}` counts each frame the output thread needed: `hit` (decoded ahead), `late` (still decoding after the wait), `miss` (decoded on the output thread); `decode_ahead_wait_seconds{channel}` is the time it waited. It costs about 70 MiB of GPU memory per channel (10 slots of a 1080 picture, about 4 MB each, and the worker's nvJPEG state). Without a GPU the worker decodes single frames into v210 (not the two frames of a blend).

`REPLAY_SYNTHETIC=true` feeds a moving test raster into the recorder so the UI and the integration test can run without other MXL flows. With `REPLAY_SYNTHETIC_FILE` set to a file of raw v210 pictures of the house raster (made with `ffmpeg … -c:v v210 -f rawvideo`), every camera records those pictures instead. Each camera starts at another place in the file and runs on its own thread, like an MXL reader. This gives real pictures for measurements without MXL (`tests/bench/replay_bench.py`).

## Render ahead (slow motion)

A clip can be rendered ahead of time at a slow speed into a new library clip (tags `rendered,<engine>`, motion
`repeat`, `time_scale` and clip speed = the render speed: it plays its smooth slow motion by default, and as the
speeds stay real time, 100 % plays the action as it happened). It exists from the start of the render and can be
played while it renders (beyond the render head the source shows, blended). The render uses a better interpolation than live playout can
afford: `rife` (Practical-RIFE 4.26 through ONNX Runtime on the GPU, the `mxl-replay-rife` helper), `nvof`
or `dis` (the preset, default `quality`), both bidirectional. One job runs at a time; the others wait.

- `POST /api/v1/clips/{id}/render` `{"engine": "rife"|"nvof"|"dis", "speed": 0.05–1, "preset"?}` → 202, the job
- `GET /api/v1/renders` → jobs, newest first: `state` (`queued`, `running`, `done`, `failed`, `cancelled`),
  `progress`, `frames_done`, `frames_total`, `fps`, `result_clip_id`, `error`
- `DELETE /api/v1/renders/{id}` → 204; cancels a queued or running job

With `REPLAY_WORKERS`, RIFE renders and clip exports run on a render worker (`mxl-replay-worker`,
docs/worker-protocol.md):

- `POST /api/v1/clips/{id}/render` and `…/exports` take `"where": "auto" | "local" | "<worker name>"` (default `auto`;
  an unknown name is 400).
- Jobs show `where` (`"local"`, the worker's name, or `null` while queued), `worker` (name or `null`) and `phase`
  (`queued`, `sending`, `rendering`, `encoding`, `fetching`, `done`, `failed`, `cancelled`).
- `GET /api/v1/workers` → `[{name, url, state, protocol, version, gpu, queue: {renders, exports}, last_seen_ns, error}]`,
  state `ok`, `busy`, `unreachable`, `unauthorized` or `incompatible`; the status has the same `workers` and
  `local_jobs`.
- The worker gets only the in-betweens' sources and sends back the in-betweens; the clip plays while it renders as
  before. A worker that restarts gets the rest of the job again; one that is gone for about 30 s hands the rest of the
  render to the next worker, or to this server with `REPLAY_LOCAL_JOBS=fallback`.

Renders and exports run below the live work: their threads and the RIFE helper at nice 10 and I/O priority
best-effort 7. While a channel plays a clip or a playlist, `REPLAY_JOBS_ON_AIR` holds them back (default
`throttle`: renders at `REPLAY_RENDER_MAX_FPS`, default 4 pictures a second, exports in real time; `pause`: they wait
until no channel plays). A channel playing the clip that is rendering does not hold its own render. A job held back
shows `"held": "on_air"` (else `null`) in `GET /api/v1/renders` and `GET /api/v1/exports`, and
`mxl_replay_jobs_held_seconds_total{kind}` counts the time it waited. A render cut off by a restart leaves nothing: its
clip is removed when the replay starts again (`render_clip_removed`).
- `GET /api/v1/status`: `render_engines`, `flow_modules`, `interp_method`, `nvof_grid`; per channel `flow`

RIFE needs the image built with `--build-arg ORT_VERSION=1.23.2 --build-arg
RUNTIME_IMAGE=nvidia/cuda:12.8.1-cudnn-runtime-ubuntu24.04` (ONNX Runtime's CUDA provider needs cuDNN 9 and
cuBLAS; the model comes from vs-mlrt's `rife_v4.26` export). Such an image also gets the TensorRT runtime
(`TENSORRT_VERSION`, empty for none; its engine builder only for `TENSORRT_SMS`, default `75 86 89`).

The replay keeps one helper running (`mxl-replay-rife --serve`, started with the replay at nice 10 and I/O priority
best-effort 7, and again for the next render if it stops; with `REPLAY_WORKERS` set it starts with the first local
render instead): it loads the model once and runs it once at the house picture size, so a render starts at
once. TensorRT builds its engine for a picture size on the first start (about 90 s on the A4000) and keeps it
in `<REPLAY_STORAGE_DIR>/rife-cache`; later starts load it in under a second. Renders queued meanwhile wait.
The helper works as a pipeline: a thread decodes the next pictures (a pair's second picture is the next pair's
first), the GPU converts them to RGB, runs the model and converts back without leaving the GPU, and two threads
encode the results. Measured on an RTX A4000 with 1080p pictures, 148 source pictures at 50 % (147
in-betweens): 27.0 s with the helper of 1.8.7-lm.3 (5.4 per second), 11.2 s with this pipeline on CUDA (13.1),
5.1 s with TensorRT FP16 (28.9); at 25 % (441 in-betweens) 13.2 s (33.4 per second). The on-air policy holds a render with the helper's
`pause` and `resume` commands, between pictures (not SIGSTOP: the helper is kept for the next render and must still
take a cancel). The first lab run of the GPU colour conversion (nvJPEG, 13.7 pictures/s; docs/benchmarks) is
superseded by this pipeline.

## Multiview

An operator is a control position (EVS LSM style): it owns channels (`OP<n>_CHANNELS`) and controls one of them now, its primary. Only an explicit action changes control: the channel picker, Tab, the ShuttlePRO's button 13, or `POST /api/v1/operators/{o}/control`. A tally play, an idle playlist, auto-advance or a channel command does not. The status has `operators` (`index`, `label`, `channels`, `controlled`, `primary`, `multiview`) and per channel `operator` (its owner, `null` when unowned).

Every camera follows the primary channel at one position (the synced pick): each shows its stored frame nearest the channel's position within half its frame period, else NO FRAME, never a distant frame. Live, the position is the stored frame the channel showed, and a camera whose frame there is not stored yet shows its newest one when that is at most 4 frames older. While the primary plays an upload clip, the cameras show NO FRAME. `GET /api/v1/operators/{o}` has the pick per camera (`frame_ns`, `offset_ns`, `tc`, and `on`: the channels showing it now). The LSM page's camera row and `GET /api/v1/cameras/{c}/preview.jpg?tai_ns=` use it.

With `OP<n>_MULTIVIEW=true` the replay composes the operator's multiview: one v210 picture at the house raster with a header (`<operator> · FOLLOWING <channel>`, its state and timecode), the operator's channels on top (two at 960×540 in 1080) and every camera below (four a row at 480×270). Labels, state and timecodes sit in caption bands under the pictures, and the strips in a channel's colour (one for each channel showing a camera) in a thin band above the camera's picture, so nothing covers the pictures but the tile borders, the tally borders and the controlled channel's outline. The lines left over are shared evenly between the rows (at 1080 with two channels and four cameras: 36 lines before each row, 40 at the bottom).

Writing and composing are separate. An output thread writes the latest finished picture to MXL every grain and never waits for a compose; a composer thread composes 25 times a second at 50p, at a lower CPU priority than the channels (nice +10), with up to three workers for the tiles and the packing. A slow compose only shows a picture one more tile period (`multiview_compose_skipped_total`). A compose draws only what changed: a tile whose picture changed (channel tiles are scaled from the channels' output, a camera tile is decoded at a quarter size only when its frame changes) and an overlay region whose text changed (a live channel's timecode redraws its timecode box only), and packs only those rectangles. The overlays use Blend2D and DejaVu Sans as mxl-multiviewer does. `GET /api/v1/operators/{o}/multiview/layout` lists the tiles (the pictures); `…/preview.jpg` is the picture, 1280 wide (both preview modes). In WebRTC mode the picture is also a full-motion stream of its own, `<PREVIEW_PATH_PREFIX>/multiview-<n>` at 25 pictures a second (see "Previews"), which the `#multiview` page and the `multiview` widget play; in JPEG mode they show the JPEG five times a second. It has no audio.

Cost, measured on mxl-test (16 vCPU AMD EPYC-Genoa VM without GPU, shared with the rest of mxl-stack, load average 6–9), 4 cameras and 2 channels at 1080p50, JPEG, no page open, channel 2 live, process CPU over 60 s:

| Channel 1 | `OP1_MULTIVIEW=false` | `true` | Composer threads | Compose (mean) | Late grains a minute | Skipped tile grains a minute |
| --- | --- | --- | --- | --- | --- | --- |
| live | 1.37–1.40 cores | 1.82–1.94 | 0.41–0.43 | 6.6–7.1 ms | 0 | 0–1 |
| paused | 1.26 | 1.46 | 0.17 | 3.3 ms | 0 | 0 |
| 0.5× | 1.41 | 1.84 | 0.39 | 6.9 ms | 0 | 0 |

Before (the composer wrote what it composed, the whole overlay redrawn and packed each time): 19.6–20.8 ms live, 11.4 ms paused, 30–55 % of the grains written late, 0.50 cores live. Most of a live compose is now the four JPEG decodes; scaling, overlay and packing are about a third of it. Neither channel resynced in 5 minutes with the multiview (one resync of channel 1 without it), no camera dropped a frame, and all four cameras showed the same frame in every sample.

## Previews

`REPLAY_PREVIEW_MODE` picks one of two ways the UI shows cameras and channels; the replay never makes both.

- `jpeg` (the default): the pictures above, made on request (a channel 5 times a second on the LSM page, a camera once a second).
- `webrtc`: **one mosaic** of every channel and every camera at 25 pictures a second (every second grain at 50p, every grain up to 30p), encoded **once** as H.264 with NVENC and published to MediaMTX, which serves WebRTC (WHEP) and HLS. The page opens one WHEP session and shows every picture as a `<video>` on that one stream, cropped to its tile in every browser: the video sits in a box with the tile's aspect ratio and `overflow: hidden`, and a CSS transform scales and moves it so only the tile shows (CSS `object-view-box` would be Chrome and Edge only). There is no audio. Without NVENC (no GPU, or `video` missing from `NVIDIA_DRIVER_CAPABILITIES`) libx264 encodes it and `preview_nvenc_unavailable` says why. Camera and channel JPEGs answer 404; clip thumbnails stay.

The mosaic has the channels at 640×360 (three a row) above the cameras at 480×270 (four a row): 1920×630 for 2 channels and 4 cameras. A canvas taller than 1080 lines is scaled down to fit 1920×1080. `PREVIEW_MOSAIC_SCALE=2` doubles every tile and that bound (3840×1800 for 2 channels and 8 cameras); NVENC encodes it as well, a CPU-only host pays about four times the compose and x264 time. `GET /api/v1/preview/map` lists every tile (`ch<n>`, `cam<n>`) with `x`, `y`, `w`, `h`, the canvas size, the stream path and the WHEP and HLS URLs. Each camera's reader and each channel's playout thread draw their own tile from the grain they already have on the GPU (area average; without a GPU point-sampled on the CPU), so nothing extra is decoded or copied to the host.

The platform's preview contract: with `PREVIEW_PUBLISH_URL` the mosaic goes to that shared MediaMTX as `<PREVIEW_PATH_PREFIX>/mosaic` over RTSP/TCP and the replay starts no MediaMTX; set `PREVIEW_WHEP_URL` (and `PREVIEW_HLS_URL`) to its public bases so the page plays from there. Without it the image's MediaMTX runs as a child of the replay (restarted when it exits, stopped with the replay) on these ports, chosen next to the other media functions:

| Port | Own MediaMTX |
| --- | --- |
| 8854/tcp | RTSP ingest, 127.0.0.1 only |
| 8689/tcp | WHEP (WebRTC) |
| 8688/tcp | low-latency HLS |
| 8489/udp+tcp | WebRTC ICE (host candidate `NMOS_HOST_ADDRESS`) |

mxl-webrtc-monitor uses 8554/8889/8888/8189 (and 9997/9998), the FlowXer engine 8654/8989/8988/8289/9897, mxl-multiviewer 1.4.0 8754/8789/8788/8389. A collision with `WEB_PORT` or `NMOS_PORT`/`+1` exits 78. `/statusz` has `preview` (`mode`, and in WebRTC mode `publish` own or shared, `publish_url`, `path`, `state` connecting/publishing/error, `error`, `encoder` nvenc or x264, `frames`, the own MediaMTX's `running` and `restarts`, `streams`).

Lab, NVIDIA A16 (GPU 3), 4 cameras 1080p50 from the test player and 2 live channels, buffer in RAM, CPU of the replay process over 60 s, three runs per mode (they spread by about ±0.03 cores):

| Preview | Replay CPU (cores) | Pictures |
| --- | --- | --- |
| JPEG, no page open | 0.77–0.82 | – |
| JPEG, one LSM page (5 channel + 4 camera pictures a second, median 5–7 ms each on the HTTP thread) | +0.04 | channel 5/s, cameras 1/s |
| WebRTC, NVENC, no viewer or one (Edge, LSM page) | 0.81–0.87, plus MediaMTX 0.01–0.015 (+0.016 with a viewer) | all 6 tiles at 25/s |
| WebRTC, libx264 fallback (`video` capability removed) | 1.13 | all 6 tiles at 25/s |

**Multiview streams.** In WebRTC mode each operator with `OP<n>_MULTIVIEW=true` also publishes its composed multiview as `<PREVIEW_PATH_PREFIX>/multiview-<n>` (next to the mosaic, same MediaMTX), at the composer's rate (25/s at 50p), by default 1920×1080 at 10 Mbit/s CBR (`PREVIEW_MULTIVIEW_MAX_HEIGHT`: a 16:9 box the stream fits into, aspect kept, never larger than the raster, even edges; `PREVIEW_MULTIVIEW_BITRATE_KBPS`; the mosaic has `PREVIEW_BITRATE_KBPS`, 5 Mbit/s). After each compose the composer hands the stream its latest picture and goes on; the stream's own thread (`rp-mvpub-<n>`, nice +10) scales it (bilinear), converts it to NV12 and encodes it with libx264 (CPU only: the composed picture is in host memory, so no NVENC even on a GPU host), with timestamps on the tile grid so it plays evenly. `GET /api/v1/preview/map` lists the streams in `multiview` (`operator`, `path`, `whep`, `hls`, `width`, `height`, `fps`), `/statusz` in `preview.streams` (`kind` `multiview`, `operator`, `state`, `encoder`, `frames`), the metrics in `preview_publish_state{stream}`, `preview_multiview_frames_total{operator}` and `preview_multiview_encode_seconds{operator}`. The `#multiview` page and the `multiview` widget play it over WHEP (one session per stream and page, connected again after a drop) and show the JPEG preview until the video plays; clicks are mapped through the video's picture rectangle.

Cost, measured on mxl-test (16 vCPU AMD EPYC-Genoa VM without GPU, shared with mxl-stack, load average 7–8), 2 cameras and 2 live channels at 1080p50, JPEG, shared MediaMTX, process CPU over 60 s: 1.60 cores without the multiview stream, 1.67–1.69 with it. The stream's threads (`rp-mvpub-1` and its x264 threads) take 0.23 cores: 7.4 ms per picture on average (at 1280×720, the first setting: scale 1920×1080 → 1280×720, NV12, encode, send) at 25 pictures a second; no tile grain was skipped. A browser (headless Chrome over the public WHEP) decoded 25.1 pictures a second at 1280×720 with none dropped. At 1920×1080 and 10 Mbit/s (the current setting) a picture takes 11.5 ms (no scaling, NV12, encode, send), the process 1.78 cores over 30 s, and the stream sends 2.7 Mbit/s of the 10 on two still test-pattern cameras (CBR is a ceiling: busy pictures get closer to it).

The NVENC path: 1.65–2.4 ms per picture in the encoder thread (copy on the GPU, encode, send), 1–2 % of the A16's encoder, SM load unchanged (47 %); perf shows the NVENC driver at about 0.02 cores and the encoder thread at 0.02. The cost does not grow with viewers (one encode; MediaMTX forwards). libx264 takes 4.1 ms per picture and about 0.3 cores more.

## Widgets

Operator screens (the platform's production designer) frame single controls of the replay:

| Widget | Query | Minimum size | Shows |
| --- | --- | --- | --- |
| `transport` | `channel` or `operator` (one is required) | 480×180 | label, state, timecode; the countdowns to the clip's OUT and the playlist's end; Cue (back to IN, paused), Play/Pause, Stop (the idle playlist), Live (E2E); speed fader 0–200 % and presets |
| `clip-list` | `channel` or `operator` (optional: without them a channel picker) | 400×300 | the shotbox's buttons for the channel: clips and playlists with the shotbox filter (all, clips, playlists), thumbnails, state and progress; a click cues, the next plays, the next pauses |
| `playlist-editor` | `playlist` (optional: without it a playlist picker) | 480×320 | the playlist's entries with speed, end action, transition, own audio, up/down and remove; *Add a clip*; the aux track; Loop on/off; every change saved at once |
| `timeline` | `channel` or `operator` (one is required) | 600×180 | the LSM tab's timeline for the channel (buffer, clip marks, IN/OUT; drag to seek, zoom); IN, OUT, Go IN, Go OUT, ±1 frame, Play/Pause |
| `multiview` | `operator` (optional, default 1) | 480×300 | the operator's composed multiview, or its layout from the previews without `OP<n>_MULTIVIEW`; a click on a channel controls it, on a camera sets the primary's angle, Shift-click chooses angles for *Create clip* |

`operator=<n>` instead of `channel`: the widget works on that operator's primary channel and follows its control. `transport` takes `clip=true` (IN, OUT, Go IN, Go OUT and Create clip with the automatic name) and `presets=false` (no speed presets); without them it looks as before.

`GET /widgets` lists them with a JSON schema of their parameters (the same list `/widget/<id>` checks); it answers an `Origin` that `WIDGET_FRAME_ANCESTORS` names (or `*`) with `Access-Control-Allow-Origin`. `GET /widget/<id>?…[&theme=dark|light|transparent]` is the page without the app around it, on the replay's own API; a bad parameter answers 400, an unknown widget 404. Only these routes carry `Content-Security-Policy: frame-ancestors <WIDGET_FRAME_ANCESTORS>` (default `'self'`), and none carries `X-Frame-Options`. The page posts `{type: "widget-ready"}` and `{type: "widget-size", w, h}` to its parent.

## Tally (IS-07 and TSL)

The replay takes tally from the Livemotion stack over NMOS IS-07 (the stack's `docs/tally-is07.md`): per channel the receivers `LSM A Tally Program` and `LSM A Tally Preview` (the channel's label), per camera `Cam 1 Tally Program` and `Cam 1 Tally Preview`. The stack connects them over IS-05 to its Program and Preview sources; the replay subscribes on the source's WebSocket (`connection_uri`; the stack's is port 7105) and needs no setting of its own. A rising red on a live link plays the channel as below; the first state after a (re)connection never plays, and a lost link (connection gone, or no message for 12 s) is off, shown as `link: "lost"`, and connects again by itself. While a channel's IS-07 receivers are connected its TSL tally is ignored. The status has per channel and camera `tally_state` `{program, preview, link, path}` (`link` `ok`, `lost` or `none`; `path` `is07`, `tsl` or `none`), and `tally` follows IS-07 when it is connected (Program 1, Preview 2, both 1).

### TSL


With `TSL_ENABLE=true` the replay receives TSL UMD 5.0 on `TSL_UDP_PORT` (UDP) and `TSL_TCP_PORT` (TCP, DLE/STX framing), as mxl-webrtc-monitor (1.2.0) and mxl-multiviewer do; the platform's tally controller sends it. The ports 8914/8915 are next to the multiviewer's 8910/8911 and the monitor's 8912/8913, so the three can share a host network. A port that cannot be bound exits 75. `TSL_SCREEN` filters the screen; display `i` is channel `i+1` unless `TSL_MAP` maps it (`display:channel,…`).

When a channel's red light comes on (LH or the text tally turns red; RH alone does not) and its shot is *cued* or *paused*, the channel plays, as `POST /api/v1/control {"action":"play"}` does, and `tally_play` is logged. Only the rising edge counts: a red that stays on (the controller repeats it) does not play again after a pause. A live, playing, ended or idle channel is not touched, nor one with `CH<n>_PLAY_ON_TALLY=false` (Settings: *Play on red light*; `POST /api/v1/channels/{n}/play-on-tally {"enable": false}` keeps it in `REPLAY_STATE_DIR/config.json`). The status has `tsl_enable` and per channel `play_on_tally`, `tsl_lh`, `tsl_rh`, `tsl_text_tally`, `tally` (text, else RH, else LH: 0 off, 1 red, 2 green, 3 amber; IS-07 when connected) and `tally_play_ns` (TAI of the last red-light play, 0 never).

## GPU flows

With `REPLAY_GPU_FLOWS=auto` (the default) and libmxl-gpu in the image (it is), on a GPU, the replay takes part in Livemotion's [mxl-gpu](https://github.com/livemotionch/mxl-gpu) add-on: an MXL flow can have a GPU copy, a ring of slots in VRAM with the host grain's layout, next to the ordinary host flow. Core MXL readers and writers, NMOS and IS-05 do not change.

- **Outputs**: each channel is the native writer of its output video's GPU copy (`<domain>/.mxl-gpu/<flow>/g-<gpu>/`) on the replay's GPU. A grain rendered on the GPU is copied into its slot on the device from the packed picture, before the download for the host grain; a grain made on the host (black, the idle picture, a CPU render) is uploaded. The slot is published after the copy is done, the host grain is written as before. Interlaced outputs publish their field grains (each field uploaded from the committed host field). While no reader holds the copy's demand the channel writes nothing into it (it keeps its heartbeat). Other functions on the same GPU (a GPU multiviewer, a keyer) read the output without a copy through host memory. The operators' multiviews and the MXL mosaics have no GPU copy.
- **Recording**: a recorded progressive camera with one phase, coded with nvJPEG, asks for its input's GPU copy on the replay's GPU (an `mxl-gpu-agent` on the host uploads host flows once per GPU, or the input's writer produces the copy itself). Each grain is then encoded from its slot (no upload): the recorder waits up to 2 ms for the grain in the copy, encodes, and keeps the picture only if the slot still held that grain afterwards; otherwise, and whenever the copy is missing (no agent, the agent restarting, a slot overwritten), it encodes the host grain as before, with no gap. Interlaced, HFR, VMX and CPU recording, inputs that are not recorded and inputs in a fabrics mirror use the host grain only and hold no demand.
- **Status**: `gpu_flows` in `GET /api/v1/status`: `state` (`on`, `unavailable` with `reason` `no_gpu`, `no_libmxl_gpu`, …, or `off`), `device` (the GPU's `g-` name), per channel in `outputs` its `state`, `flow`, `generation` and the grains `device` (copied on the device), `upload`, `skipped` (nobody read the copy) and `failed`, and per camera in `inputs` its `state` (`waiting`, `on`, `fallback`, `host` with the reason it is not eligible, `off`), `generation`, `imports` and the grains `gpu`, `host` and `fallback` (encoded from the copy, overwritten meanwhile, encoded again from the host). Logs: `gpu_flows`, `gpu_flow_output`, `gpu_flow_input` (on each state change and each new filler).

## Metrics

Prefix `mxl_replay_`. Cameras (label `camera`) report `record_frames_total`, `record_dropped_total`, `phase_missing_total`, `record_unsupported_total{camera,reason}` (a routed video flow that cannot be recorded, once per flow; `reason` `interlaced`, `interlaced_bff`, `interlaced_rate`, `rate` or `raster`), `storage_write_failed_total`, `storage_write_queue_bytes` (queued now), `storage_write_queue_peak_bytes`, `storage_write_queue_full_total` (frames dropped on a full queue), `storage_write_max_seconds` (the longest single frame write), `protected_bytes`, `disk_bytes`, and `record_last_frame_age_seconds`: seconds since the camera's newest recorded frame, counted from the process start at most. It stays below 0.1 s while the camera records and grows when it does not (also when it is not connected or `CAM<n>_RECORD` is off); the status has it per camera as `last_frame_age_s`. Channels report state, speed, and late grains. `frame_gpu_seconds{channel,stage}` is a histogram of GPU time; only `stage="flow"` (one flow computed ahead) is measured. Storage reports `write_bytes_per_second` (what the recorder wrote since the previous scrape, over at least a second: 0 when nothing records), `storage_measured_bytes_per_second` (the write test at start, `storage_bps` in the status), free bytes, and protected bytes. Channels also report `output_resyncs_total`, `read_ahead_bytes_total` (stored frames read ahead on the loader thread, 1.8.3), `flow_cache_hits_total` (grains interpolated with their flow), `interpolation_fallbacks_total` (grains blended because their flow was not ready, 0 from the start), `decode_ahead_frames_total{channel,result}` (stored pictures the output thread needed: `hit`, `late`, `miss`, 0 from the start; 1.8.5) and the histogram `decode_ahead_wait_seconds` (the output thread's wait for the decode worker). Previews: `preview_mode{mode}` (jpeg, webrtc) and in WebRTC mode `preview_publish_mode{mode}` (own, shared), `preview_publish_state{stream,state}`, `preview_encoder{encoder}`, `preview_frames_total`, `preview_encode_seconds` (histogram of one picture's copy, encode and send) and `preview_mediamtx_restarts_total` (own mode). Tally: `tsl_packets_total`, `tsl_errors_total` (malformed packets; both 0 from the start with `TSL_ENABLE`) per channel `tally_plays_total{channel,path}` (red-light plays by `is07` or `tsl`, 0 from the start) and the histogram `tally_latency_seconds` (IS-07: receipt − the state's `creation_timestamp`). Multiview (per operator with `OP<n>_MULTIVIEW`): `multiview_tiles_total{operator,result}` (tiles `drawn`, `repeat`: unchanged and not drawn again, `missing`: black or NO FRAME), the histogram `multiview_compose_seconds{operator}` (one composed picture), `multiview_late_total{operator}` (grains written after the next grain began, and resyncs of the output thread's grid, logged as `multiview_resync`; a slow compose does not delay them) and `multiview_compose_skipped_total{operator}` (tile grains skipped because the previous compose still ran). GPU flows (`REPLAY_GPU_FLOWS`): `gpu_flow_record_grains_total{camera,source}` (recorded grains encoded from the input's GPU copy, `gpu`; from the host grain, `host`; from the copy but found overwritten and encoded again from the host, `fallback`) and `gpu_flow_output_grains_total{channel,result}` (output grains written into the GPU copy on the device, `device`; uploaded, `upload`; while nobody read it, `skipped`; `failed`). A Grafana dashboard is in `deploy/grafana/`.

## Deploy

`docker/Dockerfile` builds `ghcr.io/leeo86/mxl-replay`. The image labels include `org.opencontainers.image.source`, `org.opencontainers.image.revision`, `org.opencontainers.image.licenses`, and `io.dmf.mxl.revision`.

| Tag | When |
| --- | --- |
| `nightly-dev` | push to `main`, the 04:00 UTC rebuild, and a manual run on `main` |
| `git-<sha7>` | every published build |
| `X.Y.Z`, `X.Y`, `X` | a `vX.Y.Z` release tag |

`nightly-dev` is the only tag that moves. Pull requests build the image and do not push it. On the platform the pod uses the pod network (not the host network), uid/gid 1000, `supplementalGroups: [1000]`, the MXL root at `/Volumes/mxl`, a writable `/config`, and probes on `/livez` and `/readyz`. `deploy/k8s/deployment.yaml` is that shape. `terminationGracePeriodSeconds` is 30, which is longer than `SHUTDOWN_TIMEOUT_S`.

```bash
docker run --gpus all \
  -e NVIDIA_DRIVER_CAPABILITIES=compute,video,utility \
  -e NMOS_HOST_ADDRESS=<this-container-ipv4> \
  -e NMOS_SEED=<production>-replay \
  -e NMOS_REGISTRY_ADDRESS=<registry-ipv4> \
  -e NMOS_DNS_SD=false \
  -e MXL_DOMAIN_SCAN_PATH=/Volumes/mxl \
  -e MXL_OUTPUT_DOMAIN_DIR=/Volumes/mxl/<instance> \
  -e MXL_CLEANUP_ON_EXIT=true \
  -e REPLAY_STATE_DIR=/config \
  -v /Volumes/mxl:/Volumes/mxl \
  -v /data/replay:/data/replay \
  -v replay-config:/config \
  -p 8150:8150 -p 3302:3302 -p 3303:3303 \
  ghcr.io/leeo86/mxl-replay:1.8.7
```

The Kubernetes deployment pins the pod to a node with a local NVMe `hostPath` and requests `nvidia.com/gpu: 1` with `runtimeClassName: nvidia`. GPU access uses the NVIDIA runtime class, so the container does not run as root and does not set `hostIPC`. Add `graphics` to `NVIDIA_DRIVER_CAPABILITIES` only if the OFA Vulkan path is enabled later.

`docker/docker-compose.demo.yaml` is the compose demo: registry, two test-player outputs as cameras, this replay, and the WebRTC monitor on the channel outputs.

GPU performance targets (concurrent 1080p50 interpolate channels, 2160p50, one hour with no late grains) are measured by the procedure in `docs/benchmarks/README.md`. They are not filled in until that run exists.

## Exit codes

| Code | Meaning |
| --- | --- |
| 0 | clean shutdown |
| 75 | temporary failure (storage or state directory, a port that cannot be bound (TSL ports too), unexpected error) |
| 78 | configuration, including a buffer that does not fit |
| 143 | SIGTERM |
