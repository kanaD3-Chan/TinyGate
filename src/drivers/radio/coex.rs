//! 2.4 GHz RF coexistence policy adapter (`Wi-Fi > BLE > Zigbee`).
//!
//! ESP-IDF's `esp_ieee802154` driver rewrites hardware TX/RX PTI on every radio
//! operation from `s_coex_config` (which defaults to `LOW` for TX/RX and
//! `MIDDLE` for `TX_AT`/`RX_AT`), and `esp_ieee802154_mac_init()` resets ACK
//! PTI to `MIDDLE`. Meanwhile `esp_coex_preference_set()` is a no-op stub on
//! ESP32-C6. Keeping `idle` at `IEEE802154_IDLE` (PTI 1) and active
//! `txrx`/`txrx_at`/ACK at `IEEE802154_LOW` (PTI 3) keeps Zigbee below active
//! Wi-Fi (5..10) and BLE (4..15) frames without aborting packets on idle ties.
use esp_idf_svc::sys;
use log::info;

unsafe extern "C" {
    // Public `esp_ieee802154.h` API; omitted from esp-idf-sys default bindings.h.
    // On RV32 ILP32 ABI, the 12-byte `#[repr(C)]` `esp_ieee802154_coex_config_t`
    // matches `esp_coex_i154.h` and passes by reference identically in C and Rust.
    fn esp_ieee802154_set_coex_config(config: sys::esp_ieee802154_coex_config_t);
}

/// Demote IEEE 802.15.4 coexistence priority (`idle = IDLE` [PTI 1], active
/// `txrx`/`txrx_at`/`ack = LOW` [PTI 3]) so passive Zigbee listening always
/// yields and active Zigbee frames stay below Wi-Fi (5..10) and active BLE (4..15)
/// without getting aborted at idle tie priority.
pub(crate) fn yield_zigbee() {
    let config = sys::esp_ieee802154_coex_config_t {
        idle: sys::ieee802154_coex_event_t_IEEE802154_IDLE,
        txrx: sys::ieee802154_coex_event_t_IEEE802154_LOW,
        txrx_at: sys::ieee802154_coex_event_t_IEEE802154_LOW,
    };
    // SAFETY: Plain SDK setters valid once the radio/coex subsystem is active;
    // `esp_ieee802154_coex_config_t` layout matches `esp_coex_i154.h`.
    unsafe {
        esp_ieee802154_set_coex_config(config);
        sys::esp_coex_ieee802154_txrx_pti_set(sys::ieee802154_coex_event_t_IEEE802154_IDLE);
        sys::esp_coex_ieee802154_ack_pti_set(sys::ieee802154_coex_event_t_IEEE802154_LOW);
    }
    info!("Coexistence: Wi-Fi > BLE > Zigbee (802.15.4 idle=IDLE, txrx/txrx_at/ack=LOW)");
}
