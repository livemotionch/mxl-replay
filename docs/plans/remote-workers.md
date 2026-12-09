# Render and export workers (plan)

> Written before 1.8.7-lm.16: the `/api/v1` paths, the events WebSocket and the built-in web UI described here were removed then (SPECIFICATION.md §14.11). The replay is operated through the Livemotion stack with instance sync and the commands of `/api/v2` (§14.8, §14.9).

Status: agreed design (decisions in §11). Phases 0–2 are built in mxl-replay: phase 0 (IMPLEMENTATION_PLAN.md deviation 66; §9.3 measured in docs/benchmarks); phase 1, remote RIFE renders, on the worker (`mxl-replay-worker`, `src/worker/`, deviation 67; the wire protocol as implemented is in `docs/worker-protocol.md`) and on the replay (`WorkerClient`, `REPLAY_WORKERS`, `GET /api/v1/workers`; deviation 68); phase 2, remote exports, on the worker (deviation 69) and on the replay (`runRemoteExport`, the download with Range and SHA-256 into the archive, `worker` in the sidecar; deviation 70). The stack and UI (phase 3, `lm-mxl-stack` and `ui-services/replay`) are pending, as is phase 4. Branch `t3/remote-render-export-workers`, on top of `t3/slowmo-nvof-rife`; `t3/slowmo-nvof-rife`'s faster RIFE helper (`--serve` pipeline, TensorRT) is merged in, and the replay and the worker both keep it running (deviation 72).

RIFE clip renders and archive exports run in a **worker**: a separate process (its own container) on another
host or on another GPU of the same host. The replay keeps the library, the catalog, the archive and the
operator's API. It hands the work to the worker, sends it the pictures, and stores the results itself. Without a
configured worker, the replay works as it does today: renders and exports run inside it.

## 1. Why

Measured on the Paperspace test server (RTX A4000, 8 vCPU):

| Work | Rate |
| --- | --- |
| RIFE render, 1080p | 7–9 output pictures/s |
| Export MP4 (nvJPEG → NVENC) | 96–179 frames/s |
| Export ProRes 422 HQ (CPU) | 60 frames/s |

Both kinds of job share the GPU and the CPU with the live work: camera ingest (nvJPEG), live interpolation,
the multiview preview (NVENC), and on that box the playout player (NVDEC). Separate processes time-slice the GPU
with no priority between them, so the replay's `GpuPriority::Playout` streams do not help against the RIFE
child. A concurrent export already costs a render about 20 %. On the dev VM, CPU starvation caused visible
stutter in playout and in the preview. A production must be able to move this work to a machine where it cannot
hurt the outputs.

## 2. Decisions in short

1. **One worker program, `mxl-replay-worker`, in the replay image.** It uses the same code as the replay
   (picture codecs, `mxl-replay-rife`, `ClipExporter`, the GPU blend), but has no MXL, no NMOS and no ring.
   Since the version is the same, the worker produces the same pictures as the replay.
2. **The replay starts every connection.** It submits the job, uploads the source pictures, pulls the results
   and downloads the finished file. The worker never connects to the replay, so it needs no route back, no
   credentials for the replay, and it works when the replay is behind NAT (on-site replay, worker in the cloud).
3. **The replay stays the only store.** Rendered pictures go into the replay's library in order, as today, so
   "plays while rendering" works unchanged. Exported files are copied into the replay's archive
   (`<storage>/exports`) and deleted on the worker. Nothing goes to the external file archive.
4. **Configured by URL, not discovered.** `REPLAY_WORKERS` lists the workers. NMOS describes media nodes and
   flows, not a job service. mDNS does not cross subnets or reach a cloud. The stack fills the URL in when the
   worker is an instance on the same host.
5. **Local is the fallback, and a production can turn it off.** `REPLAY_LOCAL_JOBS=fallback` (the default)
   runs a job locally when no worker can take it. `never` keeps it queued instead, so the outputs are protected.
