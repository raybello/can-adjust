//! Exact native-module shim for Linux and Windows: names only `exact_js` and
//! `std` (Exact's rule for package shims) and calls the prebuilt
//! `canadjust_ble` library (this crate, built as a cdylib per target) through
//! its C ABI. Ops and topics are the Swift/Kotlin modules'.
use exact_js::{Changed, Json, NativeModule, NativeStorage};
use std::ffi::{c_char, CStr, CString};
use std::sync::Mutex;

#[link(name = "canadjust_ble")]
extern "C" {
    fn canadjust_ble_call(input: *const c_char) -> *mut c_char;
    fn canadjust_ble_free(p: *mut c_char);
    fn canadjust_ble_set_notify(cb: extern "C" fn(*const c_char));
}

static CHANGED: Mutex<Option<Changed>> = Mutex::new(None);
extern "C" fn notify(topic: *const c_char) {
    let t = unsafe { CStr::from_ptr(topic) }.to_string_lossy().into_owned();
    if let Some(c) = CHANGED.lock().unwrap().as_ref() {
        c(&t);
    }
}

pub struct CanAdjustBle;

impl CanAdjustBle {
    pub fn new(_app: &str) -> Self {
        unsafe { canadjust_ble_set_notify(notify) };
        CanAdjustBle
    }
}

impl NativeModule for CanAdjustBle {
    fn configure_storage(&mut self, _storage: NativeStorage) -> Result<(), String> {
        Ok(())
    }

    fn call(&mut self, request: &Json) -> Result<Json, String> {
        let input = CString::new(request.to_string()).map_err(|e| e.to_string())?;
        let out = unsafe {
            let p = canadjust_ble_call(input.as_ptr());
            let s = CStr::from_ptr(p).to_string_lossy().into_owned();
            canadjust_ble_free(p);
            s
        };
        let v: Json = exact_js::json!(null);
        let parsed: Json = out.parse::<Json>().unwrap_or(v);
        match parsed.get("ok") {
            Some(ok) => Ok(ok.clone()),
            None => Err(parsed["error"].as_str().unwrap_or("BLE call failed").to_string()),
        }
    }

    fn changes(&mut self, changed: Changed) {
        *CHANGED.lock().unwrap() = Some(changed);
    }
}
