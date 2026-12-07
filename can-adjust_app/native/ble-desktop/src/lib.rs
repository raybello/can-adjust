//! can-adjust BLE link for Linux (BlueZ) and Windows (WinRT) through btleplug.
//!
//! Same JSON ops as the Swift and Kotlin modules (scan, devices, connect,
//! disconnect, write, read, state). Exposed as one C function so the Exact
//! shim (std-only, see shim/lib.rs) can link it:
//!   `canadjust_ble_call(json_in) -> json_out` (free with `canadjust_ble_free`)
//! plus `canadjust_ble_set_notify(cb)` to announce "ble.scan" / "ble.link".
use base64::{engine::general_purpose::STANDARD as B64, Engine};
use btleplug::api::{Central, CentralEvent, Manager as _, Peripheral as _, ScanFilter, ValueNotification, WriteType};
use btleplug::platform::{Adapter, Manager, Peripheral};
use futures::StreamExt;
use serde_json::{json, Value};
use std::collections::HashMap;
use std::ffi::{c_char, CStr, CString};
use std::sync::{Mutex, OnceLock};
use uuid::Uuid;

const SERVICE: Uuid = Uuid::from_u128(0x5ca1ab1e_ca0d_4d57_9a4e_000000000000);
const RX: Uuid = Uuid::from_u128(0x5ca1ab1e_ca0d_4d57_9a4e_000000000001);
const TX: Uuid = Uuid::from_u128(0x5ca1ab1e_ca0d_4d57_9a4e_000000000002);

#[derive(Default)]
struct State {
    adapter: Option<Adapter>,
    seen: HashMap<String, (Peripheral, String, i16)>,
    scanning: bool,
    link: String,
    error: String,
    peripheral: Option<Peripheral>,
    rx: Vec<u8>,
}

fn rt() -> &'static tokio::runtime::Runtime {
    static RT: OnceLock<tokio::runtime::Runtime> = OnceLock::new();
    RT.get_or_init(|| tokio::runtime::Builder::new_multi_thread().worker_threads(2).enable_all().build().expect("tokio"))
}
fn state() -> &'static Mutex<State> {
    static S: OnceLock<Mutex<State>> = OnceLock::new();
    S.get_or_init(|| Mutex::new(State { link: "idle".into(), ..Default::default() }))
}
static NOTIFY: Mutex<Option<extern "C" fn(*const c_char)>> = Mutex::new(None);
fn announce(topic: &str) {
    if let Some(cb) = *NOTIFY.lock().unwrap() {
        let t = CString::new(topic).unwrap();
        cb(t.as_ptr());
    }
}

async fn adapter() -> Result<Adapter, String> {
    if let Some(a) = state().lock().unwrap().adapter.clone() {
        return Ok(a);
    }
    let m = Manager::new().await.map_err(|e| e.to_string())?;
    let a = m.adapters().await.map_err(|e| e.to_string())?.into_iter().next().ok_or("no Bluetooth adapter")?;
    let events = a.events().await.map_err(|e| e.to_string())?;
    let a2 = a.clone();
    rt().spawn(async move {
        let mut events = events;
        while let Some(ev) = events.next().await {
            if let CentralEvent::DeviceDiscovered(id) | CentralEvent::DeviceUpdated(id) = ev {
                if let Ok(p) = a2.peripheral(&id).await {
                    if let Ok(Some(props)) = p.properties().await {
                        if props.services.contains(&SERVICE) {
                            let name = props.local_name.unwrap_or_else(|| "can-adjust".into());
                            let fresh = state().lock().unwrap().seen.insert(id.to_string(), (p, name, props.rssi.unwrap_or(0))).is_none();
                            if fresh {
                                announce("ble.scan");
                            }
                        }
                    }
                }
            }
        }
    });
    state().lock().unwrap().adapter = Some(a.clone());
    Ok(a)
}

fn snapshot(s: &State) -> Value {
    json!({ "adapter": if s.adapter.is_some() { "on" } else { "unknown" }, "scanning": s.scanning, "link": s.link, "error": s.error,
            "mtu": 247, "info": "", "txQueued": 0, "txBytes": 0, "rxBytes": 0 })
}

