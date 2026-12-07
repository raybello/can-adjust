#!/usr/bin/env python3
"""
Sign a firmware image for OTA (ECDSA P-256 over SHA-256, DER signature) and
emit the release manifest consumed by the apps.

  tools/sign_firmware.py build-pcb/can-adjust.bin --key keys/dev_ota_private.pem \
      --version 0.2.0 --variant pcb --url https://github.com/<owner>/<repo>/releases/download/fw-v0.2.0/can-adjust-pcb.bin \
      --manifest dist/manifest.json

Writes <image>.sig.json and merges the variant into the manifest.
"""
import argparse
import hashlib
import json
from pathlib import Path

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec, utils


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("image")
    ap.add_argument("--key", required=True)
    ap.add_argument("--version", required=True)
    ap.add_argument("--variant", required=True)
    ap.add_argument("--url", default="")
    ap.add_argument("--manifest")
    a = ap.parse_args()
    img = Path(a.image).read_bytes()
    digest = hashlib.sha256(img).digest()
    key = serialization.load_pem_private_key(Path(a.key).read_bytes(), password=None)
    sig = key.sign(digest, ec.ECDSA(utils.Prehashed(hashes.SHA256())))
    key.public_key().verify(sig, digest, ec.ECDSA(utils.Prehashed(hashes.SHA256())))
    entry = {"version": a.version, "size": len(img), "sha256": digest.hex(), "signature": sig.hex(), "url": a.url}
    Path(a.image + ".sig.json").write_text(json.dumps(entry, indent=2) + "\n")
    if a.manifest:
        p = Path(a.manifest)
        m = json.loads(p.read_text()) if p.exists() else {"format": "canadjust-fw/1", "version": a.version, "variants": {}}
        m["version"] = a.version
        m["variants"][a.variant] = entry
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(json.dumps(m, indent=2) + "\n")
    print(f"{a.variant} {a.version}: {len(img)} bytes, sha256 {digest.hex()[:16]}..., signature {len(sig)} bytes")


if __name__ == "__main__":
    main()
