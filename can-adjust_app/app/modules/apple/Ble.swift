// can-adjust BLE link for iOS and macOS (CoreBluetooth).
//
// The data module (app.ts) owns the protocol; this module only moves bytes:
//   scan       {on}            start/stop scanning for the can-adjust service
//   devices                    peripherals seen while scanning
//   connect    {id}            connect, discover, read INFO, subscribe to TX
//   disconnect
//   write      {data: b64[]}   GATT writes (already framed to the link's ATT size)
//   read                       bytes notified since the last read (base64) + link state
//   state                      adapter + link state
// Topics: "ble.scan" when the device list changes, "ble.link" when bytes arrive
// or the link state changes.
//
// CoreBluetooth silently drops write-without-response packets while
// canSendWriteWithoutResponse is false, so writes are queued here and released
// only when the peripheral says it is ready.
import CoreBluetooth
import Foundation

private let SERVICE = CBUUID(string: "5CA1AB1E-CA0D-4D57-9A4E-000000000000")
private let RX = CBUUID(string: "5CA1AB1E-CA0D-4D57-9A4E-000000000001")
private let TX = CBUUID(string: "5CA1AB1E-CA0D-4D57-9A4E-000000000002")
private let INFO = CBUUID(string: "5CA1AB1E-CA0D-4D57-9A4E-000000000003")

/// CoreBluetooth state and delegate (CoreBluetooth needs an NSObject; ExactModule is not one).
final class BleLink: NSObject, CBCentralManagerDelegate, CBPeripheralDelegate {
    var changed: (String) -> Void = { _ in }
    private var central: CBCentralManager?
    private var scanning = false
    private var seen: [UUID: (peripheral: CBPeripheral, name: String, rssi: Int, at: Double)] = [:]
    private var peripheral: CBPeripheral?
    private var rxChar: CBCharacteristic?
    private var link = "idle"   // idle connecting discovering ready failed
    private var error = ""
    private var info = ""
    private var rxBuf = Data()
    private var txQueue: [Data] = []
    private var txBytes = 0
    private var rxBytes = 0
    private var dropped = 0
    private var announced = false

    private func ensureCentral() -> CBCentralManager {
        if let c = central { return c }
        let c = CBCentralManager(delegate: self, queue: .main, options: [CBCentralManagerOptionShowPowerAlertKey: true])
        central = c
        return c
    }

    private func adapterState() -> String {
        guard let c = central else { return "unknown" }
        switch c.state {
        case .poweredOn: return "on"
        case .poweredOff: return "off"
        case .unauthorized: return "unauthorized"
        case .unsupported: return "unsupported"
        case .resetting: return "resetting"
        default: return "unknown"
        }
    }

    private func linkState() -> [String: Any] {
        var mtu = 23
        if let p = peripheral, link == "ready" { mtu = p.maximumWriteValueLength(for: .withoutResponse) + 3 }
        return [
            "adapter": adapterState(), "scanning": scanning, "link": link, "error": error,
            "id": peripheral?.identifier.uuidString ?? "", "name": peripheral?.name ?? "",
            "info": info, "mtu": mtu, "txQueued": txQueue.count, "txBytes": txBytes, "rxBytes": rxBytes,
        ]
    }

    private func announce(_ topic: String) {
        // coalesce bursts of notifications into one announcement per run-loop turn
        if topic == "ble.link" {
            if announced { return }
            announced = true
            DispatchQueue.main.async { [weak self] in
                self?.announced = false
                self?.changed("ble.link")
            }
        } else {
            changed(topic)
        }
    }

    func call(_ request: [String: Any], agent: Bool) throws -> [String: Any] {
        let op = request["op"] as? String ?? ""
        if agent {
            // A drive has no radio: report an adapter that is off.
            return ["adapter": "unsupported", "scanning": false, "link": "idle", "error": "", "id": "", "name": "",
                    "info": "", "mtu": 23, "txQueued": 0, "txBytes": 0, "rxBytes": 0, "devices": [], "data": ""]
        }
        switch op {
        case "state":
            _ = ensureCentral()
            return linkState()
        case "scan":
            let c = ensureCentral()
            let on = request["on"] as? Bool ?? true
            if on && c.state == .poweredOn {
                c.scanForPeripherals(withServices: [SERVICE], options: [CBCentralManagerScanOptionAllowDuplicatesKey: true])
                scanning = true
            } else if !on {
                c.stopScan()
                scanning = false
            } else {
                scanning = on // starts once the adapter powers on
            }
            return linkState()
        case "devices":
            let now = Date().timeIntervalSince1970
            let list = seen.values
                .filter { now - $0.at < 15 }
                .sorted { $0.rssi > $1.rssi }
                .map { ["id": $0.peripheral.identifier.uuidString, "name": $0.name, "rssi": $0.rssi] as [String: Any] }
            return ["devices": list]
        case "connect":
            let c = ensureCentral()
            guard let id = (request["id"] as? String).flatMap(UUID.init(uuidString:)) else { throw NSError(domain: "ble", code: 1, userInfo: [NSLocalizedDescriptionKey: "bad id"]) }
            let p = seen[id]?.peripheral ?? c.retrievePeripherals(withIdentifiers: [id]).first
            guard let p else { throw NSError(domain: "ble", code: 2, userInfo: [NSLocalizedDescriptionKey: "device not found; scan first"]) }
            if let old = peripheral, old !== p { c.cancelPeripheralConnection(old) }
            reset()
            peripheral = p
            p.delegate = self
            link = "connecting"
            c.stopScan()
            scanning = false
            c.connect(p, options: nil)
            announce("ble.link")
            return linkState()
        case "disconnect":
            if let p = peripheral { central?.cancelPeripheralConnection(p) }
            reset()
            peripheral = nil
            link = "idle"
            announce("ble.link")
            return linkState()
        case "write":
            guard link == "ready" else { throw NSError(domain: "ble", code: 3, userInfo: [NSLocalizedDescriptionKey: "not connected"]) }
            for s in request["data"] as? [String] ?? [] {
                if let d = Data(base64Encoded: s) { txQueue.append(d) }
            }
            flush()
            return ["txQueued": txQueue.count]
        case "read":
            var out = linkState()
            out["data"] = rxBuf.base64EncodedString()
            rxBuf.removeAll(keepingCapacity: true)
            return out
        default:
            throw NSError(domain: "ble", code: 4, userInfo: [NSLocalizedDescriptionKey: "unknown op \(op)"])
        }
    }

