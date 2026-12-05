#!/usr/bin/env bash
# =============================================================================
# scripts/jetson_verify.sh   build + test THIS worktree on the Jetson, print real output
# =============================================================================
#   JETSON=user@10.0.0.5 scripts/jetson_verify.sh
#
# rsyncs the tree (no build dirs) to ~/jrt_toolkit on the board, builds
# Release on aarch64 and runs ctest there. Exit codes: 0 pass, 1 build/test
# failure, 2 board unreachable. Per the example's invariants (docs/JRT_TOOLKIT.md), a "passes on the Jetson"
# claim needs this script's actual output; exit 2 means BLOCKED, not passed.
# =============================================================================
set -uo pipefail
JETSON=${JETSON:?set JETSON=user@host}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
REMOTE_DIR=${REMOTE_DIR:-jrt_toolkit}
if ! ssh -o BatchMode=yes -o ConnectTimeout=5 "$JETSON" true 2>/dev/null; then
  echo "BLOCKED: $JETSON unreachable over ssh"; exit 2
fi
rsync -az --delete --exclude 'build*/' --exclude 'bench/' --exclude '.git/' "$ROOT/" "$JETSON:$REMOTE_DIR/" || exit 2
ssh "$JETSON" bash -s -- "$REMOTE_DIR" <<'EOF'
set -e
cd "$1"
echo "== $(uname -m) $(cat /etc/nv_tegra_release 2>/dev/null | head -1)"
echo "== kernel $(uname -r) $(uname -v | grep -o PREEMPT_RT || echo '(not PREEMPT_RT)')"
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build build -j"$(nproc)" 2>&1 | tail -3
ctest --test-dir build --output-on-failure
EOF
