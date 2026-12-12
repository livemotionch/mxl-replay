# Benchmarks

Hardware numbers for the A4000 and L4 are filled in by a run on that GPU. This tree does not invent them.

## What to measure

For `dis-cuda` `balanced` and for `ofa` (when `VK_NV_optical_flow` is present):

- Concurrent 1080p50 `interpolate` channels before an output grain is late.
- Whether 2160p50 stays inside the same budget.
- Per output frame, GPU time of decode + flow + interpolate + pack. The target is under half of the frame period at the channel count above, and zero late grains over one hour.
- SM, memory, and OFA utilisation per channel.

Publish the table in this directory next to the harness report.

## Harness

`mxl-replay-harness --compare reference.ppm port.ppm` prints PSNR and SSIM and exits 0 when PSNR is at least 40 dB. It rendered the CPU port of the interpolation too (`mxl-replay-harness a.ppm b.ppm 0.5 out.ppm`) until 1.8.7-lm.40, which removed that port: render the replay's frames with the GPU (an `interpolate` channel's output) for the comparison.

The original Futatabi OpenGL build is not part of the default image. Build it from the Nageru 2.3.4 tarball in a separate job with EGL, run both on the same pairs, and store the report here. The synthetic translation test of the CPU port, the gate that ran without a GPU, went with that port in 1.8.7-lm.40.

## Storage

At start the process writes 1 MiB sequentially and exposes `mxl_replay_write_bytes_per_second`. The full-load check is all configured cameras recording while two channels play. Warn when the result is below `REPLAY_STORAGE_MIN_MBPS` (default 100).

Sizing used by the free-space check (1.8.7-lm.36): `width * height * 0.27 * factor(quality)` bytes per frame, `factor` the measured curve below (1 at quality 92). At 1920×1080, quality 92, 50 fps that is about 101 GB/h per camera, for detailed pictures. HFR multiplies by the frame-rate factor. Audio adds 48 kHz stereo float32. The start refuses a buffer only below the estimate before lm.36 (`width * height * (quality / 92) * 0.1875`, 70 GB/h) and warns between the two (lab run 2026-12-12).

## Lab run 2026-12-12: JPEG size on real footage

Why the storage estimate went from 70 to 101 GB per camera and hour at 1080p50 q92. On Infomaniak (2026-12-11, lm.26–29) 8 SRT cameras of Xiph clips (crowd_run, park_joy, ducks_take_off, old_town_cross over H.264 20 Mbit/s) wrote about 205 MB/s, 92.5 GB per camera and hour (514 KB a frame), and filled a 5 h buffer sized at 70 GB in 3.8 h (deviation 92). The old formula, 0.1875 bytes a pixel (389 KB at 1080), was a guess for average pictures.

The footage: a real programme, the Grand Prix von Bern 2026 broadcast (`REC2_2605091410_0009.mp4` on lm-ob1-td, 1080p50 H.264 46 Mbit/s, 1 h 51 min), 25 frames from each of 12 points across it, converted to v210. `mxl-replay-codec-bench` with a quality list (`… p1.v210 1920 1080 p1 50,70,80,85,90,92,95,98,100`) codes them the way the replay records (libjpeg-turbo, 4:2:2 from v210). At quality 92:

| Excerpt | Picture | KB/frame | GB/h at 50p |
| --- | --- | --- | --- |
| 1 | two boxes of race pictures on a graphic | 341 | 61 |
| 2 | finish line, crowd, banners | 544 | 98 |
| 3 | full-screen graphic with a clock | 296 | 53 |
| 4 | finish line, one runner | 376 | 68 |
| 5 | start line, runners close up | 444 | 80 |
| 6 | a runner in a street, buildings | 388 | 70 |
| 7 | runners on a tree-lined path | 512 | 92 |
| 8 | a street, a wall, trees | 483 | 87 |
| 9 | a runner in a street, trees, buildings | 544 | 98 |
| 10 | a runner past a crowd | 450 | 81 |
| 11 | finish chute, crowd | 361 | 65 |
| 12 | podium, crowd | 425 | 77 |
| average | | 430 | 78 |

The busiest excerpts take 544 KB a frame, like Infomaniak's 514 KB; the average is 430 KB, more than the old 389 KB. The estimate is 0.27 bytes a pixel (560 KB): the busiest excerpt with a little room. Camera pictures straight from SDI (not through H.264) can be sharper still: the Xiph clips raw took 695–887 KB at q92 (lab run 2026-11-24), so very sharp, noisy pictures can need more, which a full volume now absorbs by shortening the buffer.