6. **The minimal first step is RIFE renders only.** Only the in-betweens travel: sources up, results down.
   Exports come in step 2.

## 3. Topology

```
 replay host                                         worker host (or GPU 1 of the same host)
┌──────────────────────────────────────┐            ┌────────────────────────────────────┐
│ mxl-replay                           │            │ mxl-replay-worker                  │
│  library ring (NVMe)  catalog        │  HTTP(S)   │  scratch (sources, results, files) │
│  render/export queue ── WorkerClient ├──────────► │  job queue ─► mxl-replay-rife      │
│  archive <storage>/exports           │  bearer    │           └─► ClipExporter         │
│  /api/v1/renders, /exports, /workers │  token     │  /v1/status /v1/jobs/...           │
└──────────────────────────────────────┘            └────────────────────────────────────┘
        ▲ only the replay opens connections; the worker only answers
```

- **Where it runs:**
  - **Another host.** The worker host runs its own stack with a `replay-worker` instance; several hosts per
    installation are out of scope for the stack. The replay gets the URL and a token.
  - **The same host on a second GPU.** A `replay-worker` instance pinned to GPU 1 (the orchestrator already
    pins GPUs per instance). The replay reaches it at `http://127.0.0.1:<port>`.
  - **The same host on the same GPU.** No GPU isolation, but the worker's container gets its own CPU limits
    (§9). This is still worth doing on an 8-vCPU box.
- **Cardinality:**
  - A worker serves several replays. Each replay has its own token (`WORKER_TOKENS=name:token,…`); the worker
    takes queued jobs round-robin per client, so one replay cannot starve another.
  - A replay can use several workers. `REPLAY_WORKERS=name=url,…`. For each job it asks every healthy worker
    for `/v1/status` and picks the one that supports the job (engine, format, protocol) with the shortest
    estimated wait. Several workers are useful only in phase 4 (§10), because the library takes one
    appending render at a time (§5.4).
- **Choice per job:** `POST /clips/{id}/render` and `POST /clips/{id}/exports` take an optional
  `"where": "auto" | "local" | "<worker name>"`. The default is `auto`: a healthy worker when one is configured,
  otherwise local (subject to `REPLAY_LOCAL_JOBS`).
- **Health:** the replay polls `/v1/status` every 5 s. The states are `ok`, `busy` (no free slot),
  `unreachable` (3 failed polls), `unauthorized` (401) and `incompatible` (protocol major or codec mismatch).
  `GET /api/v1/workers`, the status `workers` array and metrics show the state (§8).
- **Fallback when the worker goes away:**
  - Before the job starts: pick another worker, otherwise run locally (`fallback`) or keep it queued (`never`).
  - During a render: the replay retries for 30 s (§6.3). After that the render **continues from the render
    head** on another worker or locally. The pictures already in the library stay, and the manifest restarts at
    `pushed`. With `never` and no other worker, the render fails and the clip is removed, as for a failed
    render today.
  - During an export: the same, but the export starts again, because a partial MP4 or MOV cannot be continued.

## 4. Moving pictures

### 4.1 Sizes and bandwidth

At 1080p50 with JPEG q92, a picture is about **390 KB** (70 GB per camera and hour, the catalog's storage
figure). VMX sizes still need to be measured in phase 1. 2160p is about 4×.

| Job | Up (replay → worker) | Down (worker → replay) | On 1 GbE (~110 MB/s) |
| --- | --- | --- | --- |
| RIFE render, 8 pictures/s at 50 % | sources ≈ speed × output: ~4/s ≈ 1.6 MB/s | in-betweens only: ≤ 8/s ≈ 3 MB/s | ~5 % of the link; not a limit |
| Same, 2160p | ~6 MB/s | ~12 MB/s | ~15 % |
| Export MP4, 179 fps | 179 × 390 KB ≈ 70 MB/s | the file, ~1–2 MB/s | 65 %: about the worker's encode rate, so the link limits at ~280 fps |
| Export ProRes HQ, 60 fps | ≈ 23 MB/s | the file, ~55 MB/s (HQ 1080p50 ≈ 367 Mbit/s of picture) | ~70 %, spread over encode + download |

