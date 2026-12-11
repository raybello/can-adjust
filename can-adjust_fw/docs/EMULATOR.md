# MCP2518FD emulator, virtual bus and simulated world

`components/ca_core/src/mcp2518fd_emu.c` implements the controller at the SPI
register level so the **unmodified driver** (`mcp2518fd.c`) and everything above
it run against it — on the host, in CI and on the ESP32-S3 dev kit.

## Implemented (per DS20006027)

- SPI instructions RESET, READ, WRITE, READ_CRC, WRITE_CRC, WRITE_SAFE
  (CRC-16 poly 0x8005, seed 0xFFFF; N in bytes for SFRs, words for RAM),
  CRC/format error flags.
- Reset values of C1CON, NBTCFG, DBTCFG, TDC, VEC, TEFCON, TXQCON, FIFOCONn,
  OSC (OSCRDY), IOCON, DEVID (MCP2518FD).
- Operating modes and REQOP→OPMOD with the documented transition rules;
  configuration-only registers are write-protected outside Configuration mode.
- Message RAM allocation of TEF, TXQ and **all 31 FIFOs** (unused FIFOs keep
  their 16-byte default); exceeding 2 KB refuses to leave Configuration mode.
- FIFO head/tail/UA/FIFOCI, UINC, TXREQ, FRESET, payload sizes 8–64,
  RX timestamps (RXTSEN), TEF with timestamps and sequence numbers.
- Filters 0–31 (SID/EID/SID11, EXIDE/MIDE), overflow flags.
- C1INT/C1RXIF/C1TXIF/C1RXOVIF summaries, INT0 (TX) / INT1 (RX) pin outputs.
- Time-base counter with prescaler.
- TEC/REC: +8 per failed transmission, error passive, **bus-off** after TEC > 255,
  recovery after 128 × 11 bit times; ISO 11898 ACK-error exception (a lone
  error-passive transmitter does not reach bus-off).
- Listen-only (no ACK, no TX), internal and external loopback, one-shot (RTXAT/TXAT).
- Faults: corrupt next SPI read; bus-level no-ACK, random corruption; errata
  injection and conformance checks (`ERRATA-01`..`ERRATA-08`: SPI clock limit,
  CRC-protected config writes, RAM ECC uninitialized/DED detection, OSC startup
  delay, single-byte FIFO UINC/TXREQ check, RX overflow, TX abort/FRESET, and
  31-FIFO RAM budget — see [`ERRATA.md`](ERRATA.md)).

## Deviations / simplifications (to validate in phase 3)

- TX priority inside the TXQ is FIFO order (the chip orders by ID).
- Bit-level behaviour (stuffing, error frames, TDC measurement) is modelled at
  frame granularity; TDCV reads a constant in auto mode.
- Sleep/low-power and GPIO mode of INT pins are not modelled.
- Silicon errata workarounds and emulator errata-injection hooks are tracked
  with per-erratum test IDs in [`ERRATA.md`](ERRATA.md).

## Virtual bus (`vbus.c`)

Event-driven segment: earliest-ready frame starts when the bus is idle, ties by
CAN arbitration priority (base ID, standard before extended), duration from
bit rates and an estimated stuffing overhead (FD data phase at the data rate
when BRS). A receiver whose nominal rate (or, for BRS frames, data rate)
differs sees a **receive error** instead of the frame — this is exactly what
auto-baud observes. Nodes that stand for several ECUs (`peers_ack`) always get
ACKed.

## Simulated world (`sim_world.c`, `sim_vehicle.c`, `sim_tool.c`)

Vehicle (CAN1): ENGINE 7E0/7E8, TRANS 7E1/7E9, ABS 760/768, EPB 752/75A, BCM
726/72E, SRS 737/73F (29-bit 18DAxxF1 profile), functional 7DF/18DB33F1.
J1979 modes 01/02/03/04/07/09/0A; UDS 10/11/14/19/22/27/2E/2F/31/3E with NRC
0x78, S3 timeout, random-seed SecurityAccess (EPB), multi-step brake bleed
(ABS 0x0200), EPB service mode (0x0301/0x0302), oil-life DID 0x0101; ~56
broadcast IDs at 10–1000 ms (FD frames in `fd_vehicle`) driven by an idle or
drive-cycle model.

Scan tool (CAN2): scripted sessions `read_dtcs`, `clear_dtcs`, `brake_bleed`,
`epb_service`, `oil_reset` with tester present, response-pending handling,
polling and seed/key.

Scenarios are listed by `can-adjust-sim` (`scenarios`) and in the README.
