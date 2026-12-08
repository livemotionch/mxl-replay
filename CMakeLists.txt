cmake_minimum_required(VERSION 3.24)
project(mxl-replay VERSION 1.8.7 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(REPLAY_BUILD_TESTS "Build unit tests" ON)
option(REPLAY_WITH_NMOS "Link Sony nmos-cpp" OFF)
set(NMOS_CPP_DIR "" CACHE PATH "Path to sony/nmos-cpp Development/")
# The multiview's overlays (docs/plans/multiview.md §3) with Blend2D and DejaVu Sans, as mxl-multiviewer does;
# OFF draws them with the 8×8 bitmap font.
option(REPLAY_WITH_BLEND2D "Rasterise the multiview overlays with Blend2D" ON)

if(REPLAY_WITH_BLEND2D)
    # Offline: -DFETCHCONTENT_SOURCE_DIR_BLEND2D_SRC=<an unpacked blend2d-0.21.2> builds from there (README, Build).
    include(FetchContent)
    FetchContent_Declare(blend2d_src
        URL https://blend2d.com/download/blend2d-0.21.2.tar.gz
        URL_HASH SHA256=234ba57a64153c96885a6271f15fdcf6c594ac8cb03adaad19abb8d3b2b533fa
    )
    set(BLEND2D_STATIC ON CACHE BOOL "" FORCE)
    set(BLEND2D_TEST OFF CACHE BOOL "" FORCE)
    set(BLEND2D_DEMOS OFF CACHE BOOL "" FORCE)
    set(BLEND2D_NO_INSTALL ON CACHE BOOL "" FORCE)
    set(BLEND2D_NO_JIT_LOGGING ON CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(blend2d_src)
endif()

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(JPEG REQUIRED IMPORTED_TARGET libjpeg)
pkg_check_modules(SQLITE REQUIRED IMPORTED_TARGET sqlite3)
pkg_check_modules(AV REQUIRED IMPORTED_TARGET libavcodec libavformat libavutil libswscale libswresample)

# The pieces without the engine, MXL or NMOS: utilities, the picture codecs, the HTTP server and metrics. The render
# worker (mxl-replay-worker) links only these; replay-core links them too.
add_library(replay-media STATIC
    src/util/sha1.cpp
    src/util/sha256.cpp
    src/util/uuid.cpp
    src/util/logging.cpp
    src/util/json.cpp
    src/media/timebase.cpp
    src/media/format.cpp
    src/media/v210.cpp
    src/media/jpeg.cpp
    src/media/picture.cpp
    src/media/vmx.cpp
    src/ops/httpserver.cpp
    src/ops/metrics.cpp
    src/ops/httpclient.cpp
    src/ops/workerclient.cpp
    src/worker/protocol.cpp
    src/app/rife_worker.cpp
)
target_include_directories(replay-media PUBLIC src third_party)
target_link_libraries(replay-media PUBLIC Threads::Threads PkgConfig::JPEG ${CMAKE_DL_LIBS})
target_compile_options(replay-media PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)

# The clip exporter (FFmpeg) and what it needs on the GPU (the flow and nvJPEG code, the CUDA kernels when the
# toolkit is there). The worker links it for export jobs without the engine; replay-core links it too.
add_library(replay-export STATIC
    src/media/mosaic.cpp
    src/flow/dis.cpp
    src/flow/cuda_flow.cpp
    src/flow/ofa.cpp
    src/ops/exporter.cpp
)
target_include_directories(replay-export PUBLIC src third_party)
target_link_libraries(replay-export PUBLIC replay-media Threads::Threads PkgConfig::AV ${CMAKE_DL_LIBS})
target_compile_options(replay-export PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)

add_library(replay-core STATIC
    src/media/audio.cpp
    src/media/anc.cpp
    src/media/scale.cpp
    src/media/convert.cpp
    src/media/overlay.cpp
    src/record/hfr.cpp
    src/record/ring.cpp
    src/playout/scheduler.cpp
    src/playout/decodeahead.cpp
    src/playout/flowahead.cpp
    src/playout/readahead.cpp
    src/playout/shotbox.cpp
    src/playout/transition.cpp
    src/playout/multiview.cpp
    src/tally/tsl.cpp
    src/tally/state.cpp
    src/library/catalog.cpp
    src/library/tags.cpp
    src/config/config.cpp
    src/control/operators.cpp
    src/domain/scan.cpp
    src/nmos/ids.cpp
    src/ops/api.cpp
    src/ops/preview.cpp
    src/ops/publisher.cpp
    src/ops/child.cpp
    src/app/engine.cpp
    src/app/jobpolicy.cpp
    src/app/workers.cpp
    src/app/remoterender.cpp
    src/app/remoteexport.cpp
    src/app/composer.cpp
    src/app/operator_mosaic.cpp
    src/app/mosaic_output.cpp
    src/mxl/io.cpp
    src/mxl/gpu_flows.cpp
    src/nmos/node.cpp
)
target_include_directories(replay-core PUBLIC src third_party)
# GPU flows (REPLAY_GPU_FLOWS): libmxl-gpu (https://github.com/livemotionch/mxl-gpu) is loaded at run time, never
# linked. Its C API header comes from an installed mxl-gpu (the image builds 0.1.0 into /opt/mxl-gpu) or, without
# one, from third_party/mxl-gpu (the same 0.1.0 header, MIT).
find_package(mxl-gpu 0.1 CONFIG QUIET)
if(TARGET mxl-gpu::mxl-gpu)
    get_target_property(MXL_GPU_INCLUDE_DIRS mxl-gpu::mxl-gpu INTERFACE_INCLUDE_DIRECTORIES)
    message(STATUS "mxl-replay: mxl-gpu ${mxl-gpu_VERSION} headers from ${MXL_GPU_INCLUDE_DIRS} (the library is loaded at run time)")
else()
    set(MXL_GPU_INCLUDE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/third_party/mxl-gpu/include)
    message(STATUS "mxl-replay: mxl-gpu headers from third_party (the library is loaded at run time)")
endif()
set_source_files_properties(src/mxl/gpu_flows.cpp PROPERTIES INCLUDE_DIRECTORIES "${MXL_GPU_INCLUDE_DIRS}")
target_link_libraries(replay-core PUBLIC replay-export replay-media Threads::Threads PkgConfig::JPEG PkgConfig::SQLITE PkgConfig::AV ${CMAKE_DL_LIBS})
target_compile_options(replay-core PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
if(REPLAY_WITH_BLEND2D)
    set(DEJAVU_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/media/dejavu_sans.hpp)
    add_custom_command(
        OUTPUT ${DEJAVU_HEADER}
        COMMAND ${CMAKE_COMMAND}
                -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/third_party/dejavu/DejaVuSans.ttf
                -DOUTPUT=${DEJAVU_HEADER}
                -DNAMESPACE=replay::font
                -DVAR=dejavuSans
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedBytes.cmake
        DEPENDS third_party/dejavu/DejaVuSans.ttf cmake/EmbedBytes.cmake
        COMMENT "Embedding DejaVu Sans"
        VERBATIM
    )
    set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/src/media/overlay.cpp PROPERTIES OBJECT_DEPENDS "${DEJAVU_HEADER}")
    target_include_directories(replay-core PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
    target_link_libraries(replay-core PUBLIC blend2d::blend2d)
    target_compile_definitions(replay-core PUBLIC REPLAY_WITH_BLEND2D=1)
endif()

# VMX (Open Media Transport's codec, third_party/libvmx) as the stored picture codec, REPLAY_CODEC=vmx.
# Like upstream's Linux build, it is compiled for AVX2 + BMI; vmxAvailable() checks the CPU at run time.
option(REPLAY_WITH_VMX "Build the VMX picture codec (x86-64)" ON)
if(REPLAY_WITH_VMX AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64")
    add_library(vmx STATIC
        third_party/libvmx/src/vmxcodec.cpp
        third_party/libvmx/src/vmxcodec_x86.cpp
        third_party/libvmx/src/vmxcodec_avx2.cpp
    )
    target_include_directories(vmx PUBLIC third_party/libvmx/src)
    set_target_properties(vmx PROPERTIES CXX_STANDARD 17 POSITION_INDEPENDENT_CODE ON)
    target_compile_options(vmx PRIVATE -O3 -mavx2 -mbmi -mlzcnt -w -include ${CMAKE_CURRENT_SOURCE_DIR}/third_party/libvmx/vmx_gcc.h)
    target_link_libraries(vmx PUBLIC Threads::Threads)
    target_link_libraries(replay-media PUBLIC vmx)
    target_compile_definitions(replay-media PUBLIC REPLAY_WITH_VMX=1)
    # libvmx alone, without the replay's conversions (docs/benchmarks).
    add_executable(vmx-probe tests/bench/vmx_probe.cpp)
    target_link_libraries(vmx-probe PRIVATE vmx)
endif()

# One binary: nvcc + nvJPEG when the toolkit is installed, CPU fallback when it is not.
# sm_61 (Pascal: GTX 1080 Ti, P4000), sm_75 (Turing), sm_86 (A4000), sm_89 (L4).
# Without a matching kernel the optical flow fails on that GPU and every
# interpolated grain is blended. CUDA 12 is the last toolkit that builds sm_61.
# 89 without -real also embeds PTX, so newer GPUs JIT-compile the kernels.
# The runtime image does not ship a driver; the NVIDIA container toolkit injects
# libcuda at start.
set(REPLAY_CUDA_ARCHITECTURES "61-real;75-real;86-real;89" CACHE STRING "CUDA architectures of the replay's kernels")
find_package(CUDAToolkit QUIET)
if(CUDAToolkit_FOUND)
    set(CMAKE_CUDA_ARCHITECTURES ${REPLAY_CUDA_ARCHITECTURES})
    enable_language(CUDA)
    target_sources(replay-export PRIVATE src/flow/dis_cuda.cu)
    set_target_properties(replay-export PROPERTIES CUDA_ARCHITECTURES "${REPLAY_CUDA_ARCHITECTURES}" CUDA_STANDARD 20 CUDA_STANDARD_REQUIRED ON)
    target_link_libraries(replay-export PUBLIC CUDA::cudart CUDA::nvjpeg ${CMAKE_DL_LIBS})
    # NVIDIA Optical Flow SDK interface headers (BSD-3-Clause), loaded at run time from the driver.
    target_include_directories(replay-export PRIVATE third_party/nvof)
    target_include_directories(replay-core PRIVATE third_party/nvof)
    # PUBLIC: replay-core and the worker see them through replay-export.
    target_compile_definitions(replay-export PUBLIC REPLAY_WITH_CUDA=1 REPLAY_WITH_NVJPEG=1)
endif()

# The RIFE helper for clip renders (render ahead): built when ONNX Runtime is there
# (-DONNXRUNTIME_ROOT=<dir with include/ and lib/>, the Dockerfile's ORT_VERSION).
set(ONNXRUNTIME_ROOT "" CACHE PATH "ONNX Runtime (GPU) with include/ and lib/")
if(CUDAToolkit_FOUND AND ONNXRUNTIME_ROOT AND EXISTS ${ONNXRUNTIME_ROOT}/include/onnxruntime_cxx_api.h)
    add_executable(mxl-replay-rife src/tools/rife_main.cpp src/tools/rife_cuda.cu)
    set_target_properties(mxl-replay-rife PROPERTIES CUDA_ARCHITECTURES "${REPLAY_CUDA_ARCHITECTURES}" CUDA_STANDARD 20 CUDA_STANDARD_REQUIRED ON)
    target_include_directories(mxl-replay-rife PRIVATE ${ONNXRUNTIME_ROOT}/include)
    target_link_libraries(mxl-replay-rife PRIVATE replay-core ${ONNXRUNTIME_ROOT}/lib/libonnxruntime.so)
    set_target_properties(mxl-replay-rife PROPERTIES BUILD_RPATH ${ONNXRUNTIME_ROOT}/lib INSTALL_RPATH /usr/local/lib)
endif()

# The render and export worker (docs/plans/remote-workers.md, docs/worker-protocol.md): replay-media and
# replay-export only, no engine, MXL or NMOS.
add_executable(mxl-replay-worker src/worker/main.cpp src/worker/worker.cpp src/worker/exportjob.cpp)
target_link_libraries(mxl-replay-worker PRIVATE replay-export replay-media)
target_compile_options(mxl-replay-worker PRIVATE -Wall -Wextra -Wno-unused-parameter)

if(REPLAY_BUILD_TESTS)
    enable_testing()
    add_executable(unit-tests
        tests/unit/test_main.cpp
        tests/unit/test_replay.cpp
        tests/unit/test_preview.cpp
        tests/unit/test_flowahead.cpp
        tests/unit/test_tally.cpp
        tests/unit/test_transitions.cpp
        tests/unit/test_interlaced.cpp
        tests/unit/test_upload_rate.cpp
        tests/unit/test_config_file.cpp
        tests/unit/test_gpu_flows.cpp
        tests/unit/test_upload_stream.cpp
        tests/unit/test_readahead.cpp
        tests/unit/test_decodeahead.cpp
        tests/unit/test_vmx.cpp
        tests/unit/test_blend.cpp
        tests/unit/test_operators.cpp
        tests/unit/test_multiview.cpp
        tests/unit/test_composer.cpp
        tests/unit/test_jobs.cpp
        tests/unit/test_worker.cpp
        tests/unit/test_workerclient.cpp
        tests/unit/test_remoteexport.cpp
        tests/unit/test_rife_worker.cpp
        src/worker/worker.cpp
        src/worker/exportjob.cpp
    )
    target_link_libraries(unit-tests PRIVATE replay-core)
    target_compile_options(unit-tests PRIVATE -Wall -Wextra -Wno-unused-parameter)
    add_test(NAME unit-tests COMMAND unit-tests)
endif()

# Encode and decode speed, size and PSNR of the picture codecs on real pictures (docs/benchmarks).
add_executable(mxl-replay-codec-bench tests/bench/codec_bench.cpp)
target_link_libraries(mxl-replay-codec-bench PRIVATE replay-core)
# The codecs' encode with many cameras encoding at once (docs/benchmarks).
add_executable(mxl-replay-encode-scale tests/bench/encode_scale.cpp)
target_link_libraries(mxl-replay-encode-scale PRIVATE replay-core)
if(TARGET vmx)
    # A paced VMX encode against a flat-out one (docs/benchmarks).
    add_executable(vmx-pace tests/bench/vmx_pace.cpp)
    target_link_libraries(vmx-pace PRIVATE replay-core)
endif()
# The replay buffer's storage with many cameras, with and without the write queue (IMPLEMENTATION_PLAN.md 78).
add_executable(mxl-replay-ring-bench tests/bench/ring_bench.cpp)
target_link_libraries(mxl-replay-ring-bench PRIVATE replay-core)
# Where a CPU slow-motion blend grain spends its time, before and after the v210 blend (docs/benchmarks).
add_executable(mxl-replay-blend-bench tests/bench/blend_bench.cpp)
target_link_libraries(mxl-replay-blend-bench PRIVATE replay-core)

find_package(mxl CONFIG QUIET)
set(REPLAY_UI_SOURCE "")
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/web/dist/index.html)
    set(WEBUI_GENERATED ${CMAKE_CURRENT_BINARY_DIR}/generated/ops/webui_generated.hpp)
    add_custom_command(
        OUTPUT ${WEBUI_GENERATED}
        COMMAND ${CMAKE_COMMAND} -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/web/dist/index.html -DOUTPUT=${WEBUI_GENERATED} -DVAR=indexHtml
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedFile.cmake
        DEPENDS web/dist/index.html cmake/EmbedFile.cmake
        COMMENT "Embedding web UI"
    )
    set(REPLAY_UI_SOURCE ${WEBUI_GENERATED})
endif()
# The LSM operator screen (operator-ui/, served at /operator), embedded the same way when it was built.
set(REPLAY_OPERATOR_UI_SOURCE "")
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/operator-ui/dist/index.html)
    set(OPERATOR_UI_GENERATED ${CMAKE_CURRENT_BINARY_DIR}/generated/ops/operator_ui_generated.hpp)
    add_custom_command(
        OUTPUT ${OPERATOR_UI_GENERATED}
        COMMAND ${CMAKE_COMMAND} -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/operator-ui/dist/index.html -DOUTPUT=${OPERATOR_UI_GENERATED} -DVAR=operatorHtml
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedFile.cmake
        DEPENDS operator-ui/dist/index.html cmake/EmbedFile.cmake
        COMMENT "Embedding the operator screen"
    )
    set(REPLAY_OPERATOR_UI_SOURCE ${OPERATOR_UI_GENERATED})
endif()

add_executable(mxl-replay src/main.cpp ${REPLAY_UI_SOURCE} ${REPLAY_OPERATOR_UI_SOURCE})
target_link_libraries(mxl-replay PRIVATE replay-core)
target_compile_options(mxl-replay PRIVATE -Wall -Wextra -Wno-unused-parameter)
if(REPLAY_UI_SOURCE)
    target_compile_definitions(mxl-replay PRIVATE REPLAY_HAS_UI=1)
    target_include_directories(mxl-replay PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
endif()
if(REPLAY_OPERATOR_UI_SOURCE)
    target_compile_definitions(mxl-replay PRIVATE REPLAY_HAS_OPERATOR_UI=1)
    target_include_directories(mxl-replay PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
endif()
if(mxl_FOUND)
    target_compile_definitions(replay-core PUBLIC REPLAY_WITH_MXL=1)
    target_link_libraries(replay-core PUBLIC mxl::mxl)
endif()
if(REPLAY_WITH_NMOS)
    if(NOT NMOS_CPP_DIR)
        message(FATAL_ERROR "REPLAY_WITH_NMOS=ON requires -DNMOS_CPP_DIR")
    endif()
    set(NMOS_CPP_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(NMOS_CPP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(NMOS_CPP_USE_SUPPLIED_JSON_SCHEMA_VALIDATOR ON CACHE BOOL "" FORCE)
    set(NMOS_CPP_USE_SUPPLIED_JWT_CPP ON CACHE BOOL "" FORCE)
    set(CMAKE_CXX_STANDARD 17)
    add_subdirectory(${NMOS_CPP_DIR} ${CMAKE_BINARY_DIR}/nmos-cpp EXCLUDE_FROM_ALL)
    set(CMAKE_CXX_STANDARD 20)
    target_compile_definitions(replay-core PUBLIC REPLAY_WITH_NMOS=1)
    target_link_libraries(replay-core PUBLIC nmos-cpp::nmos-cpp)
    target_sources(replay-core PRIVATE src/nmos/tally_receivers.cpp)
    if(TARGET unit-tests)
        target_sources(unit-tests PRIVATE tests/unit/test_tally_is07.cpp)
    endif()
    set_source_files_properties(src/nmos/node.cpp src/nmos/tally_receivers.cpp tests/unit/test_tally_is07.cpp PROPERTIES
        CXX_STANDARD 17
        CXX_STANDARD_REQUIRED ON
        COMPILE_OPTIONS "-w")
endif()

add_executable(mxl-replay-harness tests/harness/harness.cpp)
target_link_libraries(mxl-replay-harness PRIVATE replay-core)
target_compile_features(mxl-replay-harness PRIVATE cxx_std_20)