- **RIFE is not limited by bandwidth.** A 10 s clip at 25 % needs about 125 source pictures (~50 MB). That
  takes 0.5 s on 1 GbE, 0.05 s on 10 GbE and 4 s on a 100 Mbit/s uplink to a cloud worker. The render itself
  takes about 2.5 minutes.
- **On a link shared with other traffic, exports can fill 1 GbE.** On a 1 GbE link that also carries the
  WebRTC previews or the stack's UI, `REPLAY_WORKER_MAX_MBPS` (default 0, no cap; 400 recommended on 1 GbE)
  caps the replay's uploads. 10 GbE needs no cap.
- **Reads on the replay's NVMe are the same as for a local export today**: the same frames are read from the
  ring. Sending them costs little CPU on the replay (no decode). That is the point: the replay keeps the
  cheap I/O and the worker does the GPU and CPU work.

### 4.2 Options considered

| Option | For | Against |
| --- | --- | --- |
| **Replay uploads sources and pulls results (chosen)** | One direction of connection (NAT, firewall); the replay controls order, rate and retries; the library stays private | The replay needs an HTTP client |
| Worker pulls sources from a new replay frame API and pushes results back | The worker paces itself | Connections in both directions; the worker needs credentials for the replay; a new public API onto the ring |
| Shared storage (NFS) on the ring | No copy | Network storage stalls the recorder (spec §4.3, docs/replay.md §7); does not work across sites; locking on an append-only ring |

### 4.3 What travels

- **Render:** the replay plans the picks as it does today (`runRender`: A, B and phase per output picture).
  Stored pictures (phase 0) **never travel**: the replay pushes them from its own ring, as `pushReady` does
  today. Only the sources of the in-betweens go up, and only the in-betweens come back.
- **Export:** the replay sends, in output order, the picture(s) of each output frame (A, plus B and a phase
  when blended at a speed) and that frame's audio (or nothing, and the worker writes silence). The worker
  blends (GPU, or CPU without one), encodes and muxes. The replay already does this sequencing in `runExport`;
  only the "encode" end moves.
