#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
export NPRPC_ROOT="$PWD"
export NPRPC_SWIFT_PATH="$PWD/nprpc_swift"
exec swift run --package-path nprpc_monitor/app --scratch-path nprpc_monitor/.build NPRPCMonitor "$@"