The size against quality, as the factor against quality 92 (the largest of the 12 excerpts' ratios; the average is within 0.06 below 95, and 1.32, 1.86, 2.61 at 95, 98, 100):

| Quality | 1 | 10 | 30 | 50 | 70 | 80 | 85 | 90 | 92 | 95 | 98 | 100 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Factor | 0.16 | 0.23 | 0.38 | 0.46 | 0.57 | 0.66 | 0.76 | 0.92 | 1 | 1.34 | 1.92 | 2.84 |
| Largest KB/frame | 52 | 97 | 173 | 224 | 289 | 351 | 406 | 499 | 544 | 710 | 1001 | 1398 |

The old formula was linear in the quality (×1.09 at 100 instead of ×2.84). End to end, the replay itself (`REPLAY_SYNTHETIC_FILE` with the 300 frames, 4 cameras each from another place, 90 s, CPU JPEG, this build) recorded 17 976 frames, none dropped, at 438 KB a frame with its audio: 79 GB per camera and hour, under the estimate's 102 GB with audio. With `REPLAY_BUFFER_HOURS=0.19` on 62.7 GB free it started and logged `storage_estimate_short` (need 77.6 GB, fits 0.15 h); with 0.25 h it refused (exit 78, need 71.4 GB at the least).

## Lab run 2026-10-03: NVIDIA A16

Not a target GPU: one GA107 of an A16 (PCIe Gen4 x4), driver 595.84, 2× Xeon Gold 6136, image built from this repository (1.0.0 plus the recorder fix in the CHANGELOG). Cameras were mxl-test-player 1080p50 outputs (bars with burn-in), routed by IS-05; storage was the operating-system disk (`mxl_replay_write_bytes_per_second` 27.9 MB/s, below `REPLAY_STORAGE_MIN_MBPS`), buffer 0.05 h.

| Case | Result |
| --- | --- |
| 1.0.0, 4 cameras recording | about 9.3 recorded grains/s per camera, `dropped` 0 (grains skipped without being counted) |
| Fixed, 1 camera recording | 49.9 grains/s, no drops |
| Fixed, 4 cameras recording | about 20 grains/s per camera, about 30 drops/s per camera. The one recorder thread encodes about 80 frames/s in total; `gpuEncodeV210` holds one global nvJPEG state behind a mutex |
| 2 channels, `dis-cuda` `balanced`, `interpolate` at 0.5× (1 camera recording) | output head 3 grains behind the current index (`mxl-info` latency 35–55 ms), SM 69 % |
| 4 channels, same | output heads 3–8 grains behind (up to 160 ms), SM 69–76 %, process 1.1 cores |

Two 1080p50 interpolate channels keep up on this GPU; four do not. The GPU is not saturated in either case. Late output grains are not counted anywhere (no metric), so the lag was read from the output flows with `mxl-info`. GPU time per stage (`frame_gpu_seconds`) is described in the README but not exported. 2160p50, OFA and the Futatabi comparison were not run.

## Lab run 2026-10-06: blocking CUDA sync (1.2.3)

Same host and procedure as below (four test-player outputs recorded as cameras 1–4, every channel `interpolate` at 0.5× or played at 1× from 10 s back, 30 s measured). `perf` on 1.2.2 with 4 channels: 84 % of the process in libcuda, the CUDA runtime spinning in `cudaStreamSynchronize` (CUDA's default scheduling spins while the machine has spare cores). 1.2.3 sets `cudaDeviceScheduleBlockingSync`.

| Image | Channels | Speed | Recorded / dropped per camera per s | Output grains/s per channel | Output latency (grains) | CPU | GPU SM |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 1.2.2 | 2 | 0.5× | 56.7–56.8 / 0 | 50.0, 50.0 | 4, 4 | 3.79 cores | 92 % |
| 1.2.3 | 2 | 0.5× | 56.8 / 0 | 50.0, 49.9 | 3, 2 | 0.82 cores | 91 % |
| 1.2.2 | 4 | 0.5× | 56.2–56.5 / 0 | 50.0–50.1 | 1–7 | 7.37 cores | 99 % |
| 1.2.3 | 4 | 0.5× | 56.7 / 0 | 49.9–50.2 | 2–6 | 0.89 cores | 100 % |
| 1.2.2 | 4 | 1× | 56.7–56.8 / 0 | 50.0 | 1 | 3.29 cores | 57 % |
| 1.2.3 | 4 | 1× | 56.4 / 0 | 50.0 | 1–2 | 1.75 cores | 58 % |
| 1.2.2 | 8 | 0.5× | 28–30 / 27–29 | 49.9–50.2 | 3–13 | 12.11 cores | 97 % |
| 1.2.3 | 8 | 0.5× | 30–31 / 26–27 | 49.9–50.3 | 5–10 | 0.93 cores | 98 % |

Recorded counts above 50 per second are cameras catching up on grains still in the input ring. The CPU growth of the 2026-10-04 run below ("every camera is now actually recorded … nvJPEG's Huffman stage on the CPU") was mostly this spinning: with a blocking sync, four cameras and four interpolating channels take under a core. The GPU stays the limit for interpolation: at 8 channels it is saturated and the cameras drop about half their grains with either version.

## Lab run 2026-10-04: per-thread GPU pipeline

Same host, GPU and cameras as above; storage the OS disk. Image built from this repository with the per-thread GPU pipeline (1.0.1) against `mxl-replay:lab` (1.0.0 plus the recorder fix). Each case: the four test-player outputs routed to cameras 1–4 (all recording), every channel set to `interpolate` and played at 0.5× from 10 s back, 30 s measured. Recorded and dropped grains come from `/api/v1/status`, output grains/s and late reads from `mxl-verify` on each channel's video flow, latency from `mxl-info`, CPU from the container cgroup, SM load from `nvidia-smi dmon`.

| Image | Channels | Recorded / dropped per camera per s | Output grains/s per channel | Output latency (grains) | CPU | GPU SM |
| --- | --- | --- | --- | --- | --- | --- |
| before | 2 | 18–20 / 36–39 | 50.0, 50.0 | 0–2 | 1.2 cores | 63 % |
| before | 4 | 34 / 20–22 for cameras 1–2; cameras 3–4 none ("Too many open files") | 49.7–50.0 | 2–5 | 1.2 cores | 60 % |
| this tree | 2 | 52–53 / 0 | 50.0, 50.0 | 2 | 3.7 cores | 92 % |
| this tree | 4 | 53 / 0 | 49.9–50.1 | 1–3 | 6.2 cores | 98 % |
| this tree | 8 | 33 / 22 | 49.8–50.1 | 1–12 | 12.3 cores | 97 % |

Recorded counts above 50 per second are cameras catching up on grains still in the input ring. The CPU rises because every camera is now actually recorded (200 encodes per second instead of about 75) and the nvJPEG decoder runs its Huffman stage on the CPU on this GPU.

Result: four 1080p50 cameras record without drops while four channels interpolate, and the limit is now the GPU itself: dense optical flow (`dis-cuda` `balanced`) for one new frame pair per output pair at 0.5× keeps the GA107 at 97–98 % with four channels. Eight channels on this GPU take recording below full rate. A larger GPU (A4000, L4) is expected to scale with its SM count; that run is still open, as are 2160p50, OFA and the Futatabi comparison.

## Lab run 2026-11-24: CPU codecs, JPEG and VMX

VMX, the codec of Open Media Transport, as the stored picture codec (`REPLAY_CODEC=vmx`, README "VMX"), against libjpeg-turbo, on a host without a GPU. The host was the lmjob build VM: 16 vCPU AMD EPYC (Genoa), Debian sid, GCC. It has no libmxl, so `REPLAY_SYNTHETIC_FILE` feeds the cameras. The pictures are the first 100 of three 1080p50 sequences from SVT's test set (Xiph's derf collection), 4:2:0 8-bit sources converted to v210. `crowd_run` and `park_joy` are hard to code, and `old_town_cross` is easy. `tests/bench/lab.sh` repeats the run.

### The codecs, one thread

`mxl-replay-codec-bench` encodes each picture from v210 and decodes it back to v210 the way the replay records and plays (`encodePictureV210`, `decodePictureToV210`), so the v210 conversions count. It also times the UI preview (`decodePicturePreview`, at least 384 wide) and measures the size and the PSNR of the 10-bit samples against the source. Times are milliseconds per 1080 picture on one thread, from the second of two passes. For `crowd_run`:

| Codec | Encode ms | Decode ms | Preview ms | KB/picture | GB/h at 50p | PSNR Y dB | PSNR C dB |
| --- | --- | --- | --- | --- | --- | --- | --- |
| JPEG q92 (the default) | 8.14 | 10.64 | 7.97 | 867 | 160 | 41.10 | 42.24 |
| JPEG q80 | 6.79 | 7.82 | 5.43 | 505 | 93 | 36.79 | 39.10 |
| VMX `hq` (the default) | 4.65 | 5.71 | 5.41 | 570 | 105 | 36.54 | 40.75 |
| VMX `sq` | 4.37 | 4.00 | 3.78 | 285 | 53 | 31.97 | 37.43 |
| VMX `omt_sq` | 4.29 | 4.69 | 4.54 | 421 | 78 | 34.04 | 38.87 |
| VMX quality 95 | 5.72 | 7.49 | 7.40 | 896 | 165 | 40.60 | 44.13 |
| VMX quality 98 | 7.44 | 10.91 | 10.94 | 1484 | 274 | 46.87 | 49.65 |

`park_joy` gave the same result (JPEG q92 8.44 ms to encode and 10.88 to decode, 887 KB, 40.97 dB; VMX `hq` 4.75 and 5.79 ms, 551 KB, 35.20 dB; VMX quality 95 5.64 and 7.73 ms, 909 KB, 40.64 dB). On `old_town_cross` JPEG shrinks with the content (q92 695 KB, q80 360 KB) and VMX's profiles don't (`hq` 547 KB, 38.43 dB), because their rate control aims at a size per frame. Quality 90 gives 375 KB at 36.86 dB there.

- At the same quality as the default JPEG (VMX quality 95 against JPEG q92, with luma 0.4 dB lower, chroma 2 dB higher and the same size), VMX encodes in 30 % less time and decodes in 30 % less.
- At the defaults (`hq` against q92) it takes 43 % less time to encode and 46 % less to decode. Its pictures are a third smaller and 4.5 dB lower in luma. `hq` is close to JPEG q80 in quality and 13 % larger.
- The PSNR is measured against 8-bit sources, so VMX's 10 bits don't show (JPEG rounds to 8 bits and VMX doesn't). On 10-bit cameras the gap in VMX's favour would be larger.
- libvmx alone (`tests/bench/vmx_probe.cpp`, no conversions) takes 3.4 ms to encode and 3.9 ms to decode a 10-bit `crowd_run` picture at its default size, and 3.0 and 3.4 ms in 8-bit UYVY. GCC and clang builds are equally fast. The v210 conversions add about 1.2 ms to an encode and 1.8 ms to a decode.
- Two defects of libvmx had to be fixed first (`third_party/libvmx/README.md`). With one thread it still coded on a worker thread, which made a picture take 4–10 ms on this VM. Its thread pool could also hang in `join()` when destroyed right after it was created.

### The replay

`tests/bench/replay_bench.py` runs the whole process. Every camera records the three sequences, each from another place, and channel n plays camera n from 10 s back. It measures 30 s after 18 s of recording. There were two rounds, and in each the codecs ran one after the other for every case. The codec columns give the process's CPU in cores. The last column says whether every camera recorded 50 pictures a second, every channel output 50 grains a second, and no channel resynced; the render time per output grain comes from `playout_seconds{stage="render"}`. VMX q95 is `REPLAY_VMX_QUALITY=95`, measured in the second round only. This VM has shared vCPUs, which slow down a paced encode (see the run of 2026-11-25), so these figures understate VMX's saving.

| Cameras, channels, playout | JPEG q92: CPU cores | VMX `hq` | VMX q95 | Keeps up |
| --- | --- | --- | --- | --- |
| 4, 2, 1× repeat | 3.07, 3.18 | 3.03, 3.07 | 3.04 | yes, every codec |
| 8, 4, 1× repeat | 6.52, 6.40 | 6.52, 6.80 | 6.38 | yes, every codec |
| 12, 4, 1× repeat | 8.25, 8.10 | 7.42, 7.35 | 7.42 | yes, every codec |
| 12, 8, 1× repeat | 11.08, 10.68 | 8.48, 8.38 | 9.40 | almost. Every codec records 49.6–49.9 pictures a second per camera, with 2–8 resyncs in 30 s |
| 4, 4, 0.5× blend | 5.64, 5.58 | 5.25, 5.58 | 5.52 | no. Rendering takes 24–26 ms a grain against 20 ms (38–40 output grains a second, 400–460 resyncs). VMX `hq` kept up in round 2 (15.6 ms) but not in round 1 |

- With few cameras the codec is a small part of the process, and the CPU is the same for both. From 12 cameras on, VMX saves 9 % (4 channels) to 12–21 % (8 channels) of the process's CPU. That is less than the codec's own 30–45 %, because the rest of the process (v210 copies, the rings and their writes, playout, the feeders) costs the same with either codec.
- The codec doesn't limit blending at 0.5× on the CPU. The blend decodes two pictures into 16-bit frames, blends them and packs the result on the output thread, which takes about 25 ms a grain with either codec on this VM. This host needs a GPU (JPEG only) or a faster CPU blend for it. VMX decodes faster, which is why `hq` kept up once.
- At 1×, render time per grain is 0.2–1.7 ms higher with VMX. The cause is not known yet, and it stays far below the 20 ms period.

Not measured: a host with a GPU (VMX uses none of it: recording and playout stay on the CPU and interpolation is not available, see README "VMX"), 2160p, HFR, and VMX's 10-bit gain on a 10-bit source.

## Lab run 2026-11-25: dedicated cores

On the lmjob VM (Hetzner, shared vCPUs), VMX saved no CPU with 8 cameras and 2 channels, although each encode takes 30–45 % less time. The host caused it. On shared vCPUs, an encode that starts after the thread slept 8–14 ms or more runs at about half speed, with either codec. `vmx-pace` measured VMX `hq` at 4.5 ms flat out and 8–11 ms after a sleep of 8–20 ms, and JPEG q92 at 8 ms flat out and 15–18 ms after a sleep of 14–20 ms. A camera thread encodes once every 20 ms and sleeps the rest. VMX's faster encode leaves a sleep of about 15 ms, past the threshold, so it lost its gain. JPEG's sleep of about 12 ms mostly stayed under it.

The same runs repeated on an Infomaniak Public Cloud VM with dedicated cores (`a16-ram32-disk80-perf1`, 16 vCPU AMD EPYC Genoa, no SMT, nothing else running), with Debian sid in Docker and the same pictures.

### A paced encode

| | JPEG q92 | VMX `hq` | VMX q95 |
| --- | --- | --- | --- |
| one encode, flat out (`vmx-pace`) | 7.47 ms | 4.62 ms | |
| one encode after a 14 ms sleep | 7.58 ms | 4.78 ms | |
| 8 cameras at 50/s (`mxl-replay-encode-scale`): CPU per encode | 7.42 ms | 4.95 ms | 5.97 ms |
| 8 cameras at 50/s: cores | 2.97 | 1.98 (−33 %) | 2.39 (−20 %) |

The codec bench gave the same per-picture times as on the lmjob VM. For `crowd_run`, JPEG q92 took 7.57 ms to encode and 9.54 to decode, VMX `hq` 4.75 and 6.22, and VMX q95 5.52 and 7.85.

### The replay, 8 cameras, 2 channels

`replay_bench.py` ran 30 s per case, in two rounds. This flavour caps the disk at 200 MB/s and 500 IOPS, and `dd` wrote 173 MB/s. 8 cameras of JPEG q92 need about 330 MB/s on these pictures, and VMX `hq` about 225 MB/s.

On the VM's disk:

| Codec | Playout | Recorded/s per camera | Output/s | Resyncs | Render ms | CPU cores |
| --- | --- | --- | --- | --- | --- | --- |
| JPEG q92 | 1× repeat | 41.7, 42.0 | 50.0 | 0 | 1.1–1.2 | 3.80, 3.85 |
| VMX `hq` | 1× repeat | 50.0, 50.0 | 50.0 | 0 | 1.3–1.6 | 3.11, 3.15 |
| VMX q95 | 1× repeat | 39.9, 39.9 | 50.0 | 0 | 1.3–1.4 | 3.09, 3.13 |
| JPEG q92 | 0.5× blend | 41.9, 42.0 | 50.0 | 0 | 1.3 | 3.46, 3.42 |
| VMX `hq` | 0.5× blend | 49.9, 50.0 | 50.0 | 0 | 1.5–1.6 | 2.84, 2.85 |
| VMX q95 | 0.5× blend | 40.0, 40.0 | 50.0 | 0 | 1.5–1.6 | 2.81, 2.78 |

With the ring in RAM (`--storage /dev/shm/media`, `REPLAY_BUFFER_HOURS=0.01`), 1× repeat:

| Codec | Recorded/s per camera | Output/s | Resyncs | Render ms | CPU cores |
| --- | --- | --- | --- | --- | --- |
| JPEG q92 | 50.0, 50.0 | 50.0 | 0 | 1.2, 1.3 | 4.28, 4.23 |
| VMX `hq` | 50.0, 50.0 | 50.0 | 0 | 1.3, 1.6 | 2.94, 3.09 (−29 %) |
| VMX q95 | 50.0, 50.0 | 50.0 | 0 | 1.3, 1.5 | 3.47, 3.52 (−18 %) |

Split by thread group (from `/proc`, over 10 s, on the disk), the camera threads used 3.06 cores with JPEG and 2.29 with VMX `hq`, the decode workers 0.91 and 0.68, and the output threads 0.12 and 0.15.

- On dedicated cores, VMX saves what its encode and decode save. With 8 cameras and 2 channels the process uses 29 % less CPU with `hq`, and 18 % less at JPEG's quality (q95).
- On this flavour's disk, only VMX `hq` records 8 cameras in full, because its pictures are a third smaller. JPEG q92 and VMX q95 record 40–42 pictures a second per camera. The disk limits them, not the CPU.
- Measure CPU on hosts with dedicated cores. Shared vCPUs slow down a thread that sleeps between pictures, and all of the replay's threads do.

## Lab run 2026-11-24: the CPU blend in v210

Where a CPU slow motion lost its time, and the blend that works in v210 instead. The host was a 16 vCPU AMD EPYC (Genoa) VM without a GPU, with Debian sid and GCC. The pictures are `crowd_run` from SVT's 1080p50 test set (Xiph's derf collection), converted to v210.

### Where the time went

`mxl-replay-blend-bench` ran on 40 pictures. It times one blended grain of a 0.5× slow motion (frames k and k+1 at 50 %), stage by stage, in ms on one thread, with JPEG q92.

| Stage | ms |
| --- | --- |
| **Before (1.8.7)**, all on the output thread | |
| decode A into a 16-bit frame | 9.54 |
| decode B into a 16-bit frame | 9.59 |
| blend the 16-bit frames (`blendInto`) | 1.68 |
| pack to v210 (`packV210`) | 2.34 |
| copy to the channel's last grain | 0.32 |
| **output thread** | **23.47** |
| **After** | |
| the worker decodes B to v210 | 9.70 |
| B out of the worker's slot (copy) | 0.31 |
| blend A and B into the grain (`blendV210`) | 0.49 |
| copy to the channel's last grain | 0.28 |
| **output thread** | **1.08** |
| **CPU in all** | **10.78** |

- The old path needed more than a 50p grain (20 ms) on the output thread for every blended grain. The two decodes were 82 % of that, and it decoded each frame twice, as B of one grain and again as the exact frame of the next.
- Unpacking into 16-bit frames and packing back cost another 4 ms, and the blend itself 1.7 ms. v210 needs neither step.
- Now the decode worker decodes each frame once, straight into v210. The output thread copies it out of the slot and blends. `blendV210` takes 0.5 ms with AVX2 and 2.0 ms in the baseline x86-64 build, which can't multiply 32-bit lanes, hence `target_clones`. A blended grain now costs less than half the CPU in all, and the output thread about 1 ms.
- What remains is libjpeg-turbo's decode, 9.7 ms. Decoding straight to v210 costs the same as decoding to 16 bits, and the faster line packing (`line8ToV210` without its per-pixel branch) made no difference.

### The replay

The whole process ran without MXL. Every camera recorded real 1080p50 pictures and channel n played camera n (channels 5–8 played cameras 1–4 again). Each case ran 25 s, before and after the change in one job.

| Case | Before: output grains/s, resyncs, render ms, CPU | After |
| --- | --- | --- |
| 4 cameras, 4 channels, 0.5× blend | 38.9, 371, 25.5 ms, 5.60 cores | 50.0, 0, 3.4 ms, 4.02 cores |
| 4 cameras, 8 channels, 0.5× blend | 50.0, 3, 17.6 ms, 9.37 | 50.0, 0, 4.4 ms, 6.60 |
| 12 cameras, 8 channels, 1× repeat | 49.9, 6, 5.4 ms, 10.56 | 49.8, 8, 5.9 ms, 10.35 |

- Slow motion on the CPU now keeps up with 8 channels on 4 cameras and takes about a quarter less CPU. Before, 4 channels fell behind, and the 8-channel run that kept up had 17.6 ms renders, close to the limit.
- Playout at 1× is unchanged. It takes the same path, and the few resyncs at 12 cameras and 8 channels occur before and after.

## Lab run 2026-12-03: RIFE colour conversion on the GPU

**Superseded** by the pipeline helper below (IMPLEMENTATION_PLAN.md deviation 72): this nvJPEG path is no longer in
the code. Kept for the equivalence figures and as the baseline it was measured against.

`mxl-replay-rife` (RIFE v4.26, vs-mlrt `rife_v2` ONNX, ONNX Runtime 1.23.2 with the CUDA execution provider) on the
Paperspace RTX A4000 (driver 580.196.07, 8 vCPU Xeon Gold 5315Y), in the replay's runtime image. Sources: 60
consecutive 1080p JPEGs written by the replay's encoder (4:2:2, quality 92, ~270 kB). The manifest renders 177
in-betweens, 3 per pair (phases 0.25, 0.5, 0.75), as a 25 % render does. Old is the CPU path, the same code as
before (`--cpu`), and the helper from the `1.8.7-lm.3-slowmo` image as a check. New is the GPU path: nvJPEG
decode, CUDA kernels for 4:2:2 ↔ RGB float, ORT input and output in device memory (`IoBinding`, on the helper's
stream), nvJPEG encode. CPU is the process's user + system time (bash `time`). The fixed cost of a run (ORT
session, cuDNN algorithm search) came from a one-picture run and is subtracted for the per-picture figures. A
replay with its preview ran on the VM at the same time, about 0.8 of a core and 7 % of the GPU.

