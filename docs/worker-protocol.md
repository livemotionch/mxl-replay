# Worker protocol v1 (as implemented)

`mxl-replay-worker` runs RIFE clip renders and clip exports for one or more replays. The design and its reasons are
in `docs/plans/remote-workers.md`. This page describes what the worker answers today: phase 1 (renders) and
phase 2 (exports). The code is `src/worker/protocol.{hpp,cpp}` (shared with the replay's client),
`src/worker/worker.{hpp,cpp}` and `src/worker/exportjob.{hpp,cpp}`.

## Running it

The worker is in the replay image: `mxl-replay-worker`. It links the picture codecs, the HTTP server and the
metrics (`replay-media`) and the clip exporter with FFmpeg and its GPU code (`replay-export`), with no engine, MXL or
NMOS.

| Setting | Default | Meaning |
| --- | --- | --- |
| `WORKER_PORT` | 8160 | HTTP port |
| `WORKER_TOKENS` | (required without `WORKER_TOKENS_FILE`) | `name:token,…`, one bearer token per replay. The name appears in logs; the token never does. |
| `WORKER_TOKENS_FILE` | empty | A file with more `name:token` entries (commas or lines), read at start and again within a second of every change (a new file renamed over it works): a replay is paired or unpaired without a restart. With it `WORKER_TOKENS` may be empty; a missing or empty file is no tokens from it. A file that does not parse keeps the tokens in use (`worker_tokens_file_invalid`); a change logs `worker_tokens` with the client names. |
| `WORKER_SCRATCH_DIR` | `/data/worker` | Sources, results, upload bodies. **Wiped at start.** Must be absolute and not `/`. |
| `WORKER_MAX_RENDERS` | 1 | Renders at once (1–16) |
| `WORKER_RENDER_MAX_FPS` | 0 | A RIFE render's in-betweens a second (0: no cap; up to 1000, decimals allowed). The helper is held between pictures (`pause`/`resume`) as the replay paces its own renders, so a worker on a GPU it shares with live work (an I/O server's mixer, multiviewer, encoders) leaves the rest to them. Time held: `mxl_replay_worker_render_held_seconds_total`. |
| `WORKER_MAX_EXPORTS` | 1 | Exports at once (0–16). 0 offers no export format. |
| `WORKER_LEASE_S` | 60 | A job with no request for this long (and no open results stream or source upload being stored) is cancelled and its scratch deleted (5–86400) |
| `WORKER_KEEP_FILES_H` | 24 | A finished export's file is kept this long after the job ended, whatever its lease (1–720) |
| `REPLAY_RIFE_MODEL` | `/usr/local/share/mxl-replay/rife.onnx` | As in the replay. The helper is `/usr/local/bin/mxl-replay-rife`. |
| `REPLAY_RIFE_PROVIDER` | `auto` | As in the replay: `auto` (TensorRT FP16 when the image has it, else CUDA), `tensorrt` or `cuda`. TensorRT engines are kept in `<WORKER_SCRATCH_DIR>/rife-cache`, which the wipe at start leaves alone. |
| `WORKER_FAKE_ENGINE` | empty | `blend`: no helper. A CPU blend of A and B at the phase stands in for RIFE, so CI and GPU-less hosts can run it. |
| `WORKER_FAKE_DELAY_MS` | 0 | A pause after each picture of the fake engine, and between the frames of an export (tests) |
| `LOG_LEVEL`, `LOG_FORMAT` | `info`, `json` | As in the replay |

An invalid setting exits 78. A scratch directory or a port that cannot be used exits 75. SIGTERM exits 143.

The worker offers the engine `rife` when the helper and the model exist, or when the fake engine is on. It offers
the export formats its FFmpeg can write (`mp4` with `libx264` or `h264_nvenc`, `prores` with `prores` or
`prores_ks`) unless `WORKER_MAX_EXPORTS=0`. `accepting` is false when it offers neither an engine nor a format.