async fn connect(id: String) -> Result<(), String> {
    let p = state().lock().unwrap().seen.get(&id).map(|x| x.0.clone()).ok_or("device not found; scan first")?;
    p.connect().await.map_err(|e| e.to_string())?;
    p.discover_services().await.map_err(|e| e.to_string())?;
    let chars = p.characteristics();
    let tx = chars.iter().find(|c| c.uuid == TX).ok_or("TX characteristic missing")?.clone();
    p.subscribe(&tx).await.map_err(|e| e.to_string())?;
    let mut notes = p.notifications().await.map_err(|e| e.to_string())?;
    rt().spawn(async move {
        while let Some(ValueNotification { uuid, value }) = notes.next().await {
            if uuid == TX {
                state().lock().unwrap().rx.extend_from_slice(&value);
                announce("ble.link");
            }
        }
        let mut s = state().lock().unwrap();
        if s.link == "ready" {
            s.link = "failed".into();
            s.error = "disconnected".into();
        }
        drop(s);
        announce("ble.link");
    });
    let mut s = state().lock().unwrap();
    s.peripheral = Some(p);
    s.link = "ready".into();
    Ok(())
}

fn call(req: &Value) -> Result<Value, String> {
    let op = req["op"].as_str().unwrap_or("");
    match op {
        "state" => Ok(snapshot(&state().lock().unwrap())),
        "scan" => {
            let on = req["on"].as_bool().unwrap_or(true);
            let a = rt().block_on(adapter())?;
            if on {
                rt().block_on(a.start_scan(ScanFilter { services: vec![SERVICE] })).map_err(|e| e.to_string())?;
            } else {
                rt().block_on(a.stop_scan()).map_err(|e| e.to_string())?;
            }
            state().lock().unwrap().scanning = on;
            Ok(snapshot(&state().lock().unwrap()))
        }
        "devices" => {
            let s = state().lock().unwrap();
            let mut list: Vec<Value> = s.seen.iter().map(|(id, (_, n, r))| json!({"id": id, "name": n, "rssi": r})).collect();
            list.sort_by_key(|v| -v["rssi"].as_i64().unwrap_or(0));
            Ok(json!({ "devices": list }))
        }
        "connect" => {
            let id = req["id"].as_str().unwrap_or("").to_string();
            {
                let mut s = state().lock().unwrap();
                s.link = "connecting".into();
                s.error.clear();
                s.rx.clear();
            }
            rt().spawn(async move {
                if let Err(e) = connect(id).await {
                    let mut s = state().lock().unwrap();
                    s.link = "failed".into();
                    s.error = e;
                }
                announce("ble.link");
            });
            Ok(snapshot(&state().lock().unwrap()))
        }
        "disconnect" => {
            let p = state().lock().unwrap().peripheral.take();
            if let Some(p) = p {
                let _ = rt().block_on(p.disconnect());
            }
            state().lock().unwrap().link = "idle".into();
            Ok(snapshot(&state().lock().unwrap()))
        }
        "write" => {
            let p = state().lock().unwrap().peripheral.clone().ok_or("not connected")?;
            let ch = p.characteristics().into_iter().find(|c| c.uuid == RX).ok_or("RX characteristic missing")?;
            for s in req["data"].as_array().cloned().unwrap_or_default() {
                let bytes = B64.decode(s.as_str().unwrap_or("")).map_err(|e| e.to_string())?;
                // btleplug waits for the stack to accept each write, so nothing is dropped
                rt().block_on(p.write(&ch, &bytes, WriteType::WithoutResponse)).map_err(|e| e.to_string())?;
            }
            Ok(json!({ "txQueued": 0 }))
        }
        "read" => {
            let mut s = state().lock().unwrap();
            let mut out = snapshot(&s);
            out["data"] = Value::String(B64.encode(std::mem::take(&mut s.rx)));
            Ok(out)
        }
        _ => Err(format!("unknown op {op}")),
    }
}

/// # Safety
/// `input` is a NUL-terminated UTF-8 JSON request. The result must be freed with `canadjust_ble_free`.
#[no_mangle]
pub unsafe extern "C" fn canadjust_ble_call(input: *const c_char) -> *mut c_char {
    let req: Value = CStr::from_ptr(input).to_str().ok().and_then(|s| serde_json::from_str(s).ok()).unwrap_or(Value::Null);
    let out = match call(&req) {
        Ok(v) => json!({ "ok": v }),
        Err(e) => json!({ "error": e }),
    };
    CString::new(out.to_string()).unwrap().into_raw()
}

/// # Safety
/// `p` came from `canadjust_ble_call`.
#[no_mangle]
pub unsafe extern "C" fn canadjust_ble_free(p: *mut c_char) {
    if !p.is_null() {
        drop(CString::from_raw(p));
    }
}

#[no_mangle]
pub extern "C" fn canadjust_ble_set_notify(cb: extern "C" fn(*const c_char)) {
    *NOTIFY.lock().unwrap() = Some(cb);
}
