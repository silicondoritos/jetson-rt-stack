#!/bin/bash
# scripts/setup_dmabuf_trace.sh   arm ftrace for dma_buf zero-copy verification.
#
# Degrades gracefully on the production kernel: 01_extract_and_patch.sh strips
# CONFIG_FUNCTION_TRACER / FUNCTION_GRAPH_TRACER / DYNAMIC_FTRACE, so the
# function_graph tracer (and set_ftrace_filter / set_graph_function) are absent
# there. The script then arms only the tracepoint events the kernel exposes;
# check_dmabuf_invariants.py reads only those events. It still fails (clearly)
# if no tracing interface or none of the events exist.
set -euo pipefail
T=/sys/kernel/debug/tracing
if ! sudo test -f "$T/trace"; then
    if sudo test -f /sys/kernel/tracing/trace; then
        T=/sys/kernel/tracing
    else
        echo "[!] No ftrace interface ($T or /sys/kernel/tracing): kernel built without" >&2
        echo "    CONFIG_TRACING, or debugfs/tracefs not mounted. Nothing to arm." >&2
        exit 1
    fi
fi
tfile() { sudo test -f "$T/$1"; }

echo 0     | sudo tee "$T/tracing_on" >/dev/null
if tfile current_tracer; then echo nop | sudo tee "$T/current_tracer" >/dev/null; fi
echo       | sudo tee "$T/set_event" >/dev/null
if tfile set_ftrace_filter; then echo | sudo tee "$T/set_ftrace_filter" >/dev/null; fi

# --- Tracepoint events: enable only those this kernel exposes ---------------
# (an unknown name makes the whole set_event write fail with EINVAL)
AVAIL_EVENTS="$(sudo cat "$T/available_events" 2>/dev/null || true)"
WANT_EVENTS="dma_fence:dma_fence_init
dma_fence:dma_fence_emit
dma_fence:dma_fence_signaled
dma_fence:dma_fence_wait_start
dma_fence:dma_fence_wait_end
dma_fence:dma_fence_destroy
axl:axl_dmabuf_import
axl:axl_dmabuf_release"
ARMED_EVENTS=""
for ev in $WANT_EVENTS; do
    if grep -qxF "$ev" <<<"$AVAIL_EVENTS"; then   # here-string: no SIGPIPE under pipefail
        ARMED_EVENTS="${ARMED_EVENTS}${ev}
"
    else
        echo "[i] event $ev not available on this kernel; skipped"
    fi
done
if [ -n "$ARMED_EVENTS" ]; then
    printf '%s' "$ARMED_EVENTS" | sudo tee "$T/set_event" >/dev/null
fi

# --- function_graph on the dma_buf entry points (measurement kernels only) ---
GRAPH=0
AVAIL_TRACERS="$(sudo cat "$T/available_tracers" 2>/dev/null || true)"
if grep -qw function_graph <<<"$AVAIL_TRACERS" && tfile set_graph_function; then
    echo function_graph | sudo tee "$T/current_tracer" >/dev/null
    sudo tee "$T/set_graph_function" >/dev/null <<'EOF' || echo "[i] some dma_buf_* functions not traceable; graph filter may be partial"
dma_buf_attach
dma_buf_detach
dma_buf_map_attachment
dma_buf_unmap_attachment
dma_buf_export
dma_buf_fd
EOF
    GRAPH=1
else
    echo "[i] function_graph tracer not available (production kernel builds without"
    echo "    CONFIG_FUNCTION_TRACER/FUNCTION_GRAPH_TRACER). Falling back to event"
    echo "    tracing only: no dma_buf_attach/map call graph in the trace. Use a"
    echo "    measurement build with the function tracers re-enabled for that."
fi

if [ -z "$ARMED_EVENTS" ] && [ "$GRAPH" = "0" ]; then
    echo "[!] None of the dma_fence/axl events and no function_graph tracer: nothing to trace." >&2
    exit 1
fi

echo 16384 | sudo tee "$T/buffer_size_kb" >/dev/null
echo 1     | sudo tee "$T/tracing_on" >/dev/null
echo "Trace armed ($T). Run workload, then: scripts/stop_dmabuf_trace.sh <output_file>"
