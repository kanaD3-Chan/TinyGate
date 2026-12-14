//! Thin facade over the `tg_ble` provisioning peripheral.
use crate::drivers::lease::check;
use anyhow::Result;
use esp_idf_svc::sys;
use std::ffi::CString;

pub(crate) const KIND_WIFI: u8 = sys::TG_BLE_PROV_WIFI as u8;
pub(crate) const KIND_TERMINAL: u8 = sys::TG_BLE_PROV_TERMINAL as u8;

/// Start the NimBLE host (central + peripheral roles).
pub(crate) fn init() -> Result<()> {
    check(unsafe { sys::tg_ble_init() }, "BLE init")
}

pub(crate) fn ready() -> bool {
    // SAFETY: plain-data status struct filled by the C API.
    let mut status: sys::tg_ble_status_t = unsafe { core::mem::zeroed() };
    (unsafe { sys::tg_ble_get_status(&mut status) }) == 0 && status.ready
}

pub(crate) fn prov_start(name: &str) -> Result<()> {
    let name = CString::new(name)?;
    check(
        unsafe { sys::tg_ble_prov_start(name.as_ptr()) },
        "BLE provisioning start",
    )
}

/// Next queued provisioning write, or `None`.
pub(crate) fn prov_poll() -> Option<(u8, String)> {
    // SAFETY: plain-data event struct; the C call copies at most 128 bytes.
    let mut event: sys::tg_ble_prov_event_t = unsafe { core::mem::zeroed() };
    if unsafe { sys::tg_ble_prov_poll(&mut event) } != 0 {
        return None;
    }
    let len = usize::from(event.len).min(event.data.len());
    let bytes: Vec<u8> = event.data[..len].iter().map(|&b| b as u8).collect();
    Some((event.kind, String::from_utf8_lossy(&bytes).into_owned()))
}

pub(crate) fn prov_notify(text: &str) -> Result<()> {
    let text = CString::new(text)?;
    check(
        unsafe { sys::tg_ble_prov_notify(text.as_ptr()) },
        "BLE provisioning notify",
    )
}

/// Connect to a BLE terminal (address in NimBLE little-endian order).
pub(crate) fn connect(address: [u8; 6], address_type: u8) -> Result<()> {
    check(
        unsafe { sys::tg_ble_connect(address.as_ptr(), address_type) },
        "BLE terminal connect",
    )
}
