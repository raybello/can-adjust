/**
 * Transports carry opaque records (one record = one protocol message, plain or
 * sealed). Framing per transport:
 *   WebSocket : one binary message per record
 *   BLE       : u16-LE length + record over the TX/RX characteristics' byte stream
 *   Serial    : 0x00 | COBS(record | crc16-ccitt BE) | 0x00
 * Platform code (Exact native modules, Node, Bun) supplies the raw I/O; the
 * framing helpers below are shared and unit-tested.
 */
export type TransportKind = "ble" | "ws" | "serial";

export interface RecordTransport {
  readonly kind: TransportKind;
  send(record: Uint8Array): void;
  onRecord(cb: (record: Uint8Array) => void): void;
  onClose(cb: (reason?: string) => void): void;
  close(): void;
}

/* ------------------------------------------------------------------ WebSocket (Bun / Node / browsers) */
export class WsTransport implements RecordTransport {
  readonly kind = "ws";
  private recordCb: (r: Uint8Array) => void = () => {};
  private closeCb: (reason?: string) => void = () => {};
  private constructor(private readonly ws: WebSocket) {
    ws.binaryType = "arraybuffer";
    ws.onmessage = (ev) => this.recordCb(new Uint8Array(ev.data as ArrayBuffer));
    ws.onclose = (ev) => this.closeCb(ev.reason || `closed (${ev.code})`);
  }

  static connect(url: string, timeoutMs = 5000): Promise<WsTransport> {
    return new Promise((resolve, reject) => {
      const ws = new WebSocket(url);
      const t = setTimeout(() => {
        ws.close();
        reject(new Error(`timeout connecting to ${url}`));
      }, timeoutMs);
      ws.onopen = () => {
        clearTimeout(t);
        resolve(new WsTransport(ws));
      };
      ws.onerror = () => {
        clearTimeout(t);
        reject(new Error(`cannot connect to ${url}`));
      };
    });
  }

  send(record: Uint8Array): void {
    this.ws.send(record as Uint8Array<ArrayBuffer>);
  }
  onRecord(cb: (r: Uint8Array) => void): void {
    this.recordCb = cb;
  }
  onClose(cb: (reason?: string) => void): void {
    this.closeCb = cb;
  }
  close(): void {
    this.ws.close();
  }
}

/* ------------------------------------------------------------------ BLE stream framing */
export const BLE_SERVICE_UUID = "5ca1ab1e-ca0d-4d57-9a4e-000000000000";
export const BLE_RX_UUID = "5ca1ab1e-ca0d-4d57-9a4e-000000000001"; // write (app -> device)
export const BLE_TX_UUID = "5ca1ab1e-ca0d-4d57-9a4e-000000000002"; // notify (device -> app)
export const BLE_INFO_UUID = "5ca1ab1e-ca0d-4d57-9a4e-000000000003"; // read

/** Split a record into GATT writes of at most (mtu - 3) bytes. */
export function bleFrame(record: Uint8Array, mtu: number): Uint8Array[] {
  const chunk = Math.max(20, mtu - 3);
  const stream = new Uint8Array(record.length + 2);
  stream[0] = record.length & 0xff;
  stream[1] = record.length >> 8;
  stream.set(record, 2);
  const out: Uint8Array[] = [];
  for (let o = 0; o < stream.length; o += chunk) out.push(stream.subarray(o, o + chunk));
  return out;
}

/** Reassembles records from notification chunks. */
export class BleDeframer {
  private buf = new Uint8Array(0);
  push(chunk: Uint8Array, emit: (r: Uint8Array) => void): void {
    const b = new Uint8Array(this.buf.length + chunk.length);
    b.set(this.buf);
    b.set(chunk, this.buf.length);
    let o = 0;
    while (b.length - o >= 2) {
      const len = b[o]! | (b[o + 1]! << 8);
      if (b.length - o - 2 < len) break;
      emit(b.slice(o + 2, o + 2 + len));
      o += 2 + len;
    }
    this.buf = b.slice(o);
  }
}

/* ------------------------------------------------------------------ serial framing */
export function crc16ccitt(d: Uint8Array, crc = 0xffff): number {
  for (const x of d) {
    crc ^= x << 8;
    for (let i = 0; i < 8; i++) crc = crc & 0x8000 ? ((crc << 1) ^ 0x1021) & 0xffff : (crc << 1) & 0xffff;
  }
  return crc;
}

export function cobsEncode(input: Uint8Array): Uint8Array {
  const out: number[] = [0];
  let codeIdx = 0,
    code = 1;
  for (const b of input) {
    if (b === 0) {
      out[codeIdx] = code;
      codeIdx = out.length;
      out.push(0);
      code = 1;
    } else {
      out.push(b);
      if (++code === 0xff) {
        out[codeIdx] = code;
        codeIdx = out.length;
        out.push(0);
        code = 1;
      }
    }
  }
  out[codeIdx] = code;
  return Uint8Array.from(out);
}

export function cobsDecode(input: Uint8Array): Uint8Array {
  const out: number[] = [];
  let i = 0;
  while (i < input.length) {
    const code = input[i++]!;
    if (code === 0) throw new Error("COBS: zero byte");
    for (let k = 1; k < code; k++) {
      if (i >= input.length) throw new Error("COBS: truncated");
      out.push(input[i++]!);
    }
    if (code !== 0xff && i < input.length) out.push(0);
  }
  return Uint8Array.from(out);
}

export function serialFrame(record: Uint8Array): Uint8Array {
  const crc = crc16ccitt(record);
  const body = new Uint8Array(record.length + 2);
  body.set(record);
  body[record.length] = crc >> 8;
  body[record.length + 1] = crc & 0xff;
  const c = cobsEncode(body);
  const f = new Uint8Array(c.length + 2);
  f.set(c, 1);
  return f;
}

/** Separates protocol frames from console text on the shared serial port. */
export class SerialDeframer {
  private inFrame = false;
  private frame: number[] = [];
  private line: number[] = [];
  push(bytes: Uint8Array, onRecord: (r: Uint8Array) => void, onText?: (line: string) => void): void {
    for (const b of bytes) {
      if (b === 0) {
        if (this.inFrame && this.frame.length) {
          try {
            const d = cobsDecode(Uint8Array.from(this.frame));
            const rec = d.subarray(0, d.length - 2);
            if (d.length > 2 && crc16ccitt(rec) === ((d[d.length - 2]! << 8) | d[d.length - 1]!)) onRecord(rec.slice());
          } catch {
            /* corrupt frame: ignore */
          }
          this.inFrame = false;
        } else {
          this.inFrame = true;
        }
        this.frame = [];
        continue;
      }
      if (this.inFrame) this.frame.push(b);
      else if (b === 10) {
        onText?.(new TextDecoder().decode(Uint8Array.from(this.line)));
        this.line = [];
      } else if (b !== 13) this.line.push(b);
    }
  }
}