- **Exports read the clip from the replay, not from a copy on the worker.** The replay is the single source of
  truth: a clip can be trimmed, and the ring changes. As an optimisation (phase 4), the worker keeps an LRU
  cache of pictures keyed by **content hash**. Before uploading, the replay sends the hashes and uploads only
  the missing pictures. Then a rendered clip that is exported right after its render does not travel twice,
  and a retried render does not upload its sources again. The key must be a content hash, not camera + TAI:
  the library reuses a TAI after `discardFrom` (a failed render's range is taken again by the next render).

### 4.4 Order and the render head

- Results come back in output order, as a framed stream (§6.2). The replay appends each one with `push()`
  under `uploadMutex_`, exactly as now. The render link's `headNs` moves forward per picture, so playout shows
  the rendered picture up to the head and the blended source beyond it. Nothing changes in playout.
- The RIFE helper already finishes the in-betweens in manifest order (`progress n total`). The worker streams
  in-between `n` as soon as it is written. The replay interleaves the stored pictures between them (the same
  `order[]` table as `pushReady`).
- **Latency:** each in-between reaches the library one round-trip after it is rendered (< 5 ms on a LAN,
  ~30–80 ms to a cloud worker). This is far below the render's 110–140 ms per picture, so the head moves as it
  does locally.

## 5. Job model on the replay

### 5.1 One queue, two executors

`RenderJob` and `ExportJob` stay as they are. They get the fields `where` (`local`, a worker name, or empty
while queued), `worker_job` (the worker's key) and `phase` (`queued`, `sending`, `rendering` or `encoding`,
`fetching`, `done`). `runRender` and `runExport` are split at the point where the work starts:

- `LocalRenderer`: today's fork of `mxl-replay-rife`, or the DIS/NVOF loop.
- `RemoteRenderer`: `WorkerClient` submits the job, uploads, and streams the results.

Both call the same `push()`, `fail()` and progress code. The picking, the result clip, the render link, the
tags and `time_scale` stay in the replay.

### 5.2 Engines

Phase 1 sends only `rife` renders to workers. That is the default engine and the expensive one. DIS and NVOF
renders use the replay's in-process flow code, and they are fast. Phase 4 can move them as well, since the
worker links the same `replay-core` and the code is the same.

### 5.3 Restarts

- **The worker restarts mid-job.** Its jobs are gone (scratch is wiped at start). The replay sees a 404 for
  the job key and submits it again with the same key and `start_index = pushed`. It uploads only what that
  remainder needs. The pictures already pushed stay. Retries: 3, with backoff 1 s, 4 s, 15 s. Then the
  fallback of §3.
- **The replay restarts mid-job.** Jobs live in memory today, so the render is lost. The worker drops it when
  its **lease** expires: each request from the replay renews the lease, and no contact for `WORKER_LEASE_S`
  (60 s) cancels the job and deletes its scratch.
  - Today's gap must be fixed in any case, for local renders too. A result clip whose render did not finish
    (its open-ended protection `origin..∞`) stays in the catalog half-rendered after a restart. On start the
    replay removes render clips that have no finished marker. The marker is a `render_state` field in the
    catalog row, set to `done` by the last step of `runRender`.
  - Phase 4 can persist the queue in `REPLAY_STATE_DIR/jobs.json` and pick remote jobs up again within the
    lease. That only pays off for long renders.
- **A finished export file the replay has not fetched yet** stays on the worker for `WORKER_KEEP_FILES_H`
  (default 24 h). The download supports `Range`, so a fetch interrupted by a replay restart resumes. The
  worker deletes the file only after the replay's `DELETE` confirms it checked the size and SHA-256 (§6.2).

### 5.4 The library takes one appending render at a time

The library is append-only. A render holds `uploadMutex_` from creating its clip to its last picture, and
uploads wait meanwhile. That is true today and stays true. With one worker it changes nothing. With several
workers (phase 4), a second render can run on another worker but cannot append yet: its clip exists with a
render link and no pictures (`any = false`, so playout shows the blended source throughout), its results
buffer in the replay's `render-tmp`, and it gets an origin and appends when it takes the library's tail.

## 6. Worker protocol (v1)

HTTP/1.1, JSON for control, a framed binary body for pictures. Every request carries
`Authorization: Bearer <token>`.

### 6.1 Endpoints

| Method and path | What it does |
| --- | --- |
| `GET /v1/status` | `{protocol: "1.0", version, gpu: {name, memory_mb}, engines: ["rife"], formats: ["mp4","prores"], codecs: ["jpeg","vmx"], slots: {render: 1, export: 1}, queue: {renders, exports}, accepting}`. Also the health check. |
| `PUT /v1/jobs/{key}` | Creates the job (idempotent). Body: `{kind: "render" \| "export", spec}`. The same key with the same spec answers 200 and the existing job; a different spec answers 409. |
| `GET /v1/jobs/{key}` | `{state, phase, progress, have_sources, results_ready, error, lease_expires_ns}` |
| `GET /v1/jobs/{key}/missing` | The source keys the worker does not have yet (resume after a broken upload) |
| `POST /v1/jobs/{key}/sources` | Framed upload of source pictures (and audio for exports), in the order of need. Several calls are fine. |
| `GET /v1/jobs/{key}/results?from=n` | A framed stream of result pictures `n…` as they are ready. It stays open until the job ends or 30 s pass without a picture, then the replay asks again. |
| `GET /v1/jobs/{key}/file` | The finished export file (`Range` supported), with `Digest: sha-256=…` |
| `DELETE /v1/jobs/{key}` | Cancels the job (SIGTERM to the helper) and deletes its scratch and file |

- **The job key** is `<replay node id>.<job id>`, for example `3f2a….render-12`. The node id is the replay's
  NMOS-seeded UUID, which is stable across restarts. The key is the idempotency key. *As built* (IMPLEMENTATION_PLAN.md
  deviation 71) the key also carries a nonce of the replay's run, `<node id>.<boot nonce>.<job id>`: job ids start
  again after a restart, and a worker still holding the old run's `render-1` answered the new one 409.
- **Render spec:** `{engine, quality, codec, width, height, items: [{index, a, b, phase}], start_index}`. `a`
  and `b` are source keys and `index` is the in-between's place (`order[i]`).
- **Export spec:** `{format, width, height, fps_num, fps_den, audio_channels, allow_gpu, frames: [{a, b?,
  phase?}], audio: true|false}`. The `ClipExporter::Options` become JSON.
- **Frame records** (`application/x-replay-frames`) are a sequence of
  `u32 kind | u32 key length | key | u64 picture bytes | picture | u32 audio bytes | audio` (little endian).
  Audio is interleaved float32, as `ClipExporter::frame` takes it.

### 6.2 Flow of a remote render

1. The replay plans the picks, creates the result clip and its render link, and pushes the leading stored
   pictures. All of this happens today too.
2. `PUT /v1/jobs/{key}` with the in-between items.
3. `POST /v1/jobs/{key}/sources` with the sources, in manifest order. The worker starts the helper as soon
   as the first item's A and B are there. The helper reads the manifest in order, so the worker writes the
   manifest lines as their sources arrive, or holds the helper until all sources are in (simpler; the upload
   takes under 1 s).
4. `GET /v1/jobs/{key}/results?from=0`: for each in-between, `pushReady(done)` as today.
5. When the last picture is in: protect `inNs..outNs`, drop the render link, set `render_state=done`, and
   `DELETE /v1/jobs/{key}`.
6. Cancel (`DELETE /api/v1/renders/{id}`): `DELETE /v1/jobs/{key}`, then the `fail()` path as today.

### 6.3 Errors and retries

- **A network error, 502, 503 or a timeout** is retried within 30 s (the backoff above), then handled by the
  fallback of §3.
- **401 or 409** is a configuration error and is not retried: the job fails and the message names the worker.
- **The worker answers `failed`** (the helper's exit status, a broken source): the render fails and is not
  retried elsewhere. The same input would fail again.
- **The worker refuses** (`accepting: false`, a full disk): the job goes back to the queue for another worker,
  or is handled by the fallback.

### 6.4 Authentication and transport

- **Tokens:** a bearer token per replay. Worker: `WORKER_TOKENS=<client name>:<token>,…`. Replay:
  `REPLAY_WORKER_TOKEN`, or per worker `REPLAY_WORKERS=name=url#token-name` if needed later. The worker logs
  the client name, never the token.
- **The token is the replay's first secret setting.** Spec §8.5 says there are none. This is a deviation to
  record: the token is write-only, left out of `GET /api/v1/config/export`, and marked `x-secret` in the
  catalog (like `FLOWXER_API_TOKEN`).
- **On a LAN or the same host:** plain HTTP to the worker's port. The worker host's firewall opens that port
  only to the replay hosts (catalog `firewall`).
- **Across sites (not planned for now, §11):** HTTPS through the worker host's stack entry point at `https://<host>/svc/<worker>/v1/…`.
  The entry point needs a small addition: an instance route that also accepts the function's own bearer
  token (the descriptor already has `api.bearer_setting`) without a user session, for that route only.
  Until then, use a VPN or WireGuard tunnel.
- **HTTP client:** cpprestsdk's `http_client` is already linked through nmos-cpp and does TLS and streamed
  bodies. Use it rather than adding libcurl, unless streaming the results proves awkward with it.

## 7. Exported files

- The worker writes `<scratch>/<key>.<ext>.part`. At `finish()` it renames the file. The replay downloads it to
  `<storage>/exports/<id>.<ext>.part`, checks the size and SHA-256, renames it, writes the sidecar as it does
  today (plus `"worker": "<name>"`), then sends `DELETE` to the worker.
- **The archive stays only on the replay's server**, as asked. There is no proxying to files left on the
  worker. Proxying would make the download depend on the worker being up, and would split the archive over
  machines.
- **Before downloading, the replay checks free space** with the same reasoning as `admitUpload`: the file must
  not take the disk the recording needs. The worker reports the file size first. If it does not fit, the
  export fails with the reason, and the worker keeps the file until `WORKER_KEEP_FILES_H`.
- **`GET /exports`, the download and `DELETE`** behave as today. While the job is remote, an export shows
  `phase` (`sending`, `encoding`, `fetching`) and `where`.

## 8. Stack integration (`livemotionch/lm-mxl-stack`)

- **Catalog `catalog/replay-worker.yaml`:**
  - The same image and version as the replay, and `container.command: ["mxl-replay-worker"]`.
  - `hardware.gpu: required` and `gpu_capabilities: compute,video,utility` (NVENC for MP4).
  - `nvme: false`, with a `scratch` volume. A render's scratch is about 100 MB; an export's file up to a few GB
    until it is fetched.
  - Ports: `WORKER_PORT` (default 8160), and the firewall rule for it.
  - Settings: `WORKER_TOKENS` (x-secret), `WORKER_MAX_RENDERS` (1), `WORKER_MAX_EXPORTS` (1),
    `WORKER_LEASE_S` (60), `WORKER_KEEP_FILES_H` (24), `WORKER_CPUS` (CPU limit of the container, §9).
  - `api.health: /v1/status` and `metrics: /metrics`.
- **Replay catalog settings:** `REPLAY_WORKERS` (string, advanced), `REPLAY_WORKER_TOKEN` (x-secret),
  `REPLAY_LOCAL_JOBS` (`fallback` or `never`) and `REPLAY_WORKER_MAX_MBPS`.
  - **Same host:** a new setting kind `x-instance-of: replay-worker`. It shows a picker of the host's worker
    instances and fills in the URL and a generated token on both sides, so nobody types tokens for the
    common case.
- **Review:** a replay with a worker on the same GPU gets a warning ("renders share the GPU with the
  outputs"). A worker on another GPU, or on another host, is the recommended setup when a replay renders
  during a show.
- **UI (`ui-services/replay`):**
  - Render and export dialogs: a "Where" choice (Auto, This server, or each worker), hidden when no worker is
    configured.
  - Render queue and archive: a badge with the worker's name, the phase ("sending pictures", "rendering on
    gpu-2", "fetching file") and the worker in the archive's columns.
  - Worker health: a small strip in the render queue ("Worker gpu-2: ready · 1 queued", "unreachable, renders
    run here").
  - The dev harness mock gets workers.
- **Docs:** `docs/replay.md` gets a "Render and export workers" section with the topology choices and the
  bandwidth table above. The installer docs say how to add a worker host. `catalog/replay.yaml` notes name the
  new settings.

**Replay API and metrics:**

- `GET /api/v1/workers`: `[{name, url, state, protocol, gpu, queue, last_seen_ns}]`. The status also gets
  `workers`.
- Jobs get `where`, `phase` and `worker`.
- Metrics: `worker_up{worker}`, `worker_jobs_total{worker,kind,result}`,
  `worker_bytes_total{worker,direction}`, `worker_fallbacks_total{kind}` and
  `worker_render_fps{worker}`.

## 9. Resource control on a shared box

These help when there is no second machine, and some help the worker too. They are ordered by value for
effort.

1. **Run the worker as its own container on the same host.** Even on the same GPU, Docker gives it a CPU limit
   (`cpus`, or better a `cpuset` away from the cores the recorder and playout use) and a lower `cpu.weight`.
   CPU starvation caused the stutter we saw, so this isolation matters most. The code path is the same as
   for a remote worker, so it is tested once.
2. **Nice and ionice for the local path.** Fork `mxl-replay-rife` at `nice 10` and set the export thread to
   `setpriority(PRIO_PROCESS, tid, 10)`, so they lose to the recorder, playout and preview threads under
   contention. Run the export ring reads at `ioprio` idle/best-effort 7, so the recorder's NVMe writes come
   first. Almost free.
3. **Move RIFE's colour conversion to the GPU.** `rife_main.cpp` decodes on the CPU (`decodePicture422`),
   converts 4:2:2 to planar RGB float in a per-pixel loop (`toRgb`), and converts and encodes back on the CPU.
   At 8 pictures/s that is several cores. Use nvJPEG to decode into device memory, a CUDA kernel for
   4:2:2 ↔ RGB float, and bind ORT's input and output with `Ort::IoBinding` on device memory, then nvJPEG to
   encode. VMX stays on the CPU. Expected effect: the render's CPU use drops to near zero, and renders are a
   little faster.
   **Built** (branch `t3/workers-rife-gpu`). Measured on the A4000 at 1080p: 13.7 instead of 7.0 pictures/s
   (the CPU path was serial with the GPU, so renders are twice as fast, not a little), and about 0.12 of a core
   instead of 1.0 (docs/benchmarks "RIFE colour conversion on the GPU").
   **Superseded** by `t3/slowmo-nvof-rife`'s helper, merged in (IMPLEMENTATION_PLAN.md deviation 72): a
   pipeline (CPU decode and encode on their own threads, a pair's B reused, CUDA kernels for 4:2:2 ↔ RGB with
   I/O binding, TensorRT FP16), 13.1 pictures/s on CUDA and 28.9 with TensorRT at 1080p on the same A4000. It
   decodes and encodes with libjpeg-turbo on its threads rather than nvJPEG, so its CPU use is higher than the
   0.12 core above but off the GPU's critical path; VMX goes the same way. To measure on the GPU VM.
4. **Rate cap and on-air policy.** `REPLAY_JOBS_ON_AIR=run|throttle|pause` (default `throttle`) applies to
   local jobs while any channel plays a clip or a playlist:
   - `throttle`: the render is paced to `REPLAY_RENDER_MAX_FPS` (default 4 on a shared GPU) and exports to
     real time.
   - `pause`: a wait in the export loop; for RIFE, as built, the kept helper's `pause` and `resume`
     commands (it holds the render between pictures). The plan said `SIGSTOP` and `SIGCONT`, as Phase 0
     built it; since the helper is kept for every render (`--serve`) a stopped helper would take neither the
     next render's commands nor a cancel nor `SIGTERM` (deviation 72).
   - Playing the clip that is rendering does not pause its own render.
5. **ORT on a low-priority CUDA stream.** ORT accepts a `user_compute_stream`. In its own process that does
   not help against other processes (time-slicing); it would help only with RIFE running inside the replay.
   That gives stream priorities, but an ORT crash or a GPU memory spike would take the replay down. Not
   recommended.
6. **CUDA MPS** lets processes share the GPU concurrently, and `CUDA_MPS_ACTIVE_THREAD_PERCENTAGE` could cap
   the render's SM share at, for example, 30 %. But it needs a host MPS daemon, `ipc: host` and the pipe
   directory in every GPU container (the spec says no `hostIPC`). A fault in the MPS server takes every client
   down, the live ones included. Worth one measurement in phase 4; not a default.
7. **Not this plan, but faster too:** the TensorRT execution provider for RIFE (often about 2× on Ampere), and
   on a worker a bigger GPU. Both are independent of where the job runs.

## 10. Phases

Each phase can ship on its own. Unit tests run without a GPU or libmxl (AGENTS.md).

**Phase 0: protect the shared box (no new service).**

- Contents: §9 items 2 and 4 (nice and ionice, `REPLAY_JOBS_ON_AIR`), the restart fix of §5.3 (half-rendered
  clips removed at start), and §9.3 (RIFE colour conversion on the GPU).
- Tests:
  - Unit tests for the on-air policy decision and the start-up clean-up.
  - On the Paperspace VM, measure before and after with a render and an export running while two channels
    play and the multiview streams: `late_grains_total`, `playout_seconds`, `preview_multiview_encode_seconds`,
    the RIFE fps, and the helper's CPU (`pidstat`).

**Phase 1: remote RIFE renders (the minimal worker).**

- Contents:
  - `mxl-replay-worker` with `/v1/status` and render jobs, `WorkerClient` and `RemoteRenderer` in the replay.
  - `REPLAY_WORKERS` (one worker in practice), `REPLAY_WORKER_TOKEN` and `REPLAY_LOCAL_JOBS`.
  - Leases, retries, continuing from the render head, `where` and `phase` in the job JSON, and
    `GET /api/v1/workers`.
  - A minimal `catalog/replay-worker.yaml` plus the replay settings, so it can be deployed.
- Tests:
  - Unit tests for frame-record encoding and decoding, the worker's job state machine (submit, idempotent
    resubmit, 409, lease expiry, cancel), and the client's retry and resume (`start_index`) against an
    in-process worker with a **fake engine** (`WORKER_FAKE_ENGINE=blend`, CPU), so CI needs no GPU or ORT.
  - `tests/integration/worker.sh`: the CPU replay plus a CPU worker with the fake engine. Render, kill the
    worker mid-job, restart it, check that the clip completes with no gap or duplicate (the frame count, and
    the TAI of every library frame), cancel, and check `never` with no worker.
  - mxl-test (16 vCPU, no GPU): replay plus a worker container with the fake engine, through the stack. This
    checks deployment and the UI's job states.
  - Paperspace: the worker as a second container on the same VM with a real RIFE render. Compare the fps and
    the bytes per picture (JPEG and VMX) against local, and check that plays-while-rendering looks the same.
    True isolation is measured on a second GPU machine (§11) once it is available; until then phase 1
    measures only the protocol overhead.

**Phase 2: remote exports.**

- Contents: export jobs (frames and audio up, the blend on the worker), the file fetched with SHA-256 into the
  archive with `worker` in the sidecar, the free-space check, `REPLAY_WORKER_MAX_MBPS`, `Range` resume, and
  `WORKER_KEEP_FILES_H`.
- Tests:
  - Unit tests for the export spec round trip (`ClipExporter::Options` to JSON and back) and the sidecar.
  - Integration test: an x264 export via the worker must be identical frame for frame to a local x264 export
    of the same clip (decode both with FFmpeg, compare the frame hashes). Also an interrupted download that
    resumes.
  - Paperspace: MP4 and ProRes fps and link use on the real network.

**Phase 3: stack and UI.**

- Contents: the "Where" choice, badges and the worker health strip in `ui-services/replay`, the same-host
  picker (`x-instance-of`), Review warnings, and docs (`docs/replay.md`, the installer).
- Tests: the UI dev harness with the mock workers, then mxl-test with a worker instance.

**Phase 4: scale and polish (as needed).**

- Contents: several workers per replay with scheduling and the deferred-append of §5.4, the content-hash
  cache, a persisted queue resumed after a replay restart, DIS and NVOF on workers, an MPS experiment, and
  (only if a cloud worker is ever wanted, §11) the entry point's bearer route for cross-site workers.

## 11. Decisions

1. **`REPLAY_LOCAL_JOBS` defaults to `fallback`.** Renders keep working when the worker is down. `never` is
   recommended for shows that have a worker.
2. **Real isolation is tested on separate hardware**: a second GPU machine. Phase 1 is built and tested without
   it (fake engine, worker container on the same VM); the isolation measurements come when that hardware is
   there.
3. **No cloud worker for now.** Exports need too much bandwidth over an uplink. Workers run on the same LAN or
   the same host. The entry point's bearer route for cross-site workers moves from phase 3 to phase 4, and
   phase 3 has no cross-site check.
