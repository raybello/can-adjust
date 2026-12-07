/**
 * Client side of the can-adjust pairing / authentication / record sealing
 * scheme. Mirrors can-adjust_fw/components/ca_core/src/secure.c exactly; see
 * the header there for the construction.
 */
import { gcm } from "@noble/ciphers/aes.js";
import { x25519 } from "@noble/curves/ed25519.js";
import { hkdf } from "@noble/hashes/hkdf.js";
import { hmac } from "@noble/hashes/hmac.js";
import { sha256 } from "@noble/hashes/sha2.js";

export const REC_PLAIN = 0x01;
export const REC_SEALED = 0x02;
export const SEAL_OVERHEAD = 1 + 8 + 16;

const enc = new TextEncoder();

export function randomBytes(n: number): Uint8Array {
  const b = new Uint8Array(n);
  crypto.getRandomValues(b);
  return b;
}

export function concat(...parts: Uint8Array[]): Uint8Array {
  const out = new Uint8Array(parts.reduce((a, p) => a + p.length, 0));
  let o = 0;
  for (const p of parts) {
    out.set(p, o);
    o += p.length;
  }
  return out;
}

function eq(a: Uint8Array, b: Uint8Array): boolean {
  if (a.length !== b.length) return false;
  let d = 0;
  for (let i = 0; i < a.length; i++) d |= a[i]! ^ b[i]!;
  return d === 0;
}

/** Long-term credentials of a paired client (persist these in the platform keychain). */
export interface Pairing {
  clientId: Uint8Array; // 16
  ltk: Uint8Array; // 32
  deviceId: string;
}

export interface PairState {
  clientId: Uint8Array;
  priv: Uint8Array;
  pub: Uint8Array;
}

export function pairBegin(clientId = randomBytes(16)): PairState {
  const priv = x25519.utils.randomSecretKey();
  return { clientId, priv, pub: x25519.getPublicKey(priv) };
}

export function pairFinish(st: PairState, devicePub: Uint8Array, confirm: Uint8Array, deviceId: string): Pairing {
  const z = x25519.getSharedSecret(st.priv, devicePub);
  const ltk = hkdf(sha256, z, enc.encode("canadjust-pair-v1"), concat(st.clientId, st.pub, devicePub), 32);
  const c = hmac(sha256, ltk, enc.encode("confirm")).slice(0, 16);
  if (!eq(c, confirm)) throw new Error("pairing confirmation mismatch (possible tampering)");
  return { clientId: st.clientId, ltk, deviceId };
}

function mac3(ltk: Uint8Array, label: string, cn: Uint8Array, dn: Uint8Array): Uint8Array {
  return hmac(sha256, ltk, concat(enc.encode(label), cn, dn));
}

/** An authenticated, sealed channel (client side). */
export class Session {
  private txCtr = 0n;
  private rxCtr = 0n;
  private constructor(
    private readonly kTx: Uint8Array,
    private readonly kRx: Uint8Array,
  ) {}

  static proof(ltk: Uint8Array, cn: Uint8Array, dn: Uint8Array): Uint8Array {
    return mac3(ltk, "auth-c", cn, dn);
  }

  static establish(ltk: Uint8Array, cn: Uint8Array, dn: Uint8Array, okMac: Uint8Array): Session {
    if (!eq(mac3(ltk, "auth-d", cn, dn), okMac)) throw new Error("device failed to prove it holds the pairing key");
    const okm = hkdf(sha256, ltk, concat(cn, dn), enc.encode("canadjust-session-v1"), 32);
    return new Session(okm.slice(0, 16), okm.slice(16, 32));
  }

  private static nonce(dir: number, ctr: bigint): Uint8Array {
    const n = new Uint8Array(12);
    n[3] = dir;
    new DataView(n.buffer).setBigUint64(4, ctr, true);
    return n;
  }

  seal(pt: Uint8Array): Uint8Array {
    const ctr = ++this.txCtr;
    const hdr = new Uint8Array(9);
    hdr[0] = REC_SEALED;
    new DataView(hdr.buffer).setBigUint64(1, ctr, true);
    const ct = gcm(this.kTx, Session.nonce(1, ctr), hdr).encrypt(pt);
    return concat(hdr, ct);
  }

  open(rec: Uint8Array): Uint8Array {
    if (rec.length < SEAL_OVERHEAD || rec[0] !== REC_SEALED) throw new Error("not a sealed record");
    const ctr = new DataView(rec.buffer, rec.byteOffset, rec.byteLength).getBigUint64(1, true);
    if (ctr <= this.rxCtr) throw new Error("replayed record");
    const pt = gcm(this.kRx, Session.nonce(2, ctr), rec.subarray(0, 9)).decrypt(rec.subarray(9));
    this.rxCtr = ctr;
    return pt;
  }
}

export { sha256 };
