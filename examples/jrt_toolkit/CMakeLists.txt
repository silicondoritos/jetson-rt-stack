# =============================================================================
# examples/jrt_toolkit   edge streaming + tracking for jetson-rt-stack
# =============================================================================
# Everything here is SDK-free C++23: the library, every app and every test
# build with a stock compiler on the x86 dev box, on the Jetson (aarch64) and
# on macOS (the relay's loop is epoll on Linux, kqueue elsewhere).
# The encoder lives outside the process (GStreamer NVENC on the device), so no
# CUDA / ZED / Metis / GStreamer headers are needed to build or test.
#
#   cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
#   ctest --test-dir build --output-on-failure
#   -DJRT_SANITIZE=ON  ASan + UBSan      -DJRT_TSAN=ON  ThreadSanitizer
# =============================================================================
cmake_minimum_required(VERSION 3.16)
project(jrt_toolkit VERSION 0.1.0 LANGUAGES CXX)

if(NOT DEFINED CMAKE_CXX_STANDARD)   # overridable: -DCMAKE_CXX_STANDARD=26
  set(CMAKE_CXX_STANDARD 23)
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(JRT_BUILD_APPS  "Build the apps (relay, push, sub, track, synth, stampread, mux, load)" ON)
option(JRT_BUILD_TESTS "Build the unit tests" ON)
option(JRT_SANITIZE    "Build with ASan + UBSan" OFF)
option(JRT_TSAN        "Build with ThreadSanitizer" OFF)
find_package(Threads REQUIRED)

# Build provenance is injected, never hardcoded (docs/JRT_TOOLKIT.md, Invariants).
execute_process(COMMAND git describe --always --dirty --tags
                WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
                OUTPUT_VARIABLE JRT_GIT_REV OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET)
if(NOT JRT_GIT_REV)
  set(JRT_GIT_REV "unknown")
endif()

set(JRT_WARN -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  # GCC on aarch64 notes an ABI change from GCC 10 for std::pair<double, double>; nothing here crosses
  # an ABI boundary built by GCC < 10, so the note is noise.
  list(APPEND JRT_WARN -Wno-psabi)
endif()
if(JRT_SANITIZE AND JRT_TSAN)
  message(FATAL_ERROR "ASan and TSan cannot be combined; pick one")
endif()
if(JRT_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()
if(JRT_TSAN)
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
  add_link_options(-fsanitize=thread)
endif()

add_library(jrt STATIC
  src/app.cpp
  src/clocksync.cpp
  src/crc.cpp
  src/gop_cache.cpp
  src/out.cpp
  src/recorder.cpp
  src/cmaf.cpp
  src/fmp4.cpp
  src/h264.cpp
  src/http.cpp
  src/poller.cpp
  src/json.cpp
  src/net.cpp
  src/rtp.cpp
  src/rtsp.cpp
  src/send_queue.cpp
  src/stamp.cpp
  src/stats.cpp
  src/vision_objects.cpp
  src/vision_tracker.cpp
  src/vision_yolo.cpp
  src/webrtc.cpp
  src/webrtc_crypto.cpp
  src/webrtc_hub.cpp
  src/wire.cpp
  src/ws.cpp
)
target_include_directories(jrt PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(jrt PUBLIC Threads::Threads)
target_compile_options(jrt PRIVATE ${JRT_WARN})
target_compile_definitions(jrt PUBLIC
  JRT_VERSION="${PROJECT_VERSION}" JRT_GIT_REV="${JRT_GIT_REV}")

# WebRTC egress needs DTLS-SRTP, the one optional dependency (webrtc_crypto.hpp).
# Without OpenSSL 3+ everything else builds and runs; the relay answers WHEP with 501.
option(JRT_WEBRTC "WebRTC (WHEP) egress from the relay; needs OpenSSL >= 3" ON)
if(JRT_WEBRTC)
  find_package(OpenSSL 3.0 QUIET)
  if(OpenSSL_FOUND)
    target_link_libraries(jrt PUBLIC OpenSSL::SSL OpenSSL::Crypto)
    target_compile_definitions(jrt PUBLIC JRT_HAVE_OPENSSL=1)
    message(STATUS "WebRTC egress: on (OpenSSL ${OPENSSL_VERSION})")
  else()
    message(STATUS "WebRTC egress: off (OpenSSL >= 3 not found)")
  endif()
endif()

if(JRT_BUILD_APPS)
  foreach(app jrt-relay jrt-push jrt-sub jrt-track jrt-synth jrt-stampread jrt-mux jrt-load)
    add_executable(${app} apps/${app}/main.cpp)
    target_link_libraries(${app} PRIVATE jrt)
    target_compile_options(${app} PRIVATE ${JRT_WARN})
  endforeach()
  install(TARGETS jrt-relay jrt-push jrt-sub jrt-track jrt-synth jrt-stampread jrt-mux
          RUNTIME DESTINATION bin)
  install(DIRECTORY web/ DESTINATION share/jrt/web
          PATTERN "test" EXCLUDE)
  install(FILES data/coco80.txt DESTINATION share/jrt)
endif()

if(JRT_BUILD_TESTS)
  enable_testing()
  add_executable(jrt_tests
    tests/main.cpp
    tests/test_wire.cpp
    tests/test_h264_rtp.cpp
    tests/test_queue.cpp
    tests/test_stats_sync.cpp
    tests/test_ws_json.cpp
    tests/test_stamp.cpp
    tests/test_vision.cpp
    tests/test_out.cpp
    tests/test_fuzz.cpp
    tests/test_mpsc.cpp
    tests/test_fmp4.cpp
    tests/test_cmaf.cpp
    tests/test_http.cpp
    tests/test_recorder.cpp
    tests/test_rtsp.cpp
    tests/test_webrtc.cpp
  )
  target_link_libraries(jrt_tests PRIVATE jrt)
  target_compile_options(jrt_tests PRIVATE ${JRT_WARN})
  add_test(NAME unit COMMAND jrt_tests)
  find_program(NODE node)
  if(NODE)
    add_test(NAME web-stamp COMMAND ${NODE} ${CMAKE_SOURCE_DIR}/web/test/run.mjs)
  endif()
  if(JRT_BUILD_APPS)
    add_test(NAME e2e-loopback
             COMMAND ${CMAKE_SOURCE_DIR}/scripts/e2e_check.sh ${CMAKE_BINARY_DIR})
    set_tests_properties(e2e-loopback PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    add_test(NAME cmaf COMMAND ${CMAKE_SOURCE_DIR}/scripts/cmaf_check.sh ${CMAKE_BINARY_DIR})
    set_tests_properties(cmaf PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    add_test(NAME live COMMAND ${CMAKE_SOURCE_DIR}/scripts/live_check.sh ${CMAKE_BINARY_DIR})
    set_tests_properties(live PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    add_test(NAME rtsp COMMAND ${CMAKE_SOURCE_DIR}/scripts/rtsp_check.sh ${CMAKE_BINARY_DIR})
    set_tests_properties(rtsp PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    add_test(NAME webrtc COMMAND ${CMAKE_SOURCE_DIR}/scripts/webrtc_check.sh ${CMAKE_BINARY_DIR})
    set_tests_properties(webrtc PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    add_test(NAME scale COMMAND ${CMAKE_COMMAND} -E env STREAMS=32 VIEWERS=2 SECS=6 SIZE=640x360 BITRATE=1M
             OUT=${CMAKE_BINARY_DIR}/scale_bench.json ${CMAKE_SOURCE_DIR}/scripts/scale_bench.sh ${CMAKE_BINARY_DIR})
    set_tests_properties(scale PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
  endif()
endif()
