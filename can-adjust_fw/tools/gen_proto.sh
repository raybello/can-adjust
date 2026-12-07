#!/usr/bin/env bash
# Regenerate nanopb C sources from proto/canadjust.proto.
# Generated files are committed; CI checks they are up to date.
set -euo pipefail
cd "$(dirname "$0")/.."
VENV=tools/.venv
if [ ! -x "$VENV/bin/nanopb_generator" ]; then
  python3 -m venv "$VENV"
  "$VENV/bin/pip" install -q -r tools/requirements.txt
fi
OUT=components/ca_core/src/proto
mkdir -p "$OUT"
"$VENV/bin/nanopb_generator" -q -I proto -f proto/canadjust.options -D "$OUT" proto/canadjust.proto
echo "generated $OUT/canadjust.pb.{c,h}"
