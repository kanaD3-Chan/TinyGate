//! Thin facade over the `tg_wifi` station driver.
use crate::drivers::lease::check;
use anyhow::Result;
use esp_idf_svc::sys;
use log::{info, warn};
use std::ffi::CString;

/// `WIFI_PS_NONE`: keep STA awake during Wi-Fi coexistence slices instead of
/// adding DTIM/modem-sleep latency (main-powered gateway).
const WIFI_PS_NONE: u8 = 0;

/// Raise STA beacon-inactivity threshold from the 6 s SDK default to 10 s so
/// brief 2.4 GHz coexistence contention with BLE/Zigbee does not cause false
/// `WIFI_REASON_BEACON_TIMEOUT` disconnects while real outages still trip promptly.
const WIFI_STA_INACTIVE_TIME_SEC: u16 = 10;

/// Live snapshot mapped from `tg_wifi_status_t`.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct WifiStatus {
    pub initialized: bool,
    pub scanning: bool,
    pub connecting: bool,
    pub disconnecting: bool,
    pub associated: bool,
    pub has_ip: bool,
    pub ipv4: [u8; 4],
    pub rssi: i8,
    pub disconnect_reason: u16,
    pub last_error: i32,
}

pub(crate) fn init() -> Result<()> {
    check(unsafe { sys::tg_wifi_init() }, "Wi-Fi init")?;
    // Disable 802.11ax HE on STA so single-antenna 2.4 GHz coexistence with
    // BLE/Zigbee stays on 11b/g/n without TWT/HE BlockAck teardown loops.
    if let Err(err) = check(
        unsafe {
            sys::esp_wifi_set_protocol(
                sys::wifi_interface_t_WIFI_IF_STA,
                (sys::WIFI_PROTOCOL_11B | sys::WIFI_PROTOCOL_11G | sys::WIFI_PROTOCOL_11N) as u8,
            )
        },
        "Wi-Fi set protocol 11b/g/n",
    ) {
        warn!("Wi-Fi protocol tuning failed: {err:#}");
    }
    if let Err(err) = configure_keepalive() {
        warn!("Wi-Fi keepalive tuning failed: {err:#}");
    }
    Ok(())
}

/// Apply low-latency power-save (`WIFI_PS_NONE`) and coexistence beacon
/// keepalive timeout on the initialized station interface.
pub(crate) fn configure_keepalive() -> Result<()> {
    apply_runtime_keepalive()?;
    info!(
        "Wi-Fi keepalive configured: proto=11bgn, ps=NONE, inactive_timeout={WIFI_STA_INACTIVE_TIME_SEC}s"
    );
    Ok(())
}

/// Re-assert `WIFI_PS_NONE` and beacon inactivity threshold across reconnects.
pub(crate) fn apply_runtime_keepalive() -> Result<()> {
    check(
        unsafe { sys::tg_wifi_set_power_save(WIFI_PS_NONE) },
        "Wi-Fi set power save NONE",
    )?;
    check(
        unsafe {
            sys::esp_wifi_set_inactive_time(
                sys::wifi_interface_t_WIFI_IF_STA,
                WIFI_STA_INACTIVE_TIME_SEC,
            )
        },
        "Wi-Fi set STA inactive time",
    )?;
    Ok(())
}

pub(crate) fn connect(ssid: &str, password: &str) -> Result<()> {
    let ssid = CString::new(ssid)?;
    let password = CString::new(password)?;
    check(
        unsafe { sys::tg_wifi_connect(ssid.as_ptr(), password.as_ptr()) },
        "Wi-Fi connect",
    )
}

pub(crate) fn disconnect() -> Result<()> {
    check(unsafe { sys::tg_wifi_disconnect() }, "Wi-Fi disconnect")
}

/// `(has_ip, ipv4)` snapshot.
pub(crate) fn status() -> (bool, [u8; 4]) {
    let state = full_status();
    (state.has_ip, state.ipv4)
}

/// Full station state snapshot from `tg_wifi`.
pub(crate) fn full_status() -> WifiStatus {
    // SAFETY: plain-data status struct filled by the C API.
    let mut raw: sys::tg_wifi_status_t = unsafe { core::mem::zeroed() };
    if unsafe { sys::tg_wifi_get_status(&mut raw) } != 0 {
        return WifiStatus::default();
    }
    WifiStatus {
        initialized: raw.initialized,
        scanning: raw.scanning,
        connecting: raw.connecting,
        disconnecting: raw.disconnecting,
        associated: raw.associated,
        has_ip: raw.has_ip,
        ipv4: raw.ipv4,
        rssi: raw.rssi,
        disconnect_reason: raw.disconnect_reason,
        last_error: raw.last_error,
    }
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
