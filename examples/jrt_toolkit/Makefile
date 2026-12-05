# =============================================================================
# examples/jrt_toolkit   one entry point so you don't have to remember flags
#
#   make             # this help
#   make build       # Release build of the library, apps and tests
#   make test        # unit + web + end-to-end loopback tests
#   make demo        # whole pipeline on this machine -> http://localhost:8080/?measure
#
# ON THE JETSON:     make build && make device RELAY=<relay-host>:7000 SRC=argus
# FROM A LAPTOP:     make jetson-verify JETSON=user@host   (build + test on the board)
# ANYWHERE:          make relay   (run the relay; put it on a VM for remote viewers)
#
# Tunables on the command line, e.g.  make device SRC=v4l2 W=1920 H=1080 KBPS=8000 CPU=3 RT=50
# =============================================================================
SHELL := /bin/bash
.DEFAULT_GOAL := help

BUILD   ?= build
TYPE    ?= Release
JOBS    ?= $(shell nproc 2>/dev/null || sysctl -n hw.ncpu)
RELAY   ?= 127.0.0.1:7000
SRC     ?= test
SECS    ?= 30

.PHONY: help build debug sanitize tsan test unit bench scale browser-check demo relay device jetson-verify install clean

help: ## This list
	@grep -E '^[a-z-]+:.*## ' $(MAKEFILE_LIST) | awk -F':.*## ' '{printf "  \033[1m%-15s\033[0m %s\n", $$1, $$2}'

build: ## Release build (library, apps, tests) into ./build
	cmake -S . -B $(BUILD) -DCMAKE_BUILD_TYPE=$(TYPE) >/dev/null
	cmake --build $(BUILD) -j$(JOBS)

debug: ## Debug build into ./build-debug
	$(MAKE) build BUILD=build-debug TYPE=Debug

sanitize: ## ASan + UBSan build into ./build-asan and run all tests
	cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DJRT_SANITIZE=ON >/dev/null
	cmake --build build-asan -j$(JOBS)
	ctest --test-dir build-asan --output-on-failure

tsan: ## ThreadSanitizer build into ./build-tsan and run all tests
	cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DJRT_TSAN=ON >/dev/null
	cmake --build build-tsan -j$(JOBS)
	TSAN_OPTIONS=halt_on_error=1 ctest --test-dir build-tsan --output-on-failure -E scale

test: build ## All tests: unit, web, loopback, CMAF, live relay (HLS/DASH/recording), scale
	ctest --test-dir $(BUILD) --output-on-failure

unit: build ## Unit tests only (fast)
	$(BUILD)/jrt_tests

bench: build ## Loopback latency benchmark (SECS=30) -> bench/*.json
	scripts/loopback_bench.sh $(BUILD) $(SECS)

scale: build ## Many cameras through one relay (STREAMS=80 VIEWERS=2 SECS=30 RECORD=1)
	scripts/scale_bench.sh $(BUILD)

browser-check: ## Headless Chrome against a running relay (start `make demo` first)
	python3 scripts/browser_check.py --secs 15 --screenshot bench/viewer.png

demo: build ## Whole pipeline on this machine, no camera needed (CAMERAS=N RECORD=DIR)
	BIN=$(BUILD) scripts/demo.sh

relay: build ## Run the relay (ports 7000 ingest, 7001 sub, 8080 viewer)
	$(BUILD)/jrt-relay --web web $(EXTRA)

device: build ## [jetson] Camera -> NVENC -> jrt-push -> RELAY (SRC=test|argus|v4l2|synth|custom)
	BIN=$(BUILD) RELAY=$(RELAY) SRC=$(SRC) scripts/jetson_capture.sh

jetson-verify: ## [laptop] rsync + build + test on JETSON=user@host, print the real output
	scripts/jetson_verify.sh

install: build ## Install binaries + viewer under PREFIX (/usr/local)
	cmake --install $(BUILD) --prefix $(or $(PREFIX),/usr/local)

clean: ## Remove build directories
	rm -rf build build-debug build-asan build-tsan build-gcc build-release
