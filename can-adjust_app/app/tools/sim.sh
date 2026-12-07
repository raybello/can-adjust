#!/bin/sh
# Run can-adjust-sim for app tests: ws://127.0.0.1:${PORT:-8730}/v1, fresh data,
# pairing window kept open (every test starts with empty app storage and pairs).
#   tools/sim.sh [scenario]        (Ctrl-C to stop)
set -e
ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
BIN=${CA_SIM_BIN:-$ROOT/can-adjust_fw/build-host/can-adjust-sim}
DATA=$(mktemp -d)
trap 'rm -rf "$DATA"' EXIT
(while true; do echo "pair 600"; sleep 1; done) | "$BIN" --scenario "${1:-drive_cycle}" --port "${PORT:-8730}" --data "$DATA" --quiet