| Path | Pictures/s (2 runs) | CPU per picture | Helper CPU while rendering |
| --- | --- | --- | --- |
| Old helper (image) | 7.08 | 140 ms | 1.0 core |
| CPU path (`--cpu`) | 7.02, 7.05 | 141 ms | 0.99 cores |
| GPU path | 13.87, 13.59 | 8.8 ms | 0.12 cores |

- The CPU path ran one thing at a time: two libjpeg decodes, the per-pixel `toRgb` (6.2 M floats per pair), the
  copy of the output to the host, `fromRgb` and a libjpeg encode, while the GPU waited. That was about half of
  every picture's time. Now the model is almost all of it, so renders are twice as fast, not a little faster
  as the plan expected.
- Either path has a fixed cost per run: about 1 s of CPU, and the first picture takes 0.4–0.6 s (cuDNN's
  algorithm search).
- Equivalence, from the same sources, 60 in-betweens:
  - The kernels alone match the CPU code. Fed the same CPU-decoded planes, `toRgb` differs by at most
    1.2e-7 (one float ULP). Fed the same model output, `fromRgb` differs by 1 LSB in 0–8 of 4.1 M samples per
    picture.
  - The whole path's 8-bit planes before the encode (`--raw`), GPU against CPU: PSNR 64.5 dB (worst picture
    63.2 dB), 97.7 % of the samples equal, 2.3 % ±1, 0.0003 % more than 3 (the largest 22). The decoders cause
    this, not the conversion: nvJPEG and libjpeg-turbo decode the same sources 64.1 dB apart in RGB (at most
    3.3/255), and RIFE carries that into its output. Two runs of the same path differ by at most 1 (85.7 dB).
  - The stored JPEGs (nvJPEG against libjpeg-turbo encode), decoded: 55.8–57.2 dB, mean 56.8 dB, over 177
    pictures. Same layout (4:2:2, 2×1 sampling), 272 kB against 276 kB a picture.
