# =============================================================================
# examples/jrt_toolkit   edge streaming + tracking for jetson-rt-stack
# =============================================================================
# Everything here is SDK-free C++20: the library, every app and every test
# build with a stock compiler on the x86 dev box AND on the Jetson (aarch64).
# The encoder lives outside the process (GStreamer NVENC on the device), so no
# CUDA / ZED / Metis / GStreamer headers are needed to build or test.
#
#   cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
#   ctest --test-dir build --output-on-failure
# =============================================================================
cmake_minimum_required(VERSION 3.16)
project(jrt_toolkit VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(JRT_BUILD_APPS  "Build the apps (relay, push, sub, track, synth, stampread)" ON)
option(JRT_BUILD_TESTS "Build the unit tests" ON)
option(JRT_SANITIZE    "Build with ASan + UBSan" OFF)

# Build provenance is injected, never hardcoded (docs/JRT_TOOLKIT.md, Invariants).
execute_process(COMMAND git describe --always --dirty --tags
                WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
                OUTPUT_VARIABLE JRT_GIT_REV OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET)
if(NOT JRT_GIT_REV)
  set(JRT_GIT_REV "unknown")
endif()

set(JRT_WARN -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion)
if(JRT_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

add_library(jrt STATIC
  src/app.cpp
  src/clocksync.cpp
  src/crc.cpp
  src/gop_cache.cpp
  src/out.cpp
  src/h264.cpp
  src/json.cpp
  src/net.cpp
  src/rtp.cpp
  src/send_queue.cpp
  src/stamp.cpp
  src/stats.cpp
  src/vision_objects.cpp
  src/vision_tracker.cpp
  src/vision_yolo.cpp
  src/wire.cpp
  src/ws.cpp
)
target_include_directories(jrt PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_compile_options(jrt PRIVATE ${JRT_WARN})
target_compile_definitions(jrt PUBLIC
  JRT_VERSION="${PROJECT_VERSION}" JRT_GIT_REV="${JRT_GIT_REV}")

if(JRT_BUILD_APPS)
  foreach(app jrt-relay jrt-push jrt-sub jrt-track jrt-synth jrt-stampread)
    add_executable(${app} apps/${app}/main.cpp)
    target_link_libraries(${app} PRIVATE jrt)
    target_compile_options(${app} PRIVATE ${JRT_WARN})
  endforeach()
  install(TARGETS jrt-relay jrt-push jrt-sub jrt-track jrt-synth jrt-stampread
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
  )
  target_link_libraries(jrt_tests PRIVATE jrt)
  add_test(NAME unit COMMAND jrt_tests)
  find_program(NODE node)
  if(NODE)
    add_test(NAME web-stamp COMMAND ${NODE} ${CMAKE_SOURCE_DIR}/web/test/run.mjs)
  endif()
  if(JRT_BUILD_APPS)
    add_test(NAME e2e-loopback
             COMMAND ${CMAKE_SOURCE_DIR}/scripts/e2e_check.sh ${CMAKE_BINARY_DIR})
    set_tests_properties(e2e-loopback PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
  endif()
endif()