    private func reset() {
        rxChar = nil
        info = ""
        error = ""
        rxBuf.removeAll()
        txQueue.removeAll()
        txBytes = 0
        rxBytes = 0
    }

    private func flush() {
        guard let p = peripheral, let ch = rxChar else { return }
        while !txQueue.isEmpty && p.canSendWriteWithoutResponse {
            let d = txQueue.removeFirst()
            p.writeValue(d, for: ch, type: .withoutResponse)
            txBytes += d.count
        }
    }

    // MARK: central
    func centralManagerDidUpdateState(_ c: CBCentralManager) {
        if c.state == .poweredOn && scanning {
            c.scanForPeripherals(withServices: [SERVICE], options: [CBCentralManagerScanOptionAllowDuplicatesKey: true])
        }
        if c.state != .poweredOn && link != "idle" {
            link = "failed"
            error = "Bluetooth is \(adapterState())"
        }
        announce("ble.scan")
        announce("ble.link")
    }

    func centralManager(_ c: CBCentralManager, didDiscover p: CBPeripheral, advertisementData ad: [String: Any], rssi: NSNumber) {
        let name = (ad[CBAdvertisementDataLocalNameKey] as? String) ?? p.name ?? "can-adjust"
        let isNew = seen[p.identifier] == nil
        seen[p.identifier] = (p, name, rssi.intValue, Date().timeIntervalSince1970)
        if isNew { announce("ble.scan") }
    }

    func centralManager(_ c: CBCentralManager, didConnect p: CBPeripheral) {
        link = "discovering"
        p.discoverServices([SERVICE])
        announce("ble.link")
    }

    func centralManager(_ c: CBCentralManager, didFailToConnect p: CBPeripheral, error e: Error?) {
        link = "failed"
        error = e?.localizedDescription ?? "connection failed"
        announce("ble.link")
    }

    func centralManager(_ c: CBCentralManager, didDisconnectPeripheral p: CBPeripheral, error e: Error?) {
        guard p === peripheral else { return }
        if link != "idle" {
            link = "failed"
            error = e?.localizedDescription ?? "disconnected"
        }
        rxChar = nil
        txQueue.removeAll()
        announce("ble.link")
    }

    // MARK: peripheral
    func peripheral(_ p: CBPeripheral, didDiscoverServices e: Error?) {
        guard let s = p.services?.first(where: { $0.uuid == SERVICE }) else {
            link = "failed"; error = e?.localizedDescription ?? "can-adjust service not found"; announce("ble.link"); return
        }
        p.discoverCharacteristics([RX, TX, INFO], for: s)
    }

    func peripheral(_ p: CBPeripheral, didDiscoverCharacteristicsFor s: CBService, error e: Error?) {
        for ch in s.characteristics ?? [] {
            if ch.uuid == RX { rxChar = ch }
            if ch.uuid == TX { p.setNotifyValue(true, for: ch) }
            if ch.uuid == INFO { p.readValue(for: ch) }
        }
        if rxChar == nil { link = "failed"; error = "RX characteristic missing"; announce("ble.link") }
    }

    func peripheral(_ p: CBPeripheral, didUpdateNotificationStateFor ch: CBCharacteristic, error e: Error?) {
        if ch.uuid == TX {
            if let e { link = "failed"; error = e.localizedDescription } else { link = "ready" }
            announce("ble.link")
        }
    }

    func peripheral(_ p: CBPeripheral, didUpdateValueFor ch: CBCharacteristic, error e: Error?) {
        guard let v = ch.value else { return }
        if ch.uuid == TX {
            rxBytes += v.count
            if rxBuf.count > 4 << 20 { dropped += v.count; return } // the app stopped reading
            rxBuf.append(v)
            announce("ble.link")
        } else if ch.uuid == INFO {
            info = String(data: v, encoding: .utf8) ?? ""
            announce("ble.link")
        }
    }

    func peripheralIsReady(toSendWriteWithoutResponse p: CBPeripheral) {
        flush()
    }

    func close() {
        if let p = peripheral { central?.cancelPeripheralConnection(p) }
        central?.stopScan()
    }
}

final class CanAdjustBle: ExactModule {
    private lazy var link: BleLink = {
        let l = BleLink()
        l.changed = { [weak self] topic in self?.context.changed(topic) }
        return l
    }()

    /// Under the agent the radio is replaced by an adapter that is off, unless
    /// the app was built with CANADJUST_REAL_BLE=1 (hardware-in-the-loop tests).
    override func call(_ request: [String: Any]) throws -> [String: Any] {
        let real = (request["real"] as? Bool ?? false) || ProcessInfo.processInfo.environment["CANADJUST_REAL_BLE"] == "1"
        return try link.call(request, agent: context.agent && !real)
    }

    override func later(_ request: [String: Any], reply: ExactReply) {
        do { reply.send(try call(request)) } catch { reply.fail(error.localizedDescription) }
    }

    override func destroy() {
        link.close()
    }
}

let exactModule: ExactModule.Type = CanAdjustBle.self
