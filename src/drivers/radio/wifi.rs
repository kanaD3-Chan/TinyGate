//! Thin facade over the `tg_wifi` station driver.
use crate::drivers::lease::check;
use anyhow::Result;
use esp_idf_svc::sys;
use std::ffi::CString;

pub(crate) fn init() -> Result<()> {
    check(unsafe { sys::tg_wifi_init() }, "Wi-Fi init")
}

pub(crate) fn connect(ssid: &str, password: &str) -> Result<()> {
    let ssid = CString::new(ssid)?;
    let password = CString::new(password)?;
    check(
        unsafe { sys::tg_wifi_connect(ssid.as_ptr(), password.as_ptr()) },
        "Wi-Fi connect",
    )
}

/// `(has_ip, ipv4)` snapshot.
pub(crate) fn status() -> (bool, [u8; 4]) {
    // SAFETY: plain-data status struct filled by the C API.
    let mut status: sys::tg_wifi_status_t = unsafe { core::mem::zeroed() };
    if unsafe { sys::tg_wifi_get_status(&mut status) } != 0 {
        return (false, [0; 4]);
    }
    (status.has_ip, status.ipv4)
}
