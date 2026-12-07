// can-adjust BLE link for Android: the same ops as modules/apple/Ble.swift
// (scan, devices, connect, disconnect, write, read, state) and the same topics
// ("ble.scan", "ble.link"). Writes are queued and released one at a time:
// Android allows one outstanding GATT operation per connection.
package exact.app

import android.annotation.SuppressLint
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothDevice
import android.bluetooth.BluetoothGatt
import android.bluetooth.BluetoothGattCallback
import android.bluetooth.BluetoothGattCharacteristic
import android.bluetooth.BluetoothGattDescriptor
import android.bluetooth.BluetoothManager
import android.bluetooth.BluetoothProfile
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanFilter
import android.bluetooth.le.ScanResult
import android.bluetooth.le.ScanSettings
import android.os.Build
import android.os.ParcelUuid
import android.util.Base64
import dev.exact.canvas.ExactModule
import org.json.JSONArray
import org.json.JSONObject
import java.io.ByteArrayOutputStream
import java.util.UUID
import java.util.concurrent.ConcurrentLinkedQueue

private val SERVICE: UUID = UUID.fromString("5ca1ab1e-ca0d-4d57-9a4e-000000000000")
private val RX: UUID = UUID.fromString("5ca1ab1e-ca0d-4d57-9a4e-000000000001")
private val TX: UUID = UUID.fromString("5ca1ab1e-ca0d-4d57-9a4e-000000000002")
private val INFO: UUID = UUID.fromString("5ca1ab1e-ca0d-4d57-9a4e-000000000003")
private val CCCD: UUID = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb")

@SuppressLint("MissingPermission")
class Module : ExactModule() {
    private data class Seen(val device: BluetoothDevice, val name: String, var rssi: Int, var at: Long)

    private val seen = HashMap<String, Seen>()
    private var scanning = false
    private var gatt: BluetoothGatt? = null
    private var rxChar: BluetoothGattCharacteristic? = null
    private var link = "idle"
    private var error = ""
    private var info = ""
    private var mtu = 23
    private val rxBuf = ByteArrayOutputStream()
    private val txQueue = ConcurrentLinkedQueue<ByteArray>()
    private var writing = false

    private val adapter: BluetoothAdapter?
        get() = context.application.getSystemService(BluetoothManager::class.java)?.adapter

    private fun adapterState(): String = when {
        adapter == null -> "unsupported"
        adapter!!.isEnabled -> "on"
        else -> "off"
    }

    private fun state(): JSONObject = JSONObject()
        .put("adapter", adapterState()).put("scanning", scanning).put("link", link).put("error", error)
        .put("id", gatt?.device?.address ?: "").put("name", gatt?.device?.name ?: "").put("info", info)
        .put("mtu", mtu).put("txQueued", txQueue.size).put("txBytes", 0).put("rxBytes", 0)

    private val scanCb = object : ScanCallback() {
        override fun onScanResult(callbackType: Int, r: ScanResult) {
            val id = r.device.address
            val isNew = !seen.containsKey(id)
            seen[id] = Seen(r.device, r.scanRecord?.deviceName ?: r.device.name ?: "can-adjust", r.rssi, System.currentTimeMillis())
            if (isNew) context.changed("ble.scan")
        }
    }

