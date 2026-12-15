//! BLE terminal discovery helpers: advertisement parsing, compatibility
//! filtering, result merging, and compact status JSON for the provisioning
//! GATT link.
//!
//! Pure functions/state so the host test harness can exercise them without
//! NimBLE. The task in `provisioning_service` owns the C driver calls.
use serde_json::{Map, Value, json};
use std::collections::BTreeMap;

/// How long one phone-triggered scan stays active.
pub const SCAN_DURATION_MS: u32 = 3000;
/// Upper bound on scan results sent back to the phone.
pub const MAX_RESULTS: usize = 8;
/// Characteristic notification payload limit in `tg_ble_prov_notify`.
pub const NOTIFY_MAX_BYTES: usize = 128;
/// TinyGate S3 LED controller GATT service and brightness characteristic.
pub const CONTROLLER_SERVICE_UUID: &str = "6f1a1001-7d3c-4c1e-9a7f-74696e796761";
pub const BRIGHTNESS_CHAR_UUID: &str = "6f1a1002-7d3c-4c1e-9a7f-74696e796761";
/// Client Characteristic Configuration descriptor UUID string from NimBLE.
pub const CCCD_UUID: &str = "0x2902";

/// TinyGate BLE controller service UUID (`6f1a1001-...`) in advertising
/// little-endian byte order.
const CONTROLLER_SERVICE_UUID_LE: [u8; 16] = [
    0x61, 0x67, 0x79, 0x6e, 0x69, 0x74, 0x7f, 0x9a, 0x1e, 0x4c, 0x3c, 0x7d, 0x01, 0x10, 0x1a, 0x6f,
];

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum TerminalRole {
    Sensor,
    Controller,
}

impl TerminalRole {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::Sensor => "sensor",
            Self::Controller => "controller",
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ScannedDevice {
    pub name: String,
    /// NimBLE little-endian address bytes.
    pub address: [u8; 6],
    pub address_type: u8,
    pub role: TerminalRole,
    pub rssi: i8,
}

impl ScannedDevice {
    /// Human-readable address for the app and terminal commands.
    pub fn display_address(&self) -> String {
        display_address(self.address)
    }

    /// Provisioning contract only accepts public/random.
    pub fn address_type_name(&self) -> &'static str {
        address_type_name(self.address_type)
    }

    /// Compact JSON status notification, truncated to the GATT payload limit.
    pub fn notification_json(&self) -> String {
        let full = device_json(&self.name, self);
        if full.len() <= NOTIFY_MAX_BYTES {
            return full;
        }
        let mut chars: Vec<char> = self.name.chars().collect();
        while !chars.is_empty() {
            chars.pop();
            let trimmed: String = chars.iter().collect();
            let candidate = device_json(&trimmed, self);
            if candidate.len() <= NOTIFY_MAX_BYTES {
                return candidate;
            }
        }
        device_json("", self)
    }
}

fn device_json(name: &str, device: &ScannedDevice) -> String {
    json!({
        "state": "scan_device",
        "name": name,
        "address": device.display_address(),
        "type": device.address_type_name(),
        "role": device.role.as_str(),
        "rssi": device.rssi,
    })
    .to_string()
}

pub fn display_address(address: [u8; 6]) -> String {
    address
        .iter()
        .rev()
        .map(|byte| format!("{byte:02X}"))
        .collect::<Vec<_>>()
        .join(":")
}

pub fn address_type_name(address_type: u8) -> &'static str {
    if address_type & 1 == 0 {
        "public"
    } else {
        "random"
    }
}

#[derive(Clone, Debug, Default)]
struct AdvInfo {
    complete_name: Option<String>,
    short_name: Option<String>,
    controller_service: bool,
}

fn clean_name(bytes: &[u8]) -> String {
    String::from_utf8_lossy(bytes)
        .chars()
        .map(|ch| {
            if ch.is_ascii_graphic() && ch != '"' && ch != '\\' {
                ch
            } else if ch == ' ' {
                ' '
            } else {
                '_'
            }
        })
        .collect::<String>()
        .trim()
        .to_string()
}

