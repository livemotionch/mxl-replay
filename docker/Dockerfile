# syntax=docker/dockerfile:1
# Pins: IMPLEMENTATION_PLAN.md. MXL_REF is the single MXL pin.
ARG CUDA_IMAGE=nvidia/cuda:12.8.2-devel-ubuntu24.04
# The built-in MediaMTX of the WebRTC preview (own mode) is the official image's static binary (MIT).
ARG MEDIAMTX_VERSION=1.20.1
# Clip renders with RIFE (render ahead): ORT_VERSION (ONNX Runtime GPU for CUDA 12, from NuGet) builds the
# helper and puts the model in the image; its CUDA EP needs cuDNN 9 and cuBLAS at run time, so the runtime
# stage then starts from NVIDIA's cudnn runtime image (RUNTIME_IMAGE). Empty: no RIFE, the plain image.
ARG ORT_VERSION=
# With ORT_VERSION: the TensorRT runtime from NVIDIA's CUDA repository (in RUNTIME_IMAGE), for the helper's TensorRT
# FP16 path (about 2x the CUDA path on the A4000). Its engine builder ships one large library per GPU generation:
# only TENSORRT_SMS are kept (others fall back to CUDA). Empty TENSORRT_VERSION: CUDA only.
ARG TENSORRT_VERSION=10.16.1.11-1+cuda12.9
ARG TENSORRT_SMS="75 86 89"
ARG RUNTIME_IMAGE=ubuntu:24.04
ARG RIFE_MODEL_URL=https://github.com/AmusementClub/vs-mlrt/releases/download/external-models/rife_v4.26.7z

FROM bluenviron/mediamtx:${MEDIAMTX_VERSION} AS mediamtx

FROM node:22-bookworm AS webui
WORKDIR /web
COPY web/package.json web/package-lock.json ./
RUN npm ci --no-fund --no-audit
COPY web/ ./
RUN npm run build

FROM node:22-bookworm AS operatorui
WORKDIR /operator-ui
COPY operator-ui/package.json operator-ui/package-lock.json ./
RUN npm ci --no-fund --no-audit
COPY operator-ui/ ./
RUN npm run build

FROM ${CUDA_IMAGE} AS build
ARG MXL_REF=218ddaa0a08c12ffe75fc475ae65aa3d9eef16d7
ARG NMOS_CPP_REF=fe303849527394b03bdedc8f161f377fe458bb62

RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        build-essential cmake ninja-build git pkg-config curl zip unzip tar ca-certificates \
        bison flex autoconf automake libtool \
        libjpeg-dev libsqlite3-dev \
        libavcodec-dev libavformat-dev libavutil-dev libswscale-dev libswresample-dev \
        libboost-system-dev libboost-thread-dev libboost-chrono-dev \
        libboost-date-time-dev libboost-regex-dev libboost-random-dev \
        libboost-filesystem-dev libcpprest-dev nlohmann-json3-dev \
        libssl-dev libavahi-compat-libdnssd-dev uuid-dev \
    && rm -rf /var/lib/apt/lists/*

RUN git clone --depth 1 https://github.com/microsoft/vcpkg /opt/vcpkg \
    && /opt/vcpkg/bootstrap-vcpkg.sh -disableMetrics
ENV VCPKG_ROOT=/opt/vcpkg

RUN git init /tmp/mxl \
    && git -C /tmp/mxl remote add origin https://github.com/dmf-mxl/mxl.git \
    && git -C /tmp/mxl fetch --depth 1 origin "${MXL_REF}" \
    && git -C /tmp/mxl checkout FETCH_HEAD
COPY docker/mxl-vcpkg.json /tmp/mxl-manifest/vcpkg.json
RUN BASELINE="$(git -C /opt/vcpkg rev-parse HEAD)" \
    && sed -i "1a\\  \"builtin-baseline\": \"${BASELINE}\"," /tmp/mxl-manifest/vcpkg.json
RUN cmake -S /tmp/mxl -B /tmp/mxl/build -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE=/opt/vcpkg/scripts/buildsystems/vcpkg.cmake \
        -DVCPKG_MANIFEST_DIR=/tmp/mxl-manifest \
        -DCMAKE_BUILD_TYPE=Release \
        -DBUILD_TESTS=OFF -DBUILD_TOOLS=OFF -DBUILD_UTILS=OFF -DBUILD_DOCS=OFF \
        -DMXL_ENABLE_FABRICS_OFI=OFF \
        -DCMAKE_INSTALL_PREFIX=/opt/mxl \
    && cmake --build /tmp/mxl/build -j"$(nproc)" \
    && cmake --install /tmp/mxl/build

# GPU flows (REPLAY_GPU_FLOWS): Livemotion's mxl-gpu add-on. libmxl-gpu has no link dependencies (it loads libmxl and
# libcuda at run time) and the replay loads it at run time too; its header comes from here.
ARG MXL_GPU_REF=v0.1.0
RUN git clone --depth 1 --branch "${MXL_GPU_REF}" https://github.com/livemotionch/mxl-gpu.git /tmp/mxl-gpu \
    && cmake -S /tmp/mxl-gpu -B /tmp/mxl-gpu/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DMXL_GPU_BUILD_AGENT=OFF -DMXL_GPU_BUILD_TESTS=OFF -DCMAKE_INSTALL_PREFIX=/opt/mxl-gpu \
    && cmake --build /tmp/mxl-gpu/build \
    && cmake --install /tmp/mxl-gpu/build \
    && rm -rf /tmp/mxl-gpu

RUN git init /opt/nmos-cpp \
    && git -C /opt/nmos-cpp remote add origin https://github.com/sony/nmos-cpp.git \
    && git -C /opt/nmos-cpp fetch --depth 1 origin "${NMOS_CPP_REF}" \
    && git -C /opt/nmos-cpp checkout FETCH_HEAD

ARG ORT_VERSION
ARG RIFE_MODEL_URL
RUN mkdir -p /opt/ort/lib /opt/rife && if [ -n "${ORT_VERSION}" ]; then \
        set -eu; \
        curl -fsSL -o /tmp/ort.nupkg "https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime.gpu.linux/${ORT_VERSION}/microsoft.ml.onnxruntime.gpu.linux.${ORT_VERSION}.nupkg"; \
        mkdir -p /tmp/ort /opt/ort/include /opt/ort/lib; \
        unzip -q /tmp/ort.nupkg -d /tmp/ort; \
        cp /tmp/ort/buildTransitive/native/include/*.h /opt/ort/include/; \
        cp /tmp/ort/runtimes/linux-x64/native/libonnxruntime*.so* /opt/ort/lib/; \
        rm -rf /tmp/ort /tmp/ort.nupkg; \
        apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends p7zip-full && rm -rf /var/lib/apt/lists/*; \
        curl -fsSL -o /tmp/rife.7z "${RIFE_MODEL_URL}"; \
        7z x -o/tmp/rife /tmp/rife.7z >/dev/null; \
        cp "$(find /tmp/rife -path '*rife_v2/*.onnx' | head -n1)" /opt/rife/rife.onnx; \
        rm -rf /tmp/rife /tmp/rife.7z; \
    fi

COPY . /src
COPY --from=webui /web/dist /src/web/dist
COPY --from=operatorui /operator-ui/dist /src/operator-ui/dist
# UNIT_TESTS=0 skips the unit tests (Livemotion's image builds: build and a smoke test only).
ARG UNIT_TESTS=1
RUN cmake -S /src -B /src/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_PREFIX_PATH="/opt/mxl;/opt/mxl-gpu;/tmp/mxl/build/vcpkg_installed/x64-linux" \
        -DREPLAY_WITH_NMOS=ON -DNMOS_CPP_DIR=/opt/nmos-cpp/Development \
        -DONNXRUNTIME_ROOT=/opt/ort \
    && cmake --build /src/build -j"$(nproc)" \
    && if [ "${UNIT_TESTS}" = 1 ]; then /src/build/unit-tests; fi \
    && mkdir -p /opt/rife-bin && if [ -x /src/build/mxl-replay-rife ]; then cp /src/build/mxl-replay-rife /opt/rife-bin/; fi

FROM ${RUNTIME_IMAGE} AS runtime
ARG MXL_REF=218ddaa0a08c12ffe75fc475ae65aa3d9eef16d7
ARG ORT_VERSION
ARG TENSORRT_VERSION
ARG TENSORRT_SMS
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        ca-certificates curl libjpeg-turbo8 libsqlite3-0 \
        libavcodec60 libavformat60 libavutil58 libswscale7 libswresample4 \
        libcpprest2.10 libboost-chrono1.83.0t64 libboost-thread1.83.0 \
        libssl3t64 libavahi-compat-libdnssd1 \
    && if [ -n "${ORT_VERSION}" ] && [ -n "${TENSORRT_VERSION}" ]; then \
        DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
            libnvinfer10="${TENSORRT_VERSION}" libnvinfer-plugin10="${TENSORRT_VERSION}" libnvonnxparsers10="${TENSORRT_VERSION}"; \
        for f in /usr/lib/x86_64-linux-gnu/libnvinfer_builder_resource_*.so.*; do \
            sm="$(basename "$f" | sed -E 's/libnvinfer_builder_resource_(sm)?([a-z0-9]+)\.so.*/\2/')"; \
            case " ${TENSORRT_SMS} " in *" ${sm} "*) ;; *) rm -f "$f" ;; esac; \
        done; \
    fi \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /usr/local/cuda/targets/x86_64-linux/lib/libcudart.so* /usr/local/lib/
