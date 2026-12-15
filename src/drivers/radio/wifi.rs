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

pub(crate) fn save_credentials(ssid: &str, password: &str) -> Result<()> {
    let ssid = CString::new(ssid)?;
    let password = CString::new(password)?;
    check(
        unsafe { sys::tg_wifi_save_credentials(ssid.as_ptr(), password.as_ptr()) },
        "Wi-Fi save credentials",
    )
}

pub(crate) fn load_credentials() -> Result<Option<(String, String)>> {
    // SAFETY: plain char buffers; C validates and NUL-terminates both fields.
    let mut raw: sys::tg_wifi_credentials_t = unsafe { core::mem::zeroed() };
    let code = unsafe { sys::tg_wifi_load_credentials(&mut raw) };
    if code == sys::ESP_ERR_NVS_NOT_FOUND {
        return Ok(None);
    }
    check(code, "Wi-Fi load credentials")?;
    let ssid_bytes: Vec<u8> = raw
        .ssid
        .iter()
        .take_while(|&&byte| byte != 0)
        .map(|&byte| byte as u8)
        .collect();
    let password_bytes: Vec<u8> = raw
        .password
        .iter()
        .take_while(|&&byte| byte != 0)
        .map(|&byte| byte as u8)
        .collect();
    Ok(Some((
        String::from_utf8(ssid_bytes)?,
        String::from_utf8(password_bytes)?,
    )))
}
