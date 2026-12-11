#!/usr/bin/env bash
# Build and package the prebuilt `canadjust_ble` dynamic library for Exact's
# std-only native-module shim (`shim/lib.rs`).
#
# Usage:
#   ./scripts/build-prebuilt.sh [--target <rust-triple>] [--out <dir>] [--url-base <https-prefix>]
#
# Examples:
#   ./scripts/build-prebuilt.sh
#   ./scripts/build-prebuilt.sh --target x86_64-unknown-linux-gnu
#   ./scripts/build-prebuilt.sh --target aarch64-unknown-linux-gnu --url-base https://github.com/raybello/can-adjust/releases/download/ble-v0.1.0
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
CRATE_DIR="$(cd -- "${SCRIPT_DIR}/.." && pwd)"

TARGET=""
OUT_DIR="${CRATE_DIR}/dist"
URL_BASE=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    --target)
      TARGET="$2"
      shift 2
      ;;
    --out)
      OUT_DIR="$2"
      shift 2
      ;;
    --url-base)
      URL_BASE="${2%/}"
      shift 2
      ;;
    -h|--help)
      sed -n '2,12p' "${BASH_SOURCE[0]}"
      exit 0
      ;;
    *)
      echo "Unknown argument: $1" >&2
      exit 2
      ;;
  esac
done

# Pick a Rust toolchain >= 1.77 if the default rustc is older and a newer toolchain is installed.
CARGO_CMD=(cargo)
if [[ -z "${RUSTUP_TOOLCHAIN:-}" ]] && command -v rustc >/dev/null 2>&1; then
  RUSTC_VER="$(rustc --version | awk '{print $2}')"
  RUSTC_MAJOR="${RUSTC_VER%%.*}"
  RUSTC_MINOR="$(echo "${RUSTC_VER}" | cut -d. -f2)"
  if [[ "${RUSTC_MAJOR}" -eq 1 && "${RUSTC_MINOR}" -lt 77 ]] && command -v rustup >/dev/null 2>&1; then
    ALT_TC="$(rustup toolchain list | awk '{print $1}' | grep -E '^(1\.(7[7-9]|[89][0-9]|1[0-9]{2})|nightly)' | head -n1 || true)"
    if [[ -n "${ALT_TC}" ]]; then
      echo "Default rustc is ${RUSTC_VER} (< 1.77); using installed toolchain ${ALT_TC}" >&2
      export RUSTUP_TOOLCHAIN="${ALT_TC}"
    fi
  fi
fi

HOST_TARGET="$(rustc -vV | sed -n 's/^host: //p')"
if [[ -z "${TARGET}" ]]; then
  TARGET="${HOST_TARGET}"
fi

LINK_ARGS=()
case "${TARGET}" in
  *-linux-*)
    ARTIFACT="libcanadjust_ble.so"
    LINK_ARGS=(-C "link-arg=-Wl,-soname,libcanadjust_ble.so")
    ;;
  *-apple-*)
    ARTIFACT="libcanadjust_ble.dylib"
    LINK_ARGS=(-C "link-arg=-Wl,-install_name,@rpath/libcanadjust_ble.dylib")
    ;;
  *-windows-*)
    ARTIFACT="canadjust_ble.dll"
    ;;
  *)
    echo "Unsupported target triple: ${TARGET}" >&2
    exit 1
    ;;
esac

echo "Building canadjust_ble (cdylib, release) for ${TARGET}..."
"${CARGO_CMD[@]}" rustc \
  --manifest-path "${CRATE_DIR}/Cargo.toml" \
  --locked \
  --release \
  --lib \
  --crate-type cdylib \
  --target "${TARGET}" \
  -- "${LINK_ARGS[@]}"

TARGET_DIR="$("${CARGO_CMD[@]}" metadata --format-version 1 --no-deps --locked --manifest-path "${CRATE_DIR}/Cargo.toml" | sed -n 's/.*"target_directory":"\([^"]*\)".*/\1/p')"
BUILT_PATH="${TARGET_DIR}/${TARGET}/release/${ARTIFACT}"
if [[ ! -f "${BUILT_PATH}" ]]; then
  echo "Expected built artifact not found: ${BUILT_PATH}" >&2
  exit 1
fi

LIB_DIR="${OUT_DIR}/libraries/${TARGET}"
PKG_DIR="${OUT_DIR}/package"
mkdir -p "${LIB_DIR}" "${PKG_DIR}/shim"

DEST_PATH="${LIB_DIR}/${ARTIFACT}"
cp "${BUILT_PATH}" "${DEST_PATH}"

# Copy import library on Windows MSVC/GNU targets when present.
for extra in canadjust_ble.dll.lib libcanadjust_ble.dll.a; do
  if [[ -f "${TARGET_DIR}/${TARGET}/release/${extra}" ]]; then
    cp "${TARGET_DIR}/${TARGET}/release/${extra}" "${LIB_DIR}/${extra}"
  fi
done

if command -v sha256sum >/dev/null 2>&1; then
  SHA256="$(sha256sum "${DEST_PATH}" | awk '{print $1}')"
else
  SHA256="$(shasum -a 256 "${DEST_PATH}" | awk '{print $1}')"
fi
SIZE_BYTES="$(wc -c < "${DEST_PATH}" | tr -d ' ')"

if [[ -n "${URL_BASE}" ]]; then
  ARTIFACT_URL="${URL_BASE}/${TARGET}-${ARTIFACT}"
else
  ABS_DEST="$(cd -- "$(dirname -- "${DEST_PATH}")" && pwd)/$(basename -- "${DEST_PATH}")"
  ARTIFACT_URL="file://${ABS_DEST}"
fi

cp "${CRATE_DIR}/package.json" "${PKG_DIR}/package.json"
cp "${CRATE_DIR}/shim/lib.rs" "${PKG_DIR}/shim/lib.rs"

cat > "${PKG_DIR}/exact.json" <<EOF
{
  "name": "@canadjust/ble-desktop",
  "version": "0.1.0",
  "native": {
    "rust": "shim/lib.rs",
    "class": "CanAdjustBle",
    "link": "canadjust_ble",
    "library": {
      "${TARGET}": {
        "url": "${ARTIFACT_URL}",
        "sha256": "${SHA256}"
      }
    }
  }
}
EOF

cat > "${PKG_DIR}/manifest.json" <<EOF
{
  "crate": "canadjust-ble",
  "version": "0.1.0",
  "abiVersion": 1,
  "target": "${TARGET}",
  "artifact": "${ARTIFACT}",
  "size": ${SIZE_BYTES},
  "sha256": "${SHA256}",
  "url": "${ARTIFACT_URL}"
}
EOF

echo "Packaged prebuilt BLE library:"
echo "  Target:   ${TARGET}"
echo "  Artifact: ${DEST_PATH} (${SIZE_BYTES} bytes)"
echo "  SHA-256:  ${SHA256}"
echo "  Package:  ${PKG_DIR}"
