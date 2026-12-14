//! Read-only connectivity queries used by the provisioning decision.
//!
//! These call the C adapters directly; the Wi-Fi and BLE components are not
//! started by the product mainline yet, so the calls report "not connected"
//! (or return an error that we treat as zero links).
use esp_idf_svc::sys;

/// True when the Wi-Fi station has an IP address.
pub(crate) fn wifi_has_ip() -> bool {
    // SAFETY: `tg_wifi_status_t` is plain data; the C call fills it and we do
    // not retain any pointer.
    let mut status: sys::tg_wifi_status_t = unsafe { core::mem::zeroed() };
    let err = unsafe { sys::tg_wifi_get_status(&mut status) };
    err == 0 && status.has_ip
}

/// Number of connected BLE GATT links (0 when the host is not running).
pub(crate) fn ble_links() -> usize {
    // SAFETY: as above; `tg_ble_links_t` is plain data.
    let mut links: sys::tg_ble_links_t = unsafe { core::mem::zeroed() };
    let err = unsafe { sys::tg_ble_get_links(&mut links) };
    if err == 0 {
        usize::from(links.links)
    } else {
        0
    }
}

/// Base MAC address, used for the provisioning token and BLE name.
pub(crate) fn mac() -> [u8; 6] {
    let mut mac = [0u8; 6];
    // SAFETY: the C call writes exactly six bytes into the buffer.
    let err = unsafe { sys::esp_efuse_mac_get_default(mac.as_mut_ptr()) };
    if err == 0 { mac } else { [0; 6] }
}