COPY --from=build /usr/local/cuda/targets/x86_64-linux/lib/libnvjpeg.so* /usr/local/lib/
COPY --from=build /opt/mxl/lib/ /usr/local/lib/
# libmxl-gpu (REPLAY_GPU_FLOWS), loaded at run time; without it GPU flows are off.
COPY --from=build /opt/mxl-gpu/lib/libmxl-gpu.so* /usr/local/lib/
COPY --from=build /tmp/mxl/build/vcpkg_installed/x64-linux/lib/ /usr/local/lib/
COPY --from=build /src/build/mxl-replay /usr/local/bin/mxl-replay
COPY --from=build /src/build/mxl-replay-worker /usr/local/bin/mxl-replay-worker
COPY --from=build /src/build/mxl-replay-harness /usr/local/bin/mxl-replay-harness
# The RIFE helper, ONNX Runtime and the model: only when built with ORT_VERSION (empty directories otherwise).
COPY --from=build /opt/ort/lib/ /usr/local/lib/
COPY --from=build /opt/rife/ /usr/local/share/mxl-replay/
COPY --from=build /opt/rife-bin/ /usr/local/bin/
COPY --from=mediamtx /mediamtx /usr/local/bin/mediamtx
COPY --from=mediamtx /LICENSE /usr/share/doc/mediamtx/LICENSE
# ubuntu:24.04 already owns uid/gid 1000 (user "ubuntu"), so
# `useradd --uid 1000` exits 4. Rename that account and keep the id.
RUN set -eu; \
    ldconfig; \
    if ! id replay >/dev/null 2>&1; then \
      if id 1000 >/dev/null 2>&1; then \
        existing="$(id -un 1000)"; \
        usermod --login replay --home /home/replay --move-home "$existing"; \
        if getent group "$existing" >/dev/null && ! getent group replay >/dev/null; then \
          groupmod --new-name replay "$existing"; \
        fi; \
      else \
        useradd --uid 1000 --create-home --shell /usr/sbin/nologin replay; \
      fi; \
    fi; \
    test "$(id -u replay)" = 1000; \
    test "$(id -g replay)" = 1000
USER 1000:1000
ENV NVIDIA_DRIVER_CAPABILITIES=compute,video,utility
LABEL org.opencontainers.image.source="https://github.com/LeeO86/mxl-replay" \
      org.opencontainers.image.licenses="GPL-3.0-or-later" \
      io.dmf.mxl.revision="${MXL_REF}"
# Web, NMOS; the built-in MediaMTX (REPLAY_PREVIEW_MODE=webrtc, own mode): WHEP, HLS, ICE.
EXPOSE 8150 3302 3303 8689 8688 8489/tcp 8489/udp
ENTRYPOINT ["/usr/local/bin/mxl-replay"]
