//! Thin facade over the `tg_ble` provisioning peripheral.
use crate::drivers::lease::check;
use anyhow::Result;
use esp_idf_svc::sys;
use std::ffi::CString;

pub(crate) const KIND_WIFI: u8 = sys::TG_BLE_PROV_WIFI as u8;
pub(crate) const KIND_TERMINAL: u8 = sys::TG_BLE_PROV_TERMINAL as u8;

const SCAN_INTERVAL_UNITS: u16 = 160; // 100 ms
const SCAN_WINDOW_UNITS: u16 = 80; // 50 ms, active scan

pub(crate) enum ScanEvent {
    Report {
        address: [u8; 6],
        address_type: u8,
        rssi: i8,
        data: Vec<u8>,
    },
    Complete(i32),
    Reset(i32),
}

pub(crate) enum GattEvent {
    Link {
        connection: u16,
        status: i32,
    },
    Unlink {
        connection: u16,
        reason: i32,
    },
    Other,
}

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
    let bytes: Vec<u8> = event.data[..len].to_vec();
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

/// Start one finite BLE scan for compatible terminal advertisements.
pub(crate) fn scan_start(duration_ms: u32) -> Result<()> {
    let config = sys::tg_ble_scan_config_t {
        duration_ms,
        interval_units: SCAN_INTERVAL_UNITS,
        window_units: SCAN_WINDOW_UNITS,
        active: true,
        filter_duplicates: false,
    };
    check(unsafe { sys::tg_ble_scan_start(&config) }, "BLE scan start")
}

/// Next queued scan event, or `None`.
pub(crate) fn poll_scan_event() -> Result<Option<ScanEvent>> {
    let mut raw: sys::tg_ble_event_t = unsafe { core::mem::zeroed() };
    let code = unsafe { sys::tg_ble_poll_event(&mut raw) };
    if code == sys::ESP_ERR_NOT_FOUND {
        return Ok(None);
    }
    check(code, "BLE scan event")?;
    let event = match u32::from(raw.kind) {
        sys::TG_BLE_EVENT_REPORT => {
            let len = usize::from(raw.data_len).min(raw.data.len());
            ScanEvent::Report {
                address: raw.address,
                address_type: raw.address_type,
                rssi: raw.rssi,
                // SAFETY: `len` is clamped to the fixed C array length above.
                data: raw.data[..len].to_vec(),
            }
        }
        sys::TG_BLE_EVENT_COMPLETE => ScanEvent::Complete(raw.reason),
        sys::TG_BLE_EVENT_RESET => ScanEvent::Reset(raw.reason),
        other => anyhow::bail!("Unknown BLE scan event kind: {other}"),
    };
    Ok(Some(event))
}

/// Next queued central GATT event, or `None`.
pub(crate) fn poll_gatt_event() -> Result<Option<GattEvent>> {
    let mut raw: sys::tg_ble_gatt_event_t = unsafe { core::mem::zeroed() };
    let code = unsafe { sys::tg_ble_poll_gatt(&mut raw) };
    if code == sys::ESP_ERR_NOT_FOUND {
        return Ok(None);
    }
    check(code, "BLE GATT event")?;
    let event = match u32::from(raw.kind) {
        sys::TG_BLE_LINK => GattEvent::Link {
            connection: raw.connection,
            status: raw.status,
        },
        sys::TG_BLE_UNLINK => GattEvent::Unlink {
            connection: raw.connection,
            reason: raw.status,
        },
        _ => GattEvent::Other,
    };
    Ok(Some(event))
}