- Fallback: a manifest with VMX pairs and a JPEG pair rendered the VMX pairs on the CPU and the JPEG pair on
  the GPU, with one log line (`converting on the CPU from … (VMX pictures)`).

## Lab run: RIFE helper as a pipeline with TensorRT (supersedes the run above)

From `t3/slowmo-nvof-rife` (bafa23a), merged into the workers' branch (deviation 72); the figures are that commit's
(README "Render ahead"), not measured again after the merge. RTX A4000, 1080p pictures, 148 source pictures at 50 %
(147 in-betweens), RIFE v4.26, ONNX Runtime 1.23.2. The helper decodes on a loader thread (a pair's B is the next
pair's A), converts to RGB, runs the model and converts back on the GPU (CUDA kernels, I/O binding), and encodes on
two threads.

| Helper | Seconds | In-betweens/s |
| --- | --- | --- |
| 1.8.7-lm.3 image (serial, CPU conversion) | 27.0 | 5.4 |
| Pipeline, CUDA provider | 11.2 | 13.1 |
| Pipeline, TensorRT FP16 | 5.1 | 28.9 |
| Pipeline, TensorRT FP16, at 25 % (441 in-betweens) | 13.2 | 33.4 |

- The nvJPEG path above reached 13.7 pictures/s on CUDA, about the pipeline's CUDA figure; TensorRT doubles it.
- Not measured yet: the pipeline's CPU use (its decode and encode run on the CPU, unlike the nvJPEG path's 0.12
  core), the equivalence against the old helper, and the on-air `pause`/`resume` of deviation 72. To do on the
  GPU VM.

