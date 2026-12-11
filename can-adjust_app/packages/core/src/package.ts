/**
 * .cadj routine packages: the shareable unit of the community catalog.
 *
 * {
 *   "format": "cadj/1",
 *   "manifest": "<JSON string>",   // RoutineManifest, kept verbatim so the signature is stable
 *   "image": "<base64 RTN1>",
 *   "source": "<JSON string>",     // RoutineSource (editable steps)
 *   "transcript": "<candump text>" // optional, the original learn session
 *   "signature": { "alg": "ed25519", "pub": "<base64>", "sig": "<base64>" }
 * }
 * signature = Ed25519( SHA-256( manifest | 0x0A | image | 0x0A | source ) )
 */
import { ed25519 } from "@noble/curves/ed25519.js";
import { sha256 } from "@noble/hashes/sha2.js";
import { readHeader, type RoutineSource, SYSTEMS, type SystemName, toHex } from "./routine.ts";
import { concat } from "./session.ts";

export const SAFETY_TIERS = ["read_only", "service", "safety_critical"] as const;
export type SafetyTier = (typeof SAFETY_TIERS)[number];

export interface RoutineSafetyPolicy {
  tier: SafetyTier;
  preconditions: string[];
  cleanup_steps: string[];
  warning: string;
}

export interface RoutineManifest {
  name: string;
  system: SystemName;
  description: string;
  vin_pattern?: string;
  make?: string;
  model?: string;
  years?: string; // e.g. "2016-2021"
  author: string;
  created: string; // ISO date
  uuid: string; // hex, matches the RTN1 header
  flags: number;
  min_fw?: string;
  tags?: string[];
  safety?: RoutineSafetyPolicy;
}

export interface CadjPackage {
  format: "cadj/1";
  manifest: string;
  image: string;
  source: string;
  transcript?: string;
  signature: { alg: "ed25519"; pub: string; sig: string };
}

const b64 = (d: Uint8Array) => btoa(String.fromCharCode(...d));
const unb64 = (s: string) => Uint8Array.from(atob(s), (c) => c.charCodeAt(0));
const te = new TextEncoder();

function digest(manifest: string, image: Uint8Array, source: string): Uint8Array {
  return sha256(concat(te.encode(manifest), Uint8Array.of(10), image, Uint8Array.of(10), te.encode(source)));
}

export function newAuthorKey(): { secret: Uint8Array; pub: Uint8Array } {
  const secret = ed25519.utils.randomSecretKey();
  return { secret, pub: ed25519.getPublicKey(secret) };
}

export function buildPackage(
  image: Uint8Array,
  source: RoutineSource,
  meta: Omit<RoutineManifest, "uuid" | "flags" | "name" | "system" | "created"> & { created?: string },
  authorSecret: Uint8Array,
  transcript?: string,
): CadjPackage {
  const h = readHeader(image);
  const manifest: RoutineManifest = {
    name: h.name,
    system: h.system,
    uuid: toHex(h.uuid),
    flags: h.flags,
    created: meta.created ?? new Date().toISOString(),
    ...meta,
  };
  const m = JSON.stringify(manifest, null, 2);
  const s = JSON.stringify(source, null, 2);
  const sig = ed25519.sign(digest(m, image, s), authorSecret);
  return { format: "cadj/1", manifest: m, image: b64(image), source: s, transcript, signature: { alg: "ed25519", pub: b64(ed25519.getPublicKey(authorSecret)), sig: b64(sig) } };
}

export interface VerifiedPackage {
  manifest: RoutineManifest;
  image: Uint8Array;
  source: RoutineSource;
  authorKey: string; // base64 public key
}

/** Verify signature + internal consistency. Throws with a user-readable reason. */
export function verifyPackage(p: CadjPackage): VerifiedPackage {
  if (p.format !== "cadj/1") throw new Error(`unsupported package format ${p.format}`);
  if (!p.signature || p.signature.alg !== "ed25519") throw new Error("missing or unsupported ed25519 signature");
  if (!p.signature.pub || !p.signature.sig) throw new Error("missing ed25519 signature fields");
  const pub = unb64(p.signature.pub);
  const sig = unb64(p.signature.sig);
  if (pub.length !== 32) throw new Error("invalid ed25519 public key length");
  if (sig.length !== 64) throw new Error("invalid ed25519 signature length");
  const image = unb64(p.image);
  const ok = ed25519.verify(sig, digest(p.manifest, image, p.source), pub);
  if (!ok) throw new Error("signature does not match the package contents");
  const manifest = JSON.parse(p.manifest) as RoutineManifest;
  const h = readHeader(image); // also checks the RTN1 CRC
  if (toHex(h.uuid) !== manifest.uuid) throw new Error("manifest uuid does not match the routine image");
  if (h.flags !== manifest.flags) throw new Error("manifest flags do not match the routine image");
  if (!SYSTEMS.includes(manifest.system)) throw new Error(`unknown system ${manifest.system}`);
  return { manifest, image, source: JSON.parse(p.source) as RoutineSource, authorKey: p.signature.pub };
}
