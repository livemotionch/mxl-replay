#!/bin/sh
# Builds the GPU stall test's tools (IMPLEMENTATION_PLAN.md 83) into this directory, in NVIDIA's CUDA devel image:
#   MXL_INCLUDE=<libmxl headers> MXL_LIB=<libmxl.so.1> tests/gpu_stall/build.sh
# gpustall (an external busy kernel; only time-sliced against another process), libgpustall.so (LD_PRELOAD: the busy
# kernel in the process's own context, on a trigger file), outlat (output lateness; runs in the mxl-gpu-agent image,
# which has libmxl), prio (do stream priorities apply to nvJPEG's work?). Then, on the GPU host:
#   python3 tests/gpu_stall/stall.py --mode auto|off|gpuonly   and   python3 tests/gpu_stall/table.py stall.jsonl
set -eu
here=$(cd "$(dirname "$0")" && pwd)
: "${MXL_INCLUDE:?MXL_INCLUDE}" "${MXL_LIB:?MXL_LIB}"
sudo docker run --rm --user "$(id -u):$(id -g)" -v "$here:/w" -v "$MXL_INCLUDE:/mxl-include:ro" -v "$(dirname "$MXL_LIB"):/mxl-lib:ro" \
  nvidia/cuda:12.8.2-devel-ubuntu24.04 sh -c "cd /w &&
    nvcc -O2 -arch=sm_89 -o gpustall gpustall.cu &&
    nvcc -O2 -arch=sm_89 -DGPUSTALL_PRELOAD -shared -Xcompiler -fPIC -cudart shared -o libgpustall.so gpustall.cu &&
    nvcc -O2 -arch=sm_89 -o prio prio.cu -lnvjpeg &&
    gcc -O2 -I/mxl-include -o outlat outlat.c /mxl-lib/$(basename "$MXL_LIB")"
