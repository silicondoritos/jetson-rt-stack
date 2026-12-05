# =============================================================================
# examples/wildguard   events, questions, verification and LoRa alerts on top of jrt_toolkit
#
#   make             # this help
#   make demo        # 28 days of synthetic history, then the example questions
#   make test        # unit tests (no network, no models)
#   make e2e         # with the real jrt_toolkit binaries: synth -> track -> wildguard (+ relay, x264)
# =============================================================================
SHELL := /bin/bash
.DEFAULT_GOAL := help
PY    ?= python3
SITE  ?= site.example.toml
JRT   ?= ../jrt_toolkit

.PHONY: help demo test e2e run ask airtime lora-sim

help: ## This list
	@grep -E '^[a-z-]+:.*## ' $(MAKEFILE_LIST) | awk -F':.*## ' '{printf "  \033[1m%-10s\033[0m %s\n", $$1, $$2}'

demo: ## Synthetic history + the example questions (no camera, no model)
	$(PY) -m wildguard demo

test: ## Unit tests
	$(PY) -m unittest discover -s tests -p 'test_wildguard.py' -v

e2e: ## End to end with jrt-synth, jrt-track, jrt-relay, jrt-push (builds them if needed)
	@[ -x $(JRT)/build/jrt-track ] || $(MAKE) -C $(JRT) build
	JRT_BIN=$(abspath $(JRT))/build $(PY) -m unittest tests.test_e2e -v

run: ## The service: make run SITE=site.toml
	$(PY) -m wildguard run $(SITE) --http 127.0.0.1:8090

ask: ## make ask Q="how many vehicles in sector 4 this week compared to last?"
	$(PY) -m wildguard ask $(SITE) "$(Q)"

airtime: ## LoRa airtime per spreading factor for a 40-byte message
	$(PY) -m wildguard airtime --bytes 40

lora-sim: ## Print what `run` sends when [lora] transport = "udp://127.0.0.1:9700"
	$(PY) -m wildguard lora-sim -v