**The RIFE helper.** Each render slot keeps one `mxl-replay-rife --serve --model … --provider … --cache …` running,
started with the slot's first job (nice 10; it ends with the worker) and kept for the next jobs, so the model (and
TensorRT's engine) is loaded once per slot and picture size. A job is a `quality <q>` and a `render <manifest>`
command to it; its `progress` lines are the results, `done`, `cancelled` or `failed <why>` end the job. A helper that
ends in the middle fails that job and is started again for the next. The first job of a picture size after an
update builds the TensorRT engine (about 90 s on an A4000) before its first picture; later ones load it from
`rife-cache`.

## Authentication

Every `/v1/…` request carries `Authorization: Bearer <token>`. A missing or unknown token answers 401 (with
`WWW-Authenticate: Bearer`) and counts `mxl_replay_worker_unauthorized_total`. Tokens are compared in full, in
constant time. A job belongs to the client that created it: another client gets 404 for it, and 409 if it tries
to create the same key. `/livez` and `/metrics` need no token.

A body is checked from its headers before it is read: a source upload (written to a file as it arrives) needs a
valid token and an existing job of that client (401, 404); any other `/v1/…` body (a job spec) needs a valid token
(401) and may have at most 64 MiB (`kMaxJsonBody`, 413). A refused body is read and dropped, or not sent at all after
`Expect: 100-continue`; it is never held in memory.

## Job keys

`[A-Za-z0-9._-]`, 1–200 bytes, not starting with `.` and without `..` (`validJobKey`). The worker does not
interpret them. The replay uses `<NMOS node id>.<boot nonce>.<job id>`: the node id is stable across restarts, the
nonce (16 hex digits) is random at each start of the replay, and job ids (`render-1`, `export-3`) start again after a
restart. So a job of a new run never meets a job an earlier run left on the worker (which would answer 409, another
spec), while every resubmission within a run uses the same key and stays idempotent.

## Endpoints

Errors are `{"error": "…"}`.