## Lab run 2026-12-03: render and export workers on the GPU

Paperspace A4000 (16 GB), 8 vCPU (Xeon Gold 5315Y, AVX-512), driver 580.196.07; branch `t3/workers-gpu-verify` (the
workers, 66–72, and the `--serve` helper), image built with the unchanged `docker/Dockerfile`
(`ORT_VERSION=1.23.2`, `RUNTIME_IMAGE=nvidia/cuda:12.8.1-cudnn-runtime-ubuntu24.04`, TensorRT 10.16). One replay
(`1080p25`, one synthetic camera, 2 channels, no NMOS) and one `mxl-replay-worker` container with real RIFE on the
**same VM and GPU**: these numbers show the protocol's overhead, not isolation. **The VM was shared**: the stack's own
replay (2 channels with live interpolation, the preview, its RIFE helper), another session's builds and unit tests ran
at the same time, so the GPU was 30–45 % busy before any job of ours and the load average was 8–25 (given per row).
The source: 4 s of 1080p25 H.264 with audio (100 frames, uploaded), stored as JPEG q92 (≈242 KB a picture).

**The RIFE helper alone** (`mxl-replay-rife --serve --provider auto --cache … --warm 1920x1080`): `ready tensorrt`
after 123 s on an empty cache (117 s building the FP16 engine), 0.8 s with the engine cached. 150 in-betweens in
10.6 s (14.1 a second; GPU 31–42 % busy with the stack, load 5–9), the same with a 3 s `pause` in the middle (one
picture in flight finished after the pause, none during it), a `cancel` while paused ended the render at once.
`quality 80` gave q≈80 tables (and stays for later renders); `--manifest` one-shot: 40 pictures, exit 0.