fn parse_advertising(data: &[u8]) -> AdvInfo {
    let mut info = AdvInfo::default();
    let mut cursor = 0usize;
    while cursor < data.len() {
        let len = usize::from(data[cursor]);
        if len == 0 {
            break;
        }
        let end = cursor + 1 + len;
        if end > data.len() || len < 1 {
            break;
        }
        let ad_type = data[cursor + 1];
        let payload = &data[cursor + 2..end];
        match ad_type {
            0x08 if !payload.is_empty() => info.short_name = Some(clean_name(payload)),
            0x09 if !payload.is_empty() => info.complete_name = Some(clean_name(payload)),
            0x06 | 0x07 => {
                if payload
                    .chunks_exact(16)
                    .any(|chunk| chunk == CONTROLLER_SERVICE_UUID_LE)
                {
                    info.controller_service = true;
                }
            }
            _ => {}
        }
        cursor = end;
    }
    info
}

fn classify_role(name: &str, controller_service: bool) -> Option<TerminalRole> {
    let lower = name.trim().to_ascii_lowercase();
    if lower == "tinygate-led"
        || lower.starts_with("tinygate-led-")
        || lower.starts_with("tinygate-controller-")
        || lower.starts_with("tinygate-ctrl-")
    {
        Some(TerminalRole::Controller)
    } else if lower.starts_with("tinygate-sensor-")
        || lower.starts_with("tinygate-sns-")
        || lower.starts_with("tinygate-env-")
    {
        Some(TerminalRole::Sensor)
    } else if controller_service {
        Some(TerminalRole::Controller)
    } else {
        None
    }
}

#[derive(Clone, Debug, Default)]
struct Entry {
    name: String,
    name_complete: bool,
    controller_service: bool,
    rssi: i8,
    seen: bool,
}

/// Merges advertisements and scan responses by identity, then filters to
/// compatible TinyGate terminals.
#[derive(Default)]
pub struct ScanCollector {
    entries: BTreeMap<([u8; 6], u8), Entry>,
}

impl ScanCollector {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn on_report(&mut self, address: [u8; 6], address_type: u8, rssi: i8, data: &[u8]) {
        let info = parse_advertising(data);
        let entry = self.entries.entry((address, address_type)).or_default();
        if let Some(name) = info.complete_name.filter(|name| !name.is_empty()) {
            entry.name = name;
            entry.name_complete = true;
        } else if let Some(name) = info.short_name.filter(|name| !name.is_empty())
            && !entry.name_complete
        {
            entry.name = name;
        }
        if info.controller_service {
            entry.controller_service = true;
        }
        if !entry.seen || rssi > entry.rssi {
            entry.rssi = rssi;
        }
        entry.seen = true;
    }