| Method and path | Answer |
| --- | --- |
| `GET /v1/status` | The worker status below |
| `PUT /v1/jobs/{key}` | Body `{"kind": "render" \| "export", "spec": {…}}`. 201 and the job status when created. 200 and the existing status for the same client and an equal spec. 409 for another spec or client. 400 for an invalid spec, an engine, format or codec the worker lacks (a render's codec other than `jpeg`), or an invalid key. 413 for a body over 64 MiB. 503 while stopping. |
| `GET /v1/jobs/{key}` | The job status |
| `GET /v1/jobs/{key}/missing` | `{"missing": ["<source key>", …]}`: the sources not uploaded yet, in order of need |
| `POST /v1/jobs/{key}/sources` | A framed body of `Source` records (below). 200 and the job status. Several calls are fine. A source sent twice is stored once. Each record is stored as it is read, so after an error (400: a key the job does not need, an empty picture, an export's picture with audio or audio record with a picture, audio that is not whole float32 sample frames, a malformed or truncated body) the records before it are kept and `missing` shows the rest. The body goes to a file in the scratch directory as it arrives (`HttpBodyFiles`), and the token and the job are checked before it is read. |
| `GET /v1/jobs/{key}/results?from=n` | A framed stream of `Result` records from index `n` (below). Renders only (400 for an export). |
| `GET /v1/jobs/{key}/file` | An export's file (below, "Export files"). 409 until the export is `done`; 400 for a render. |
| `DELETE /v1/jobs/{key}` | Cancels the job: `cancel` to the slot's RIFE helper (which stays), the fake engine or the exporter stops. 200 and the final status. The job is gone (404) and its scratch, with an export's file, is deleted once the engine has stopped. `DELETE /v1/jobs/{key}/file` does the same. |
| `GET /livez` | `ok` |
| `GET /metrics` | Prometheus text: `mxl_replay_worker_jobs_submitted_total{kind}`, `…_jobs_total{kind,result}`, `…_pictures_total{engine}`, `…_frames_total{format}` (exports), `…_bytes_total{direction}`, `…_leases_expired_total`, `…_files_expired_total`, `…_unauthorized_total`, and the gauges `…_queue{kind}`, `…_running{kind}`, `…_slots{kind}`, `…_accepting` |

**Leases.** Every request for a job renews its lease (`WORKER_LEASE_S`). While a results stream for the job is open,
or a source upload's body is being stored, the lease does not run out, and it starts again when that request ends: a
stream may wait up to 30 s for a picture (a queued job), longer than a short lease. The arrival of an upload's body
before its handler runs is not counted; its headers renewed the lease. When the lease runs out, the job is cancelled and removed, and its scratch is deleted. A done
render the replay does not delete goes the same way. **A done export does not:** its file is kept until
`file_expires_ns` (`WORKER_KEEP_FILES_H` after the job ended), so a replay that could not download it (no free space,
a restart) can come back for it. Then the job and the file are deleted. The lease only cancels jobs that are not
done.

**Queue.** A job waits (`waiting`) until every source it needs is there. Then it is `queued`. The worker writes a
render's manifest only then, as the plan allows. Renders and exports have their own slots (`WORKER_MAX_RENDERS`,
`WORKER_MAX_EXPORTS`). Free slots take queued jobs of their kind round-robin per client: the next client after the
one served last, and that client's oldest job.

## Documents

### Worker status

```json
{"protocol":"1.0","version":"1.8.7","gpu":{"name":"NVIDIA RTX A4000","memory_mb":0},"engines":["rife"],
 "formats":["mp4","prores"],"codecs":["jpeg","vmx"],"slots":{"render":1,"export":1},"queue":{"renders":0,"exports":0},
 "running":{"renders":0,"exports":0},"accepting":true,"fake_engine":null}
```

- `protocol`: the major must match the client's.
- `gpu`: the first GPU's model from the NVIDIA driver's `/proc/driver/nvidia/gpus/*/information`, or `null`. The
  worker does not link CUDA, so `memory_mb` is 0 for now.
- `formats`: the export formats it runs (above).
- `codecs`: what it decodes and encodes (`vmx` only on a CPU with AVX2 and BMI2).
- `queue`: jobs `waiting` or `queued`.
- `fake_engine`: `"blend"` when the fake engine stands in for RIFE.

### Render spec

```json
{"engine":"rife","quality":92,"codec":"jpeg","width":1920,"height":1080,"start_index":0,
 "items":[{"index":0,"a":"cam1:1700000000000000000","b":"cam1:1700000000020000000","phase":0.25}, …]}
```

- `items`: the in-betweens, with `index` ascending (`order[i]` in `Engine::runRender`). `a` and `b` are source keys
  of 1–1024 bytes with no control characters. The worker never uses a key as a file name: it stores a source as
  `s-<sha1 of the key>.pic`. `phase` is in (0, 1).
- `start_index`: only items with `index >= start_index` are rendered, and only their sources are needed. This is
  how a render continues on a new worker from the replay's render head.
- `quality` (1–100) and `codec` default to 92 and `jpeg`. The spec's syntax allows `codec` `vmx`, but the worker
  answers 400 for it: the RIFE helper always writes JPEG at `quality`, as it does in the replay, and the replay
  always sends `jpeg`.
- `width` and `height`: 2–16384, the width even.
- Two specs are equal when every field and item is equal. Phases compare as doubles, which is safe because they are
  written in the shortest form that reads back exactly.

### Export spec

```json
{"format":"mp4","width":1920,"height":1080,"fps_num":50,"fps_den":1,"audio_channels":2,"allow_gpu":true,
 "audio":true,"quality":92,"codec":"jpeg",
 "frames":[{"a":"cam1:1700000000000000000"},{"a":"cam1:1700000000000000000","b":"cam1:1700000000020000000","phase":0.5}]}
```

- `format`, `width`, `height`, `fps_num`, `fps_den`, `audio_channels` and `allow_gpu` are
  `ClipExporter::Options`. `allow_gpu` false never uses NVENC (the replay's `REPLAY_PREVIEW_ENCODER=x264`).
- Bounds (400 otherwise): `width` and `height` 2–16384 with an even width; `fps_num / fps_den` 1–1000 frames a
  second with each term 1–1 000 000 (`60000/1001` is fine); `audio_channels` 1–16 (the replay's
  `REPLAY_AUDIO_CHANNELS`, default 2); `quality` 1–100.
- `frames`: the output frames in order. `a` alone is that stored picture as it is. With `b` and `phase` (both or
  neither, phase in [0, 1]) the worker applies `blendPick(phase)` (`media/picture.hpp`), the rule of
  `Engine::runExport`: phase ≤ 0.02 is A, phase ≥ 0.98 is B, anything between is A and B blended at the phase. A blend
  runs on the GPU (nvJPEG) when the worker has one and `codec` is `jpeg`, else on the CPU; it is coded with `codec` at
  `quality` before the exporter takes it, as a local export does. If neither can blend the pair, the frame is A. The
  replay decides which stored frames are A and B; it sends a frame without `b` where a local export would not blend.
- `quality` (1–100) and `codec` (`jpeg` or `vmx`) are optional (92, `jpeg`): the replay sends its
  `REPLAY_JPEG_QUALITY` and `REPLAY_CODEC`. With `vmx` the worker uses the default VMX settings.
- `audio`: true when the frames carry audio (`audio/<n>` records, below). False: every frame is silence.
- Source keys follow the render's rules, and a picture key may not start with `audio/`.

**Sources of an export.** `neededSources()` lists them in upload order, which is also what `missing` lists:

- each picture key once, at its first use, as a `Source` record keyed by the source key, with the stored picture
  (JPEG or VMX) and **no audio**;
- with `audio`, frame n's audio right after frame n's pictures, as a `Source` record keyed `audio/<n>`
  (`exportAudioKey(n)`, decimal without leading zeros) with **no picture** and the samples as interleaved float32,
  `audio_channels` per sample frame (what `ClipExporter::frame` takes; the replay sends `fitStoredAudio` of the
  stored frame). An empty audio record is silence for that frame. Silence is `round(48000 × fps_den / fps_num)`
  sample frames (`ExportSpec::samplesPerFrame()`).

Audio is per output frame and not on the picture records because a picture is uploaded once however many output
frames use it (slow motion). `protocol.hpp` has the pieces a client needs:

```cpp
std::vector<std::string> ExportSpec::neededSources() const;   // the upload order
std::size_t ExportSpec::samplesPerFrame() const;
std::string exportAudioKey(std::size_t frame);                 // "audio/<n>"
std::optional<std::size_t> exportAudioFrame(std::string_view key); // the frame of an audio key, else nullopt
void appendExportPictureRecord(std::string& out, std::string_view sourceKey, std::vector<std::uint8_t> const& picture);
void appendExportAudioRecord(std::string& out, std::size_t frame, std::vector<float> const& samples);
```

A client walks `missing` (or `neededSources()`): for a key with `exportAudioFrame(key)`, it appends that frame's
audio, else the stored picture of that key.

### Job status

```json
{"key":"<node>.<boot nonce>.render-12","kind":"render","state":"running","phase":"rendering","progress":0.25,
 "have_sources":3,"sources_total":3,"results_ready":2,"results_total":8,"start_index":0,"next_index":2,
 "error":null,"lease_expires_ns":1764000000123456789,"file_bytes":0,"file_sha256":null,"encoder":null,
 "file_expires_ns":0}
```

- `state`:
  - `waiting`: sources missing.
  - `queued`: every source is there, waiting for a slot.
  - `running`.
  - `done`, `failed` (with `error`), `cancelled`. A job whose engine throws (an allocation that fails, an encoder
    error) is `failed` with the exception's message; the worker goes on.
- `phase`: `sources`, `queued`, `rendering` or `done`.
- `results_ready` and `results_total` count the items rendered, from `start_index`. `progress` is their ratio.
  For an export they count the frames encoded and the frames, `phase` is `encoding` while it runs, `start_index`
  is 0 and `next_index` -1.
- `next_index`: the index of the first result not ready yet, or -1 when all are ready.
- `lease_expires_ns`: Unix time.
- Exports also have (always present; 0 or `null` before):
  - `encoder`: `x264`, `nvenc` or `prores`, once the export runs (for the sidecar).
  - `file_bytes`, `file_sha256` (base64, as in `Digest`) and `file_expires_ns` (Unix time): set when the export
    is `done`, before the download, so the replay can check its free space first.

## Frame records (`application/x-replay-frames`)

A body is a sequence of records. All integers are little endian:

```
u32 kind | u32 key length | key | u64 picture bytes | picture | u32 audio bytes | audio
```

| Kind | Direction | Key | Content |
| --- | --- | --- | --- |
| 1 `Source` | replay → worker | the source key, or `audio/<n>` for an export | the stored picture (JPEG or VMX) and no audio; or, for `audio/<n>`, no picture and frame n's audio (may be empty) |
| 2 `Result` | worker → replay | the item's `index` in decimal | the rendered picture |
| 3 `End` | worker → replay, last | the job's final state: `done`, `failed` or `cancelled` | nothing |

Audio is interleaved float32 (`audioToBytes`, `audioFromBytes`). `FrameRecordDecoder` takes the bytes in pieces of
any size and returns each record when it is complete. It fails on an unknown kind or a field over its limit (key
1 KiB, picture 256 MiB, audio 64 MiB). It does not reserve a field's length from its header: the buffers grow as the
bytes arrive, so a header alone allocates nothing. `atBoundary()` tells whether a body ended between records.

## Results streaming

`GET /v1/jobs/{key}/results?from=n` is a true stream. The HTTP server gained `HttpResponse::stream`: the handler
returns a producer that runs on a thread of its own, and the server sends what it writes with
`Transfer-Encoding: chunked`. Each result is one chunk with one record.

1. The stream starts at the first item with `index >= n`. A `from` below `start_index` starts at `start_index`.
2. Every result already rendered is sent at once. After that, each result is sent as soon as the engine finishes
   it. For RIFE, that is the helper's `progress <done> <total>` line.
3. When the job ends, the stream sends the results that are still ready, then an `End` record with the state, and
   closes. A deleted or expired job ends with `End cancelled`. A failed job ends with `End failed` after the
   pictures that were finished.
4. With no new picture for 30 s (or when the worker stops), the stream closes **without** an `End` record. The client
   asks again with `from` = the next index it needs, or checks `GET /v1/jobs/{key}`.

A client therefore reads records until the connection closes:

- after `End done`, every result has arrived;
- after `End failed` or `End cancelled`, the job is over;
- with no `End` record, it reconnects.

## Export files

`GET /v1/jobs/{key}/file` once the job status says `done`:

```
HTTP/1.1 200 OK
Content-Type: video/mp4                 (video/quicktime for prores)
Content-Length: 123456789
Accept-Ranges: bytes
Digest: sha-256=47DEQpj8HBSa+/TImW+5JCeuQeRkm5NMpJWZG3hSuFU=
```

- The body streams from disk on a thread of its own.
- `Range: bytes=a-b`, `bytes=a-` or `bytes=-n` (one range) answers `206 Partial Content` with
  `Content-Range: bytes a-b/size` and only those bytes. The `Digest` is always the whole file's, so a client that
  resumes checks it after the last range. A range that starts past the end answers `416` with
  `Content-Range: bytes */size`. Several ranges or a header it does not understand get the whole file (200).
- The file never changes once it is there, so a resumed download needs no `If-Range`.
- Before it is `done`: 409. After `DELETE` or `file_expires_ns`: 404.
- The worker writes `<scratch>/jobs/<key>~<n>/<key>.<mp4|mov>` (as `.part` until `finish()`), computes its SHA-256
  and deletes the job's sources before the job turns `done`. `<n>` is the job's serial on this worker, so a job
  removed earlier with the same key, whose scratch is deleted later, never shares the directory.
- The replay downloads to `<storage>/exports/<id>.<ext>.part`. On a 206 it checks that `Content-Range` starts at the
  part's size; otherwise it drops the part and fetches the file from byte 0. It removes every `.part` there at start
  (exports are not resumed across a restart).

## Not built yet

- **Writing the manifest while sources arrive.** The worker waits for every source, which the plan allows.
- **The GPU's memory** in the status.
- **The content-hash cache** (phase 4): an export uploads every picture again.
- **A replay restart in the middle of a remote job.** The replay's jobs are in memory: the job is lost, the worker
  cancels it when its lease runs out, or keeps a done export's file until `file_expires_ns`, and nobody fetches it.
- **The stack and UI** (phase 3): the "Where" choice, the badges and the worker health strip.

The replay's side is built for both kinds (IMPLEMENTATION_PLAN.md deviations 68 and 70): `src/ops/httpclient`,
`src/ops/workerclient` (with `file`: Range and Digest), `src/app/workers`, `src/app/remoterender` and
`src/app/remoteexport`. `Engine::runExport` uses the shared `blendPick`/`blendPictures422`.
