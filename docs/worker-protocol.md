# Worker protocol v1 (as implemented)

`mxl-replay-worker` runs RIFE clip renders for one or more replays. The design and its reasons are in
`docs/plans/remote-workers.md`. This page describes what the worker answers today: phase 1, renders only. The code
is `src/worker/protocol.{hpp,cpp}` (shared with the replay's client) and `src/worker/worker.{hpp,cpp}`.

## Running it

The worker is in the replay image: `mxl-replay-worker`. It links the picture codecs, the HTTP server and the
metrics (`replay-media`), with no engine, MXL or NMOS.

| Setting | Default | Meaning |
| --- | --- | --- |
| `WORKER_PORT` | 8160 | HTTP port |
| `WORKER_TOKENS` | (required) | `name:token,…`, one bearer token per replay. The name appears in logs; the token never does. |
| `WORKER_SCRATCH_DIR` | `/data/worker` | Sources, results, upload bodies. **Wiped at start.** Must be absolute and not `/`. |
| `WORKER_MAX_RENDERS` | 1 | Renders at once (1–16) |
| `WORKER_MAX_EXPORTS` | 1 | Read and reported only; exports are not run yet |
| `WORKER_LEASE_S` | 60 | A job with no request for this long is cancelled and its scratch deleted (5–86400) |
| `WORKER_KEEP_FILES_H` | 24 | Read only; for export files (phase 2) |
| `REPLAY_RIFE_MODEL` | `/usr/local/share/mxl-replay/rife.onnx` | As in the replay. The helper is `/usr/local/bin/mxl-replay-rife`. |
| `WORKER_FAKE_ENGINE` | empty | `blend`: no helper. A CPU blend of A and B at the phase stands in for RIFE, so CI and GPU-less hosts can run it. |
| `WORKER_FAKE_DELAY_MS` | 0 | With the fake engine, a pause after each picture (tests) |
| `LOG_LEVEL`, `LOG_FORMAT` | `info`, `json` | As in the replay |

An invalid setting exits 78. A scratch directory or a port that cannot be used exits 75. SIGTERM exits 143.

The worker offers the engine `rife` when the helper and the model exist, or when the fake engine is on. Without
either it offers no engine and `accepting` is false.

## Authentication

Every `/v1/…` request carries `Authorization: Bearer <token>`. A missing or unknown token answers 401 (with
`WWW-Authenticate: Bearer`) and counts `mxl_replay_worker_unauthorized_total`. Tokens are compared in full, in
constant time. A job belongs to the client that created it: another client gets 404 for it, and 409 if it tries
to create the same key. `/livez` and `/metrics` need no token.

## Endpoints

Errors are `{"error": "…"}`.

| Method and path | Answer |
| --- | --- |
| `GET /v1/status` | The worker status below |
| `PUT /v1/jobs/{key}` | Body `{"kind": "render" \| "export", "spec": {…}}`. 201 and the job status when created. 200 and the existing status for the same client and an equal spec. 409 for another spec or client. 400 for an invalid spec, an engine or codec the worker lacks, or an invalid key. 501 for a valid export (phase 2). 503 while stopping. |
| `GET /v1/jobs/{key}` | The job status |
| `GET /v1/jobs/{key}/missing` | `{"missing": ["<source key>", …]}`: the sources not uploaded yet, in order of need |
| `POST /v1/jobs/{key}/sources` | A framed body of `Source` records (below). 200 and the job status. Several calls are fine. A source sent twice is stored once. Each record is stored as it is read, so after an error (400: a key the job does not need, an empty picture, a malformed or truncated body) the records before it are kept and `missing` shows the rest. The body goes to a file in the scratch directory as it arrives (`HttpBodyFiles`), and the token and the job are checked before it is read. |
| `GET /v1/jobs/{key}/results?from=n` | A framed stream of `Result` records from index `n` (below) |
| `GET /v1/jobs/{key}/file` | 501 (phase 2) |
| `DELETE /v1/jobs/{key}` | Cancels the job: SIGTERM to the helper, or the fake engine stops. 200 and the final status. The job is gone (404) and its scratch is deleted once the engine has stopped. |
| `GET /livez` | `ok` |
| `GET /metrics` | Prometheus text: `mxl_replay_worker_jobs_submitted_total{kind}`, `…_jobs_total{kind,result}`, `…_pictures_total{engine}`, `…_bytes_total{direction}`, `…_leases_expired_total`, `…_unauthorized_total`, and the gauges `…_queue{kind}`, `…_running{kind}`, `…_slots{kind}`, `…_accepting` |

**Leases.** Every request for a job renews its lease (`WORKER_LEASE_S`). A results stream renews it with every
picture it sends. When the lease runs out, the job is cancelled and removed, and its scratch is deleted. A done job
the replay does not delete goes the same way.

**Queue.** A render waits (`waiting`) until every source it needs is there. Then it is `queued`. The worker writes the
manifest only then, as the plan allows. Free slots take queued jobs round-robin per client: the next client after
the one served last, and that client's oldest job.

## Documents

### Worker status

```json
{"protocol":"1.0","version":"1.8.7","gpu":{"name":"NVIDIA RTX A4000","memory_mb":0},"engines":["rife"],
 "formats":[],"codecs":["jpeg","vmx"],"slots":{"render":1,"export":1},"queue":{"renders":0,"exports":0},
 "running":{"renders":0,"exports":0},"accepting":true,"fake_engine":null}
```

- `protocol`: the major must match the client's.
- `gpu`: the first GPU's model from the NVIDIA driver's `/proc/driver/nvidia/gpus/*/information`, or `null`. The
  worker does not link CUDA, so `memory_mb` is 0 for now.
- `formats`: the export formats it runs. Empty until phase 2.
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
- `quality` (1–100) and `codec` (`jpeg` or `vmx`) default to 92 and `jpeg`. The RIFE helper always writes JPEG at
  `quality`, as it does in the replay. The fake engine honours `codec`.
- Two specs are equal when every field and item is equal. Phases compare as doubles, which is safe because they are
  written in the shortest form that reads back exactly.

### Export spec (validated only)

```json
{"format":"mp4","width":1920,"height":1080,"fps_num":50,"fps_den":1,"audio_channels":2,"allow_gpu":true,
 "audio":false,"frames":[{"a":"k1"},{"a":"k1","b":"k2","phase":0.5}]}
```

- `b` and `phase` go together, and the phase is in [0, 1].
- With `audio`, frame n's audio is meant to travel as a source record keyed `audio/<n>`. This is the phase-2 draft
  in `ExportSpec::neededSources`.

### Job status

```json
{"key":"<node>.render-12","kind":"render","state":"running","phase":"rendering","progress":0.25,
 "have_sources":3,"sources_total":3,"results_ready":2,"results_total":8,"start_index":0,"next_index":2,
 "error":null,"lease_expires_ns":1764000000123456789}
```

- `state`:
  - `waiting`: sources missing.
  - `queued`: every source is there, waiting for a slot.
  - `running`.
  - `done`, `failed` (with `error`), `cancelled`.
- `phase`: `sources`, `queued`, `rendering` or `done`.
- `results_ready` and `results_total` count the items rendered, from `start_index`. `progress` is their ratio.
- `next_index`: the index of the first result not ready yet, or -1 when all are ready.
- `lease_expires_ns`: Unix time.

## Frame records (`application/x-replay-frames`)

A body is a sequence of records. All integers are little endian:

```
u32 kind | u32 key length | key | u64 picture bytes | picture | u32 audio bytes | audio
```

| Kind | Direction | Key | Content |
| --- | --- | --- | --- |
| 1 `Source` | replay → worker | the source key | the stored picture (JPEG or VMX); audio empty for renders |
| 2 `Result` | worker → replay | the item's `index` in decimal | the rendered picture |
| 3 `End` | worker → replay, last | the job's final state: `done`, `failed` or `cancelled` | nothing |

Audio is interleaved float32 (`audioToBytes`, `audioFromBytes`). `FrameRecordDecoder` takes the bytes in pieces of
any size and returns each record when it is complete. It fails on an unknown kind or a field over its limit (key
1 KiB, picture 256 MiB, audio 64 MiB). `atBoundary()` tells whether a body ended between records.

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

## Not built yet

- **Export jobs (phase 2).** The spec is parsed and validated, and a valid export answers 501. Not built: running
  `ClipExporter`, the source audio, the file, `Range`, SHA-256 `Digest` and `WORKER_KEEP_FILES_H`. The status
  offers no formats.
- **Writing the manifest while sources arrive.** The worker waits for every source, which the plan allows.
- **The GPU's memory** in the status.
- **The replay side** is built (IMPLEMENTATION_PLAN.md deviation 68): `src/ops/httpclient`, `src/ops/workerclient`, `src/app/workers` and `src/app/remoterender`, for renders. Remote exports are not.
