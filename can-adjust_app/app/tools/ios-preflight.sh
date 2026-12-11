#!/usr/bin/env bash
# Preflight check for iOS on-device builds & tests (CADJ-59 / CADJ-26).
# Checks signing identities, provisioning profiles, connected physical devices,
# and LAN IP for tools/device.test.contract without requiring the heavy Apple
# Xcode iOS Simulator runtime.
set -euo pipefail

APP_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
BUNDLE_ID="io.github.raybello.canadjust"
RUNNER_ID="com.exact.touches.xctrunner"

echo "=== 1. Apple Development signing identities ==="
IDENTITIES="$(security find-identity -v -p codesigning 2>&1 || true)"
echo "$IDENTITIES"
TEAM_ID="$(echo "$IDENTITIES" | sed -n 's/.*(\([A-Z0-9]\{10\}\)).*/\1/p' | head -n 1 || true)"

echo ""
echo "=== 2. Provisioning profiles ==="
PROF_DIR="$HOME/Library/MobileDevice/Provisioning Profiles"
FOUND_APP=0
FOUND_RUNNER=0
if [[ -d "$PROF_DIR" ]]; then
  for f in "$PROF_DIR"/*.mobileprovision; do
    [[ -f "$f" ]] || continue
    if strings "$f" 2>/dev/null | grep -q "$BUNDLE_ID"; then FOUND_APP=1; fi
    if strings "$f" 2>/dev/null | grep -q "$RUNNER_ID"; then FOUND_RUNNER=1; fi
  done
fi
echo "  $BUNDLE_ID profile: $([[ $FOUND_APP -eq 1 ]] && echo 'FOUND' || echo 'MISSING')"
echo "  $RUNNER_ID profile: $([[ $FOUND_RUNNER -eq 1 ]] && echo 'FOUND' || echo 'MISSING')"

echo ""
echo "=== 3. Connected physical iOS devices ==="
xcrun xctrace list devices 2>&1 | grep -iE "iphone|ipad|devices" | head -n 15 || true

echo ""
echo "=== 4. LAN IP for tools/device.test.contract ==="
LAN_IP="$(ipconfig getifaddr en0 2>/dev/null || ipconfig getifaddr en1 2>/dev/null || echo '<mac-lan-ip>')"
echo "  Mac LAN IP: $LAN_IP (simulator URL: ws://$LAN_IP:8730/v1)"

echo ""
echo "=== 5. Next steps ==="
TEAM_SHOW="${TEAM_ID:-<TEAM_ID>}"
echo "  Build & run on iPhone:"
echo "    DEVELOPMENT_TEAM=$TEAM_SHOW bun exact.mjs ios --device --run"
echo "  Run phone test suite over LAN:"
echo "    ./tools/sim.sh & DEVELOPMENT_TEAM=$TEAM_SHOW bun exact.mjs test ios --device tools/device.test.contract"
echo "  Lightweight mobile UI validation without Apple Simulator:"
echo "    ./tools/sim.sh & bun exact.mjs agent web --size 390x844 --storage iosval ..."
echo "  See docs/IOS_SIMBOX.md for Linux zero-VM validation via anshpay/simbox."
