#!/usr/bin/env bash
# Generate Swift stubs from IDL.
# Prefer: `just gen-swift-stubs` from the repo root.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
cd "$ROOT_DIR"

BUILD_DIR="${BUILD_DIR:-.build_relwith_debinfo}"
NPIDL="${NPIDL:-$BUILD_DIR/npidl/npidl}"

if [[ ! -x "$NPIDL" ]]; then
  cmake --build "$BUILD_DIR" --target npidl -j"$(nproc 2>/dev/null || echo 4)"
  NPIDL="$BUILD_DIR/npidl/npidl"
fi

# Not in git, so missing from a fresh checkout; npidl does not create them.
mkdir -p nprpc_swift/Sources/NPRPC/Generated \
  nprpc_swift/Tests/NPRPCTests/Generated \
  nprpc_swift/Sources/NPRPCBenchmark/Generated \
  nprpc_monitor/Sources/MonitorAPI

"$NPIDL" --swift \
  idl/nprpc_base.npidl \
  idl/nprpc_nameserver.npidl \
  --output-dir nprpc_swift/Sources/NPRPC/Generated

"$NPIDL" --swift \
  nprpc_swift/Tests/IDL/basic_test.npidl \
  --output-dir nprpc_swift/Tests/NPRPCTests/Generated

"$NPIDL" --swift \
  nprpc_swift/Tests/IDL/nprpc_test.npidl \
  --output-dir nprpc_swift/Tests/NPRPCTests/Generated

"$NPIDL" --swift \
  benchmark/idl/nprpc_benchmark.npidl \
  --output-dir nprpc_swift/Sources/NPRPCBenchmark/Generated

"$NPIDL" --swift \
  idl/nprpc_monitor.npidl \
  --output-dir nprpc_monitor/Sources/MonitorAPI

echo "Generated Swift stubs for NPRPC"