**Renders at 1080p, `rife`, both engines cached** (the result clip's in-betweens; the helper's CPU from `/proc`):

| Speed | Where | In-betweens | Seconds | In-betweens/s | Output pictures/s | Helper CPU | GPU busy (mean) | Load |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 0.1 | worker | 891 | 26.9 / 27.1 | 33.1 / 32.9 | 36.8 / 36.6 | 1.23 / 1.19 cores | 85 / 88 % | 14.8 / 14.6 |
| 0.1 | here | 891 | 25.9 / 25.6 | 34.4 / 34.8 | 38.2 / 38.7 | 1.13 / 1.27 cores | 83 / 84 % | 14.0 / 13.5 |
| 0.25 | worker | 297 | 10.8 | 27.5 | 36.7 | – | 90–100 % | 10–11 |

- The worker is about 5 % slower than here on the same box: the upload of the sources, the results stream and the
  JPEG of every result travelling once more. A render's traffic: 24.2 MB up (each of the 100 sources once,
  ≈242 KB) and 72.9 MB down (246 KB an in-between) for a 0.25 render; at ~33 in-betweens/s that is ≈8 MB/s down.
- **First render on a new worker or replay** builds the TensorRT engine for the size: 190 s on the worker and
  140 s on the replay here (the GPU 100 % busy meanwhile, with the stack's live work on it: build the engine before
  a show, e.g. one short render). The job shows `rendering` with 1 picture meanwhile.
