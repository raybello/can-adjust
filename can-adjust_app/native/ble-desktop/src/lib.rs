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

/// C ABI version returned by `canadjust_ble_abi_version`.
pub const ABI_VERSION: u32 = 1;

#[derive(Default)]
struct State {
    adapter: Option<Adapter>,
    seen: HashMap<String, (Peripheral, String, i16)>,
    scanning: bool,
    link: String,
    error: String,
    id: String,
    name: String,
    peripheral: Option<Peripheral>,
    rx: Vec<u8>,
    tx_bytes: u64,
    rx_bytes: u64,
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
    json!({
        "adapter": if s.adapter.is_some() { "on" } else { "unknown" },
        "scanning": s.scanning,
        "link": s.link,
        "error": s.error,
        "id": s.id,
        "name": s.name,
        "mtu": 247,
        "info": "",
        "txQueued": 0,
        "txBytes": s.tx_bytes,
        "rxBytes": s.rx_bytes,
    })
}

async fn connect(id: String) -> Result<(), String> {
    let (p, name) = state()
        .lock()
        .unwrap()
        .seen
        .get(&id)
        .map(|x| (x.0.clone(), x.1.clone()))
        .ok_or("device not found; scan first")?;
    p.connect().await.map_err(|e| e.to_string())?;
    p.discover_services().await.map_err(|e| e.to_string())?;
    let chars = p.characteristics();
    let tx = chars.iter().find(|c| c.uuid == TX).ok_or("TX characteristic missing")?.clone();
    p.subscribe(&tx).await.map_err(|e| e.to_string())?;
    let mut notes = p.notifications().await.map_err(|e| e.to_string())?;
    rt().spawn(async move {
        while let Some(ValueNotification { uuid, value }) = notes.next().await {
            if uuid == TX {
                let mut s = state().lock().unwrap();
                s.rx_bytes += value.len() as u64;
                s.rx.extend_from_slice(&value);
                drop(s);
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
    s.id = id;
    s.name = name;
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
            let mut s = state().lock().unwrap();
            s.link = "idle".into();
            s.error.clear();
            s.id.clear();
            s.name.clear();
            s.rx.clear();
            Ok(snapshot(&s))
        }
        "write" => {
            let p = state().lock().unwrap().peripheral.clone().ok_or("not connected")?;
            let ch = p.characteristics().into_iter().find(|c| c.uuid == RX).ok_or("RX characteristic missing")?;
            let mut written = 0u64;
            for s in req["data"].as_array().cloned().unwrap_or_default() {
                let bytes = B64.decode(s.as_str().unwrap_or("")).map_err(|e| e.to_string())?;
                // btleplug waits for the stack to accept each write, so nothing is dropped
                rt().block_on(p.write(&ch, &bytes, WriteType::WithoutResponse)).map_err(|e| e.to_string())?;
                written += bytes.len() as u64;
            }
            state().lock().unwrap().tx_bytes += written;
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

/// Return the C ABI version implemented by this prebuilt library.
#[no_mangle]
pub extern "C" fn canadjust_ble_abi_version() -> u32 {
    ABI_VERSION
}

/// # Safety
/// `input` is a NUL-terminated UTF-8 JSON request. The result must be freed with `canadjust_ble_free`.
#[no_mangle]
pub unsafe extern "C" fn canadjust_ble_call(input: *const c_char) -> *mut c_char {
    let out = if input.is_null() {
        json!({ "error": "null input" })
    } else {
        match CStr::from_ptr(input).to_str() {
            Ok(s) => match serde_json::from_str::<Value>(s) {
                Ok(req) => match call(&req) {
                    Ok(v) => json!({ "ok": v }),
                    Err(e) => json!({ "error": e }),
                },
                Err(e) => json!({ "error": format!("invalid json: {e}") }),
            },
            Err(e) => json!({ "error": format!("invalid utf-8: {e}") }),
        }
    };
    CString::new(out.to_string()).unwrap().into_raw()
}

/// # Safety
/// `p` came from `canadjust_ble_call` (or is null).
#[no_mangle]
pub unsafe extern "C" fn canadjust_ble_free(p: *mut c_char) {
    if !p.is_null() {
        drop(CString::from_raw(p));
    }
}

#[no_mangle]
pub extern "C" fn canadjust_ble_set_notify(cb: Option<extern "C" fn(*const c_char)>) {
    *NOTIFY.lock().unwrap() = cb;
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::Mutex as StdMutex;

    /// Serialize tests that touch the process-global BLE state.
    fn test_lock() -> std::sync::MutexGuard<'static, ()> {
        static LOCK: OnceLock<StdMutex<()>> = OnceLock::new();
        LOCK.get_or_init(|| StdMutex::new(())).lock().unwrap_or_else(|e| e.into_inner())
    }

    fn reset_state() {
        let mut s = state().lock().unwrap();
        s.seen.clear();
        s.scanning = false;
        s.link = "idle".into();
        s.error.clear();
        s.id.clear();
        s.name.clear();
        s.peripheral = None;
        s.rx.clear();
        s.tx_bytes = 0;
        s.rx_bytes = 0;
    }

    fn ffi_call(payload: &str) -> Value {
        let c_in = CString::new(payload).unwrap();
        unsafe {
            let p = canadjust_ble_call(c_in.as_ptr());
            assert!(!p.is_null());
            let text = CStr::from_ptr(p).to_str().unwrap().to_owned();
            canadjust_ble_free(p);
            serde_json::from_str(&text).unwrap()
        }
    }

    #[test]
    fn abi_version_is_nonzero() {
        assert_eq!(canadjust_ble_abi_version(), ABI_VERSION);
        assert_eq!(ABI_VERSION, 1);
    }

    #[test]
    fn state_and_devices_return_expected_shape() {
        let _g = test_lock();
        reset_state();

        let st = ffi_call(r#"{"op":"state"}"#);
        let ok = st.get("ok").expect("state ok");
        assert_eq!(ok["link"], "idle");
        assert_eq!(ok["scanning"], false);
        assert_eq!(ok["mtu"], 247);
        assert_eq!(ok["id"], "");
        assert_eq!(ok["name"], "");
        assert_eq!(ok["txQueued"], 0);
        assert_eq!(ok["txBytes"], 0);
        assert_eq!(ok["rxBytes"], 0);

        let devs = ffi_call(r#"{"op":"devices"}"#);
        assert_eq!(devs["ok"]["devices"], json!([]));
    }

    #[test]
    fn read_drains_rx_buffer_as_base64() {
        let _g = test_lock();
        reset_state();
        {
            let mut s = state().lock().unwrap();
            s.rx.extend_from_slice(&[0xDE, 0xAD, 0xBE, 0xEF]);
            s.rx_bytes = 4;
        }

        let first = ffi_call(r#"{"op":"read"}"#);
        assert_eq!(first["ok"]["data"], B64.encode([0xDE, 0xAD, 0xBE, 0xEF]));
        assert_eq!(first["ok"]["rxBytes"], 4);

        let second = ffi_call(r#"{"op":"read"}"#);
        assert_eq!(second["ok"]["data"], "");
    }

    #[test]
    fn error_paths_and_null_safety() {
        let _g = test_lock();
        reset_state();

        let write_err = ffi_call(r#"{"op":"write","data":["AA=="]}"#);
        assert_eq!(write_err["error"], "not connected");

        let unknown = ffi_call(r#"{"op":"bogus"}"#);
        assert!(unknown["error"].as_str().unwrap().contains("unknown op bogus"));

        let bad_json = ffi_call("{not-json");
        assert!(bad_json["error"].as_str().unwrap().contains("invalid json"));

        let disc = ffi_call(r#"{"op":"disconnect"}"#);
        assert_eq!(disc["ok"]["link"], "idle");

        unsafe {
            let p = canadjust_ble_call(std::ptr::null());
            let text = CStr::from_ptr(p).to_str().unwrap().to_owned();
            canadjust_ble_free(p);
            let v: Value = serde_json::from_str(&text).unwrap();
            assert_eq!(v["error"], "null input");
            // Freeing null must be a safe no-op.
            canadjust_ble_free(std::ptr::null_mut());
        }
    }

    #[test]
    fn notify_callback_receives_topics_and_can_be_cleared() {
        let _g = test_lock();
        static TOPICS: OnceLock<StdMutex<Vec<String>>> = OnceLock::new();
        extern "C" fn capture(topic: *const c_char) {
            let s = unsafe { CStr::from_ptr(topic) }.to_string_lossy().into_owned();
            TOPICS.get_or_init(|| StdMutex::new(Vec::new())).lock().unwrap().push(s);
        }

        TOPICS.get_or_init(|| StdMutex::new(Vec::new())).lock().unwrap().clear();
        canadjust_ble_set_notify(Some(capture));
        announce("ble.scan");
        announce("ble.link");
        canadjust_ble_set_notify(None);
        announce("ble.link");

        let got = TOPICS.get().unwrap().lock().unwrap().clone();
        assert_eq!(got, vec!["ble.scan".to_string(), "ble.link".to_string()]);
    }
}
