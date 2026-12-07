/**
 * Host-driven transports. Some hosts (Exact data modules) cannot run callbacks
 * whenever bytes arrive: a WebSocket stream's mapper or a native module only
 * hands data over at certain moments, and timers are not always available.
 * QueuedTransport decouples the two sides:
 *
 *   host I/O ──push()/pushBle()/pushSerial()──▶ inbox ──pump()──▶ DeviceClient
 *   DeviceClient.send() ──▶ write callback (socket.send, native call, serial write)
 *
 * The owner calls pump() from a context where promise continuations may run
 * (an Exact mutation answer), which also enforces request deadlines.
 */
import type { DeviceClient } from "./client.ts";
import { BleDeframer, bleFrame, type RecordTransport, SerialDeframer, serialFrame, type TransportKind } from "./transport.ts";

export class QueuedTransport implements RecordTransport {
  private inbox: Uint8Array[] = [];
  private outbox: Uint8Array[] = [];
  private recordCb: (r: Uint8Array) => void = () => {};
  private closeCb: (reason?: string) => void = () => {};
  private ble = new BleDeframer();
  private serial = new SerialDeframer();
  private writer?: (bytes: Uint8Array) => void;
  closedReason?: string;
  /** Console text received on a shared serial port. */
  readonly text: string[] = [];
  rxRecords = 0;
  rxBytes = 0;
  txRecords = 0;

  constructor(
    readonly kind: TransportKind,
    /** BLE ATT payload size (MTU - 3 is applied by bleFrame) */
    public mtu = 247,
  ) {}

  /** Attach the raw writer (socket open / link up). Queued records are flushed. */
  attach(writer: (bytes: Uint8Array) => void): void {
    this.writer = writer;
    const q = this.outbox;
    this.outbox = [];
    for (const r of q) this.write(r);
  }

  detach(): void {
    this.writer = undefined;
  }

  get attached(): boolean {
    return !!this.writer;
  }

  private write(record: Uint8Array): void {
    const w = this.writer!;
    if (this.kind === "ble") for (const c of bleFrame(record, this.mtu)) w(c);
    else if (this.kind === "serial") w(serialFrame(record));
    else w(record);
  }

  send(record: Uint8Array): void {
    this.txRecords++;
    if (this.writer) this.write(record);
    else this.outbox.push(record);
  }

  /** A whole record (WebSocket message). */
  push(record: Uint8Array): void {
    this.rxBytes += record.length;
    this.inbox.push(record);
  }

  /** Bytes from the BLE TX characteristic (u16 length framing). */
  pushBle(chunk: Uint8Array): void {
    this.rxBytes += chunk.length;
    this.ble.push(chunk, (r) => this.inbox.push(r));
  }

  /** Bytes from a serial port (COBS frames mixed with console text). */
  pushSerial(bytes: Uint8Array): void {
    this.rxBytes += bytes.length;
    this.serial.push(
      bytes,
      (r) => this.inbox.push(r),
      (line) => {
        this.text.push(line);
        if (this.text.length > 500) this.text.splice(0, this.text.length - 500);
      },
    );
  }

  get queued(): number {
    return this.inbox.length;
  }

  /** Deliver queued records to the client. Returns how many were delivered. */
  drain(max = Infinity): number {
    let n = 0;
    while (this.inbox.length && n < max) {
      const r = this.inbox.shift()!;
      n++;
      this.rxRecords++;
      this.recordCb(r);
    }
    return n;
  }

  /** The link went away. */
  closed(reason?: string): void {
    if (this.closedReason !== undefined) return;
    this.closedReason = reason ?? "closed";
    this.writer = undefined;
    this.closeCb(this.closedReason);
  }

  onRecord(cb: (r: Uint8Array) => void): void {
    this.recordCb = cb;
  }
  onClose(cb: (reason?: string) => void): void {
    this.closeCb = cb;
  }
  close(): void {
    this.closed("closed by app");
  }
}

/** Drain the transport into the client and expire overdue requests. */
export function pump(t: QueuedTransport, c: DeviceClient, now = Date.now(), max = 4096): number {
  const n = t.drain(max);
  c.tick(now);
  return n;
}