- **Plays while it renders:** the 0.25 result played on channel 1 from its first picture; the head (frames done) stayed
  ahead of the played frame all the way (46/0, 138/52, 274/154, 397/256).
- **Remote against local:** the stored frames of the result are bit-identical, the in-betweens 56.6 dB mean PSNR
  (53.3 min): the worker and the replay each build their own TensorRT FP16 engine. A worker `SIGKILL`ed at 278 of 991
  pictures and started again: retries 1 s, 4 s, 15 s, resubmitted with `start_index` 250, done; the result clip's
  ProRes export is byte-identical to that of an undisturbed render. The worker removed at 300 of 991:
  `render_worker_lost` at head 285, the rest rendered here (`runLocalRife(head)`), 991 pictures, the first 317
  identical to the undisturbed render and the rest 57.7 dB. With `REPLAY_LOCAL_JOBS=never` and the worker down the
  render stayed `queued` (no helper started here) and ran on the worker when it came back.

**Exports** (the source clip, 100 frames with audio, and a rendered clip of 991 frames without; `job fps` as the
export reports it, wall from the request to `done`, including the download):

| Clip | Format | Where | Frames/s | Notes |
| --- | --- | --- | --- | --- |
| 991 frames | MP4 (NVENC) | worker | 148 / 153 | load 9–10, GPU 10–16 % |
| 991 frames | MP4 (NVENC) | here | 180 / 208 | |
| 991 frames | ProRes 422 HQ | worker | 48 / 41 | load 9–18 |
| 991 frames | ProRes 422 HQ | here | 66 / 66 | load 13–21 |
| 100 frames, audio | MP4 (NVENC) | worker / here | 58 / 79 | |
| 100 frames, audio | ProRes | worker / here | 27 / 38 | |
| 100 frames at 0.3 (331, GPU blend) | MP4 / ProRes | worker | 66 / 28 (wall) | here 61 / 38 |