    /// Compatible devices sorted by strongest RSSI, capped at [`MAX_RESULTS`].
    pub fn finish(&self) -> Vec<ScannedDevice> {
        let mut devices: Vec<ScannedDevice> = self
            .entries
            .iter()
            .filter_map(|((address, address_type), entry)| {
                let role = classify_role(&entry.name, entry.controller_service)?;
                let name = if entry.name.is_empty() {
                    match role {
                        TerminalRole::Controller => "TinyGate-Controller",
                        TerminalRole::Sensor => "TinyGate-Sensor",
                    }
                    .to_string()
                } else {
                    entry.name.clone()
                };
                Some(ScannedDevice {
                    name,
                    address: *address,
                    address_type: *address_type,
                    role,
                    rssi: entry.rssi,
                })
            })
            .collect();
        devices.sort_by(|left, right| {
            right
                .rssi
                .cmp(&left.rssi)
                .then_with(|| left.name.cmp(&right.name))
                .then_with(|| left.address.cmp(&right.address))
        });
        devices.truncate(MAX_RESULTS);
        devices
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum TerminalCommand {
    Scan,
    Connect {
        role: TerminalRole,
        address: [u8; 6],
        address_type: u8,
    },
    Brightness {
        address: [u8; 6],
        value: u8,
    },
}

/// Parse one line written to the provisioning terminal characteristic.
pub fn parse_control(data: &str) -> Option<TerminalCommand> {
    let text = data.trim_end_matches(['\r', '\0']).trim();
    let mut parts = text.split_whitespace();
    let head = parts.next()?;
    if head.eq_ignore_ascii_case("scan") {
        return parts.next().is_none().then_some(TerminalCommand::Scan);
    }
    if head.eq_ignore_ascii_case("brightness") {
        let address = parse_address(parts.next()?)?;
        let value: u8 = parts.next()?.parse().ok()?;
        if parts.next().is_some() || value > 100 {
            return None;
        }
        return Some(TerminalCommand::Brightness { address, value });
    }
    let role = match head {
        role if role.eq_ignore_ascii_case("sensor") => TerminalRole::Sensor,
        role if role.eq_ignore_ascii_case("controller") => TerminalRole::Controller,
        _ => return None,
    };
    let address = parse_address(parts.next()?)?;
    let kind = parts.next().unwrap_or("random");
    let address_type = if kind.eq_ignore_ascii_case("public") {
        0
    } else if kind.eq_ignore_ascii_case("random") {
        1
    } else {
        return None;
    };
    parts.next().is_none().then_some(TerminalCommand::Connect {
        role,
        address,
        address_type,
    })
}

pub fn parse_brightness_value(data: &[u8]) -> Option<u8> {
    match data {
        [value] if *value <= 100 => Some(*value),
        _ => None,
    }
}

fn parse_address(text: &str) -> Option<[u8; 6]> {
    let hex: String = text.chars().filter(|c| c.is_ascii_hexdigit()).collect();
    if hex.len() != 12 {
        return None;
    }
    let mut big_endian = [0u8; 6];
    for (index, slot) in big_endian.iter_mut().enumerate() {
        *slot = u8::from_str_radix(&hex[index * 2..index * 2 + 2], 16).ok()?;
    }
    let mut little_endian = [0u8; 6];
    for index in 0..6 {
        little_endian[index] = big_endian[5 - index];
    }
    Some(little_endian)
}

fn message(state: &str, entries: &[(&str, Value)]) -> String {
    let mut map = Map::new();
    map.insert("state".to_string(), Value::String(state.to_string()));
    for (key, value) in entries {
        map.insert((*key).to_string(), value.clone());
    }
    Value::Object(map).to_string()
}

pub fn scan_started_json() -> String {
    message("scan", &[("result", Value::String("started".to_string()))])
}

pub fn scan_complete_json(devices: usize) -> String {
    message(
        "scan",
        &[
            ("result", Value::String("complete".to_string())),
            ("devices", json!(devices)),
        ],
    )
}

pub fn scan_failed_json(reason: &str) -> String {
    message(
        "scan",
        &[
            ("result", Value::String("failed".to_string())),
            ("reason", Value::String(reason.to_string())),
        ],
    )
}

/// Terminal command receipt or link-state notification.
pub fn terminal_json(result: &str, address: Option<&str>, connection: Option<u16>) -> String {
    let mut entries = vec![("result", Value::String(result.to_string()))];
    if let Some(address) = address {
        entries.push(("address", Value::String(address.to_string())));
    }
    if let Some(connection) = connection {
        entries.push(("connection", json!(connection)));
    }
    message("terminal", &entries)
}

/// Brightness reported/applied/failed notification.
pub fn brightness_json(
    result: &str,
    address: &str,
    value: Option<u8>,
    reason: Option<&str>,
) -> String {
    let mut entries = vec![
        ("result", Value::String(result.to_string())),
        ("address", Value::String(address.to_string())),
    ];
    if let Some(value) = value {
        entries.push(("value", json!(value)));
    }
    if let Some(reason) = reason {
        entries.push(("reason", Value::String(reason.to_string())));
    }
    message("brightness", &entries)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn ad(ty: u8, payload: &[u8]) -> Vec<u8> {
        let mut raw = vec![(payload.len() + 1) as u8, ty];
        raw.extend_from_slice(payload);
        raw
    }

    fn controller_adv() -> Vec<u8> {
        let mut adv = ad(0x01, &[0x06]);
        adv.extend_from_slice(&ad(0x09, b"TinyGate-LED-3ee4"));
        adv
    }

    #[test]
    fn parses_adv_names_and_service_uuid() {
        let info = parse_advertising(&controller_adv());
        assert_eq!(info.complete_name.as_deref(), Some("TinyGate-LED-3ee4"));

        let mut with_uuid = vec![0x02, 0x01, 0x06, 0x11, 0x07];
        with_uuid.extend_from_slice(&CONTROLLER_SERVICE_UUID_LE);
        let info = parse_advertising(&with_uuid);
        assert!(info.controller_service);
        assert_eq!(info.complete_name, None);

        assert_eq!(clean_name(b"bad\"\\name"), "bad__name");
        assert_eq!(parse_advertising(&[0, 9]).complete_name, None);
        assert_eq!(parse_advertising(&[5, 9, b'A']).complete_name, None);
    }

    #[test]
    fn merges_scan_response_and_filters_compatible_roles() {
        let mut collector = ScanCollector::new();
        let mut sensor_addr = [0, 0, 0, 0, 0, 0];
        sensor_addr[0] = 0x01;
        let mut controller_addr = [0, 0, 0, 0, 0, 0];
        controller_addr[0] = 0x02;
        let mut phone_addr = [0, 0, 0, 0, 0, 0];
        phone_addr[0] = 0x03;

        // Controller name may arrive in a separate scan response.
        collector.on_report(controller_addr, 0, -70, &ad(0x01, &[0x06]));
        let mut response = ad(0x09, b"TinyGate-LED-3ee4");
        response.extend_from_slice(&[2, 0x0a, 0xf4]);
        collector.on_report(controller_addr, 0, -48, &response);

        collector.on_report(sensor_addr, 1, -62, &ad(0x09, b"TinyGate-Sensor-01"));
        collector.on_report(phone_addr, 0, -30, &ad(0x09, b"Xiaomi Phone"));
        collector.on_report([0, 0, 0, 0, 0, 0xfe], 0, -20, &ad(0x09, b"TinyGate-fe0b"));

        let devices = collector.finish();
        assert_eq!(devices.len(), 2);
        assert_eq!(devices[0].name, "TinyGate-LED-3ee4");
        assert_eq!(devices[0].role, TerminalRole::Controller);
        assert_eq!(devices[0].address, controller_addr);
        assert_eq!(devices[0].rssi, -48);
        assert_eq!(devices[0].display_address(), "00:00:00:00:00:02");
        assert_eq!(devices[0].address_type_name(), "public");
        assert_eq!(devices[1].role, TerminalRole::Sensor);
        assert_eq!(devices[1].address_type_name(), "random");
    }

    #[test]
    fn notification_fits_gatt_limit_for_long_names() {
        let device = ScannedDevice {
            name: "TinyGate-Controller-ABCDEFGHIJKLMNOP".to_string(),
            address: [0xee, 0x3e, 0x72, 0x75, 0xdc, 0x3c],
            address_type: 0,
            role: TerminalRole::Controller,
            rssi: -100,
        };
        let json = device.notification_json();
        assert!(json.len() <= NOTIFY_MAX_BYTES, "len={} json={json}", json.len());
        let value: Value = serde_json::from_str(&json).unwrap();
        assert_eq!(value["state"], "scan_device");
        assert_eq!(value["address"], "3C:DC:75:72:3E:EE");
        assert_eq!(value["type"], "public");
        assert_eq!(value["role"], "controller");
        assert_eq!(value["rssi"], -100);
        let name = value["name"].as_str().unwrap();
        assert!(name.starts_with("TinyGate-"));
        assert!(name.len() < 34);
    }

    #[test]
    fn scan_and_terminal_messages_are_compact_json() {
        let parsed: Value = serde_json::from_str(&scan_complete_json(3)).unwrap();
        assert_eq!(parsed["state"], "scan");
        assert_eq!(parsed["result"], "complete");
        assert_eq!(parsed["devices"], 3);

        let connected = terminal_json("connected", Some("AA:BB:CC:DD:EE:FF"), Some(1));
        assert!(connected.len() <= NOTIFY_MAX_BYTES);
        let parsed: Value = serde_json::from_str(&connected).unwrap();
        assert_eq!(parsed["result"], "connected");
        assert_eq!(parsed["connection"], 1);
        let failed = scan_failed_json("busy");
        assert!(failed.len() <= NOTIFY_MAX_BYTES);
        let parsed: Value = serde_json::from_str(&failed).unwrap();
        assert_eq!(parsed["state"], "scan");
        assert_eq!(parsed["result"], "failed");
        assert_eq!(parsed["reason"], "busy");
    }

    #[test]
    fn terminal_parser_supports_scan_and_connect_commands() {
        assert_eq!(parse_control("scan"), Some(TerminalCommand::Scan));
        assert_eq!(parse_control(" SCAN \r"), Some(TerminalCommand::Scan));
        assert_eq!(
            parse_control("controller aabbccddeeff public"),
            Some(TerminalCommand::Connect {
                role: TerminalRole::Controller,
                address: [0xff, 0xee, 0xdd, 0xcc, 0xbb, 0xaa],
                address_type: 0,
            })
        );
        assert_eq!(
            parse_control("sensor AA:BB:CC:DD:EE:FF random"),
            Some(TerminalCommand::Connect {
                role: TerminalRole::Sensor,
                address: [0xff, 0xee, 0xdd, 0xcc, 0xbb, 0xaa],
                address_type: 1,
            })
        );
        assert_eq!(parse_control("sensor zz"), None);
        assert_eq!(parse_control("light aabbccddeeff"), None);
        assert_eq!(parse_control("scan now"), None);
        assert_eq!(
            parse_control("brightness AA:BB:CC:DD:EE:FF 75"),
            Some(TerminalCommand::Brightness {
                address: [0xff, 0xee, 0xdd, 0xcc, 0xbb, 0xaa],
                value: 75,
            })
        );
        assert_eq!(
            parse_control("brightness aabbccddeeff 0"),
            Some(TerminalCommand::Brightness {
                address: [0xff, 0xee, 0xdd, 0xcc, 0xbb, 0xaa],
                value: 0,
            })
        );
        assert_eq!(parse_control("brightness aabbccddeeff 101"), None);
        assert_eq!(parse_control("brightness aabbccddeeff"), None);
        assert_eq!(parse_control("brightness zz 50"), None);
    }

    #[test]
    fn brightness_payload_and_notifications_are_bounded() {
        assert_eq!(parse_brightness_value(&[0]), Some(0));
        assert_eq!(parse_brightness_value(&[100]), Some(100));
        assert_eq!(parse_brightness_value(&[101]), None);
        assert_eq!(parse_brightness_value(&[]), None);
        assert_eq!(parse_brightness_value(&[1, 2]), None);

        let applied = brightness_json("applied", "AA:BB:CC:DD:EE:FF", Some(100), None);
        assert!(applied.len() <= NOTIFY_MAX_BYTES);
        let parsed: Value = serde_json::from_str(&applied).unwrap();
        assert_eq!(parsed["state"], "brightness");
        assert_eq!(parsed["result"], "applied");
        assert_eq!(parsed["value"], 100);
        assert_eq!(parsed["address"], "AA:BB:CC:DD:EE:FF");

        let failed = brightness_json(
            "failed",
            "AA:BB:CC:DD:EE:FF",
            Some(50),
            Some("not_connected"),
        );
        assert!(failed.len() <= NOTIFY_MAX_BYTES);
        let parsed: Value = serde_json::from_str(&failed).unwrap();
        assert_eq!(parsed["result"], "failed");
        assert_eq!(parsed["reason"], "not_connected");
    }
}
