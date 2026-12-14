//! Provisioning state and the QR payload shown on the OLED.
//!
//! The gateway needs provisioning while it has no uplink and no BLE terminal
//! is attached. The screen then shows a QR code carrying a versioned URI that
//! the phone app scans; the app uses it to push Wi-Fi credentials (and to
//! attach BLE terminals) over the provisioning link described in
//! `contracts/provisioning.md`.
//!
//! Keep the payload short: the OLED can render ~32 modules per side at scale 2,
//! which is a version-3 QR at ECC Low (53 bytes).

/// BLE advertised name prefix; the last four hex digits of the MAC are appended.
pub const BLE_NAME_PREFIX: &str = "TinyGate-";

/// Provisioning service and characteristic UUIDs (16-bit vendor range is not
/// allowed, so fixed 128-bit UUIDs are used). The C BLE peripheral milestone
/// must expose exactly these; see `contracts/provisioning.md`.
pub const BLE_SERVICE_UUID: &str = "6f1a0001-7d3c-4c1e-9a7f-74696e796761";
pub const BLE_WIFI_CHAR_UUID: &str = "6f1a0002-7d3c-4c1e-9a7f-74696e796761";
pub const BLE_STATUS_CHAR_UUID: &str = "6f1a0003-7d3c-4c1e-9a7f-74696e796761";
pub const BLE_TERMINAL_CHAR_UUID: &str = "6f1a0004-7d3c-4c1e-9a7f-74696e796761";

/// The gateway has no uplink and no BLE terminal attached.
pub fn needs_provisioning(wifi_has_ip: bool, ble_links: usize) -> bool {
    !wifi_has_ip && ble_links == 0
}

/// Versioned provisioning URI, e.g. `tg://prov?v=1&gw=tinygate-dev&t=5f1c-2`.
pub fn qr_payload(gateway_id: &str, token: &str) -> String {
    format!("tg://prov?v=1&gw={gateway_id}&t={token}")
}

/// Short session token from the MAC tail and the boot counter. It is not a
/// security secret; it only binds a scan to one gateway boot.
pub fn token(mac: &[u8; 6], boot_counter: u32) -> String {
    format!("{:02x}{:02x}-{}", mac[4], mac[5], boot_counter)
}

/// BLE name advertised while provisioning, e.g. `TinyGate-5f1c`.
pub fn ble_name(mac: &[u8; 6]) -> String {
    format!("{BLE_NAME_PREFIX}{:02x}{:02x}", mac[4], mac[5])
}

/// QR module layout that fits the 128x64 panel. Returns `(scale, origin_x,
/// origin_y)` for the given module count including a one-module quiet zone on
/// every side, or `None` when the code is too large for the panel.
pub fn qr_layout(modules: i32) -> Option<(i32, i32, i32)> {
    if modules <= 0 {
        return None;
    }
    let total = modules + 2;
    let scale = (128 / total).min(64 / total);
    if scale < 1 {
        return None;
    }
    let side = total * scale;
    Some((scale, (128 - side) / 2 + scale, (64 - side) / 2 + scale))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn provisioning_is_needed_without_wifi_or_ble() {
        assert!(needs_provisioning(false, 0));
        assert!(!needs_provisioning(true, 0));
        assert!(!needs_provisioning(false, 1));
        assert!(!needs_provisioning(true, 2));
    }

    #[test]
    fn payload_is_versioned_and_fits_a_version_3_qr() {
        let payload = qr_payload("tinygate-dev", &token(&[0, 0, 0, 0, 0x5f, 0x1c], 2));
        assert_eq!(payload, "tg://prov?v=1&gw=tinygate-dev&t=5f1c-2");
        // Version 3 (29 modules) at ECC Low holds 53 bytes.
        assert!(payload.len() <= 53, "payload is {} bytes", payload.len());
    }

    #[test]
    fn ble_name_uses_the_mac_tail() {
        assert_eq!(ble_name(&[0, 0, 0, 0, 0x5f, 0x1c]), "TinyGate-5f1c");
    }

    #[test]
    fn qr_layout_fits_the_panel_for_version_3() {
        // 29 modules at scale 2 is 58 px plus a one-module quiet zone = 62 px.
        assert_eq!(qr_layout(29), Some((2, 35, 3)));
        assert_eq!(qr_layout(33), Some((1, 47, 15)));
        assert_eq!(qr_layout(65), None);
    }

    #[test]
    fn provisioning_payload_encodes_to_a_panel_sized_qr() {
        let payload = qr_payload("tinygate-dev", &token(&[0, 0, 0, 0, 0xfe, 0x0b], 29));
        let code = qrcodegen::QrCode::encode_text(&payload, qrcodegen::QrCodeEcc::Low)
            .expect("payload fits a QR");
        // Scale 2 needs at most 32 modules on a 128x64 panel.
        assert!(
            code.size() <= 32,
            "payload {} bytes -> {} modules",
            payload.len(),
            code.size()
        );
        assert!(qr_layout(code.size()).is_some());
    }
}