- **Every remote export was byte-identical to the local one** (MP4 with NVENC too, the 0.3 exports with the GPU blend,
  audio included); the frame counts and the SHA-256 of the download matched, the sidecar named the worker, no `.part`
  was left and the worker's scratch was empty afterwards.
- On one box the worker is slower for exports (ProRes about 30 %): both encode on the same 8 vCPU, and the remote
  export moves every source up (≈245 KB a frame, 971 MB for four exports of 991 frames) and the file down (1.87 GB for
  the same four, which is the files exactly). On separate hardware the encode moves off the replay's CPU, which is the
  point.

**Phase 0 with the real helper** (`REPLAY_WORKERS` unset; a local 0.1 render while channel 2 plays a looped playlist):

| Check | Result |
| --- | --- |
| `REPLAY_JOBS_ON_AIR=pause` | `held: on_air` at once; 4 pictures in flight finished, then none in 4 s; the helper idle on the GPU (`nvidia-smi pmon`: `-`); went on after stop, 991/991; `jobs_held_seconds_total` 13.4 s |
| `throttle`, `REPLAY_RENDER_MAX_FPS=4` | 3.91 output pictures/s over 12 s while the channel played, 31.7/s after stop |
| Cancel while held | ended at once (`render_failed cancelled`); the next render on the same kept helper 397/397 |
| Upload while held | 409 after 5.1 s |
| The helper | nice 10, I/O best-effort 7; holds no socket of the replay's (none of its listening sockets, with NMOS on too); gone 2 s after `kill -9` of the replay; with `REPLAY_WORKERS` not started at the replay's start, and started with the first local render (a fallback) |

## Lab run 2026-12-03: RIFE renders under full load (RTX A4000)

Paperspace VM, RTX A4000 (16 GB, power-capped at 87 °C), 8 vCPUs, 44 GB RAM; the stack's replay instance with the
TensorRT RIFE helper (1.8.7-lm.3-slowmo, commit bafa23a). Load during every window:

- 12 cameras recording 1080p50 JPEG (nvJPEG), from `REPLAY_SYNTHETIC_FILE` (553 real bike and hockey pictures;
  each camera its own thread, no MXL reading),
- LSM A playing a looping playlist at 50 % and LSM B at 33 %, both with live interpolation (DIS on the GPU), to their
  MXL outputs,
- the operator screen (`/operator?operator=1`) open in a browser on another machine, receiving the WebRTC multiview.

Each render is the same 10 s clip from camera 3 with RIFE; 30 s windows without a render in between.

| Window | Rendered frames | Render time | Frames/s | Grains > 20 ms (A / B) | Live interpolation fallbacks | Resyncs | GPU SM (mean / max) | Host CPU |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| No render | – | – | – | 0.07 % / 0 % | 0–1 | 0 | 48 % / 61 % | 43 % |
| 50 % | 1,001 | 24.4 s | 41.1 | 9.4 % / 9.9 % | 22 | 0 | 93 % / 100 % | 61 % |
| 33 % | 1,501 | 48.0 s | 31.3 | 11.6 % / 12.7 % | 58 | 2 | 94 % / 100 % | 56 % |
| 25 % | 2,001 | 72.6 s | 27.6 | 10.8 % / 10.3 % | 59 | 0 | 94 % / 100 % | 55 % |
| 10 % | 5,001 | 211.6 s | 23.6 | 11.9 % / 13.0 % | 465 | 3 | 96 % / 100 % | 57 % |

- Recording was not affected: no dropped frames on any camera (camera 1 also had an MXL feed and was left out).
- Playout kept 50 grains/s, but the time to make a grain rose from about 6.7 to 11 ms on average, a tenth of the
  grains took over 20 ms, live interpolation fell back to blending tens to hundreds of times per render, and 5
  resyncs (a jump of a grain on air) happened during the 33 % and 10 % renders. RIFE takes every free GPU cycle:
  CUDA stream priorities do not reach across processes, so the playout's streams cannot win against the helper.
- The multiview was the bottleneck already without a render: composing a mosaic of 12 cameras and 2 channels took
  35 ms on average, so it made about 13 new pictures a second of its 25 (the browser got 25, with repeats). It got
  slightly worse during renders (over 40 ms for 40–47 % of the pictures instead of 3–15 %).
- Without load the same renders run at 57–59 frames/s (50 %) and 45–48 (33 %).
