//! Thin facade over the `tg_ble` provisioning peripheral.
use crate::drivers::lease::check;
use anyhow::Result;
use esp_idf_svc::sys;
use std::ffi::CString;

pub(crate) const KIND_WIFI: u8 = sys::TG_BLE_PROV_WIFI as u8;
pub(crate) const KIND_TERMINAL: u8 = sys::TG_BLE_PROV_TERMINAL as u8;

const SCAN_INTERVAL_UNITS: u16 = 160; // 100 ms
const SCAN_WINDOW_UNITS: u16 = 40; // 25 ms, active scan (25% duty)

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
    Service {
        connection: u16,
        start: u16,
        end: u16,
        uuid: String,
        request_id: u32,
    },
    Characteristic {
        connection: u16,
        handle: u16,
        uuid: String,
        request_id: u32,
    },
    Descriptor {
        connection: u16,
        handle: u16,
        uuid: String,
        request_id: u32,
    },
    Value {
        connection: u16,
        handle: u16,
        data: Vec<u8>,
        request_id: u32,
        status: i32,
    },
    OperationDone {
        connection: u16,
        request_id: u32,
        status: i32,
    },
    Notification {
        connection: u16,
        handle: u16,
        data: Vec<u8>,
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
                data: raw.data[..len].to_vec(),
            }
        }
        sys::TG_BLE_EVENT_COMPLETE => ScanEvent::Complete(raw.reason),
        sys::TG_BLE_EVENT_RESET => ScanEvent::Reset(raw.reason),
        other => anyhow::bail!("Unknown BLE scan event kind: {other}"),
    };
    Ok(Some(event))
}

fn gatt_uuid(raw: &sys::tg_ble_gatt_event_t) -> String {
    // SAFETY: C writes a NUL-terminated UUID string into the fixed array.
    let bytes: Vec<u8> = raw
        .uuid
        .iter()
        .take_while(|&&byte| byte != 0)
        .map(|&byte| byte as u8)
        .collect();
    String::from_utf8_lossy(&bytes).into_owned()
}

fn gatt_data(raw: &sys::tg_ble_gatt_event_t) -> Vec<u8> {
    let len = usize::from(raw.data_len).min(raw.data.len());
    raw.data[..len].to_vec()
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
        sys::TG_BLE_SERVICE => GattEvent::Service {
            connection: raw.connection,
            start: raw.handle,
            end: raw.end_handle,
            uuid: gatt_uuid(&raw),
            request_id: raw.request_id,
        },
        sys::TG_BLE_CHARACTERISTIC => GattEvent::Characteristic {
            connection: raw.connection,
            handle: raw.handle,
            uuid: gatt_uuid(&raw),
            request_id: raw.request_id,
        },
        sys::TG_BLE_DESCRIPTOR => GattEvent::Descriptor {
            connection: raw.connection,
            handle: raw.handle,
            uuid: gatt_uuid(&raw),
            request_id: raw.request_id,
        },
        sys::TG_BLE_VALUE => GattEvent::Value {
            connection: raw.connection,
            handle: raw.handle,
            data: gatt_data(&raw),
            request_id: raw.request_id,
            status: raw.status,
        },
        sys::TG_BLE_OPERATION_DONE => GattEvent::OperationDone {
            connection: raw.connection,
            request_id: raw.request_id,
            status: raw.status,
        },
        sys::TG_BLE_NOTIFICATION => GattEvent::Notification {
            connection: raw.connection,
            handle: raw.handle,
            data: gatt_data(&raw),
        },
        _ => GattEvent::Other,
    };
    Ok(Some(event))
}

pub(crate) fn services(connection: u16, request_id: u32) -> Result<()> {
    check(
        unsafe { sys::tg_ble_services(connection, request_id) },
        "BLE service discovery",
    )
}

pub(crate) fn characteristics(
    connection: u16,
    start: u16,
    end: u16,
    request_id: u32,
) -> Result<()> {
    check(
        unsafe { sys::tg_ble_characteristics(connection, start, end, request_id) },
        "BLE characteristic discovery",
    )
}

pub(crate) fn descriptors(
    connection: u16,
    start: u16,
    end: u16,
    request_id: u32,
) -> Result<()> {
    check(
        unsafe { sys::tg_ble_descriptors(connection, start, end, request_id) },
        "BLE descriptor discovery",
    )
}

pub(crate) fn read(connection: u16, handle: u16, request_id: u32) -> Result<()> {
    check(
        unsafe { sys::tg_ble_read(connection, handle, request_id) },
        "BLE read",
    )
}

pub(crate) fn write(
    connection: u16,
    handle: u16,
    data: &[u8],
    request_id: u32,
) -> Result<()> {
    if data.is_empty() || data.len() > 128 {
        anyhow::bail!("BLE write length must be 1..=128");
    }
    check(
        unsafe {
            sys::tg_ble_write(
                connection,
                handle,
                data.as_ptr(),
                data.len() as u16,
                request_id,
            )
        },
        "BLE write",
    )
}

pub(crate) fn subscribe(
    connection: u16,
    cccd: u16,
    mode: u8,
    request_id: u32,
) -> Result<()> {
    check(
        unsafe { sys::tg_ble_subscribe(connection, cccd, mode, request_id) },
        "BLE subscribe",
    )
}