    override fun call(request: JSONObject): JSONObject {
        if (context.agent && !request.optBoolean("real")) return state().put("adapter", "unsupported").put("devices", JSONArray()).put("data", "")
        when (val op = request.optString("op")) {
            "state" -> return state()
            "scan" -> {
                val on = request.optBoolean("on", true)
                val scanner = adapter?.bluetoothLeScanner
                if (on && !scanning && scanner != null) {
                    val filter = ScanFilter.Builder().setServiceUuid(ParcelUuid(SERVICE)).build()
                    scanner.startScan(listOf(filter), ScanSettings.Builder().setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY).build(), scanCb)
                    scanning = true
                } else if (!on && scanning) {
                    scanner?.stopScan(scanCb)
                    scanning = false
                }
                return state()
            }
            "devices" -> {
                val now = System.currentTimeMillis()
                val list = JSONArray()
                seen.values.filter { now - it.at < 15000 }.sortedByDescending { it.rssi }
                    .forEach { list.put(JSONObject().put("id", it.device.address).put("name", it.name).put("rssi", it.rssi)) }
                return JSONObject().put("devices", list)
            }
            "connect" -> {
                val id = request.optString("id")
                val device = seen[id]?.device ?: adapter?.getRemoteDevice(id) ?: throw IllegalArgumentException("device not found; scan first")
                gatt?.close()
                reset()
                if (scanning) { adapter?.bluetoothLeScanner?.stopScan(scanCb); scanning = false }
                link = "connecting"
                gatt = device.connectGatt(context.application, false, callback, BluetoothDevice.TRANSPORT_LE)
                return state()
            }
            "disconnect" -> {
                gatt?.disconnect(); gatt?.close(); gatt = null
                reset(); link = "idle"
                context.changed("ble.link")
                return state()
            }
            "write" -> {
                if (link != "ready") throw IllegalStateException("not connected")
                val data = request.optJSONArray("data") ?: JSONArray()
                for (i in 0 until data.length()) txQueue.add(Base64.decode(data.getString(i), Base64.NO_WRAP))
                pumpWrites()
                return JSONObject().put("txQueued", txQueue.size)
            }
            "read" -> {
                val out = state()
                synchronized(rxBuf) {
                    out.put("data", Base64.encodeToString(rxBuf.toByteArray(), Base64.NO_WRAP))
                    rxBuf.reset()
                }
                return out
            }
            else -> throw IllegalArgumentException("unknown op $op")
        }
    }

    private fun reset() {
        rxChar = null; info = ""; error = ""; mtu = 23; writing = false
        txQueue.clear()
        synchronized(rxBuf) { rxBuf.reset() }
    }

    @Suppress("DEPRECATION")
    private fun pumpWrites() {
        val g = gatt ?: return
        val ch = rxChar ?: return
        if (writing) return
        val next = txQueue.poll() ?: return
        writing = true
        if (Build.VERSION.SDK_INT >= 33) g.writeCharacteristic(ch, next, BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE)
        else { ch.writeType = BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE; ch.value = next; g.writeCharacteristic(ch) }
    }

    private val callback = object : BluetoothGattCallback() {
        override fun onConnectionStateChange(g: BluetoothGatt, status: Int, newState: Int) {
            if (newState == BluetoothProfile.STATE_CONNECTED) {
                link = "discovering"
                g.requestConnectionPriority(BluetoothGatt.CONNECTION_PRIORITY_HIGH)
                g.requestMtu(247)
            } else if (newState == BluetoothProfile.STATE_DISCONNECTED && link != "idle") {
                link = "failed"; error = "disconnected (status $status)"
            }
            context.changed("ble.link")
        }

        override fun onMtuChanged(g: BluetoothGatt, value: Int, status: Int) {
            mtu = value
            g.discoverServices()
        }

        @Suppress("DEPRECATION")
        override fun onServicesDiscovered(g: BluetoothGatt, status: Int) {
            val s = g.getService(SERVICE) ?: run { link = "failed"; error = "can-adjust service not found"; context.changed("ble.link"); return }
            rxChar = s.getCharacteristic(RX)
            val tx = s.getCharacteristic(TX)
            g.setCharacteristicNotification(tx, true)
            val d = tx.getDescriptor(CCCD)
            if (Build.VERSION.SDK_INT >= 33) g.writeDescriptor(d, BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE)
            else { d.value = BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE; g.writeDescriptor(d) }
        }

        override fun onDescriptorWrite(g: BluetoothGatt, d: BluetoothGattDescriptor, status: Int) {
            link = if (status == BluetoothGatt.GATT_SUCCESS) "ready" else "failed"
            if (status != BluetoothGatt.GATT_SUCCESS) error = "could not subscribe (status $status)"
            g.getService(SERVICE)?.getCharacteristic(INFO)?.let { g.readCharacteristic(it) }
            context.changed("ble.link")
        }

        override fun onCharacteristicWrite(g: BluetoothGatt, c: BluetoothGattCharacteristic, status: Int) {
            writing = false
            pumpWrites()
        }

        override fun onCharacteristicChanged(g: BluetoothGatt, c: BluetoothGattCharacteristic, value: ByteArray) {
            if (c.uuid == TX) {
                synchronized(rxBuf) { if (rxBuf.size() < (4 shl 20)) rxBuf.write(value) }
                context.changed("ble.link")
            }
        }

        @Deprecated("Android < 13")
        @Suppress("DEPRECATION")
        override fun onCharacteristicChanged(g: BluetoothGatt, c: BluetoothGattCharacteristic) {
            onCharacteristicChanged(g, c, c.value ?: return)
        }

        override fun onCharacteristicRead(g: BluetoothGatt, c: BluetoothGattCharacteristic, value: ByteArray, status: Int) {
            if (c.uuid == INFO) { info = String(value); context.changed("ble.link") }
        }
    }

    override fun destroy() {
        if (scanning) adapter?.bluetoothLeScanner?.stopScan(scanCb)
        gatt?.close()
    }
}
