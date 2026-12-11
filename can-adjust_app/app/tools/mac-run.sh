#!/usr/bin/env bash
# Build, verify, or run the native macOS app without hitting XProtect / revoked-cert
# launch failures by defaulting to ad-hoc signing (EXACT_IDENTITY=-) and clearing
# any quarantine xattrs from the built .app bundle.
#
# Usage:
#   ./tools/mac-run.sh [--build|--run|--test|--check] [--real-ble] [--identity <id>]
set -euo pipefail

APP_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$APP_DIR"

MODE="run"
IDENTITY="${EXACT_IDENTITY:--}"
REAL_BLE="${CANADJUST_REAL_BLE:-0}"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --build) MODE="build"; shift ;;
    --run) MODE="run"; shift ;;
    --test) MODE="test"; shift ;;
    --check) MODE="check"; shift ;;
    --real-ble) REAL_BLE="1"; shift ;;
    --identity) IDENTITY="$2"; shift 2 ;;
    -h|--help) sed -n '2,8p' "$0"; exit 0 ;;
    *) echo "Unknown flag: $1" >&2; exit 2 ;;
  esac
done

export EXACT_IDENTITY="$IDENTITY"
export CANADJUST_REAL_BLE="$REAL_BLE"

echo "mac-run: mode=${MODE} EXACT_IDENTITY=${EXACT_IDENTITY} CANADJUST_REAL_BLE=${CANADJUST_REAL_BLE}"

if [[ "$MODE" == "check" ]]; then
  echo "Codesigning identities:"
  security find-identity -v -p codesigning 2>&1 || true
  bun exact.mjs contract build app.contract --json --errors-only
  exit 0
fi

if [[ "$MODE" == "test" ]]; then
  ./tools/sim.sh >/tmp/canadjust-sim-macos.log 2>&1 &
  SIM_PID=$!
  trap 'kill "$SIM_PID" 2>/dev/null || true' EXIT
  sleep 1
  bun exact.mjs test macos
  exit 0
fi

JSON_OUT="$(bun exact.mjs mac --json | tail -n 1)"
APP_PATH="$(echo "$JSON_OUT" | bun -e 'const d = JSON.parse(await Bun.stdin.text()); console.log(d.path ?? "");')"
if [[ -n "$APP_PATH" && -d "$APP_PATH" ]]; then
  xattr -cr "$APP_PATH" 2>/dev/null || true
  echo "Built: $APP_PATH (quarantine cleared)"
fi

if [[ "$MODE" == "run" ]]; then
  bun exact.mjs mac --run
fi
