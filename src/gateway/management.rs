//! Local LAN management state and read-only JSON views.
//!
//! The gateway advertises a small HTTP API over mDNS once the Wi-Fi station
//! has an IP. This module keeps the snapshot consumed by that API: gateway
//! identity, network state, Zigbee readiness and the latest dynamic property
//! values observed on the bus.
use crate::gateway::model::{GatewayEvent, Property, Value};
use serde::Serialize;
use serde_json::{Value as Json, json};
use std::collections::BTreeMap;
use std::sync::{Mutex, MutexGuard};

pub const SCHEMA_VERSION: u32 = 1;
pub const DEFAULT_HTTP_PORT: u16 = 8080;
pub const FIRMWARE_VERSION: &str = "0.1.0";

#[derive(Clone, Debug, PartialEq, Serialize)]
#[serde(untagged)]
pub enum SnapshotValue {
    Bool(bool),
    Number(f64),
    Text(String),
}

impl From<Value> for SnapshotValue {
    fn from(value: Value) -> Self {
        match value {
            Value::Bool(on) => Self::Bool(on),
            Value::Number(number) if number.is_finite() => Self::Number(f64::from(number)),
            Value::Number(_) => Self::Text("NaN".to_string()),
            Value::Text(text) => Self::Text(text.to_string()),
        }
    }
}

#[derive(Clone, Debug, PartialEq, Serialize)]
pub struct PropertySnapshot {
    pub value: SnapshotValue,
    pub unit: &'static str,
    pub label: &'static str,
    pub display_unit: &'static str,
}

impl From<(Property, Value)> for PropertySnapshot {
    fn from((property, value): (Property, Value)) -> Self {
        Self {
            value: value.into(),
            unit: property.unit,
            label: property.label,
            display_unit: property.display_unit,
        }
    }
}

#[derive(Clone, Debug, Default, PartialEq, Serialize)]
pub struct EndpointSnapshot {
    pub properties: BTreeMap<String, PropertySnapshot>,
}

#[derive(Clone, Debug, PartialEq, Serialize)]
pub struct DeviceSnapshot {
    pub device_id: String,
    pub online: bool,
    pub endpoints: BTreeMap<String, EndpointSnapshot>,
}

#[derive(Clone, Debug, PartialEq)]
pub struct GatewayInfo {
    // identity captured at boot for management, mDNS and cloud uplink
    pub gateway_id: String,
    pub hostname: String,
    pub instance_name: String,
    pub boot_id: String,
    pub boot_counter: u32,
    pub port: u16,
}

#[derive(Clone, Debug)]
pub struct ManagementState {
    info: GatewayInfo,
    ip: Option<[u8; 4]>,
    wifi_connected: bool,
    zigbee_ready: bool,
    devices: BTreeMap<String, DeviceSnapshot>,
}

impl ManagementState {
    pub fn new(info: GatewayInfo) -> Self {
        Self {
            info,
            ip: None,
            wifi_connected: false,
            zigbee_ready: false,
            devices: BTreeMap::new(),
        }
    }

    pub fn info(&self) -> &GatewayInfo {
        &self.info
    }

    pub fn ip(&self) -> Option<[u8; 4]> {
        self.ip
    }

    pub fn set_network(&mut self, has_ip: bool, ip: [u8; 4]) {
        self.wifi_connected = has_ip;
        self.ip = has_ip.then_some(ip);
    }

    pub fn apply_event(&mut self, event: GatewayEvent) {
        match event {
            GatewayEvent::RadioZigbee { ready } => self.zigbee_ready = ready,
            GatewayEvent::PeerPresence { device, online, .. } => {
                let device_id = device.to_string();
                let entry =
                    self.devices
                        .entry(device_id.clone())
                        .or_insert_with(|| DeviceSnapshot {
                            device_id,
                            online,
                            endpoints: BTreeMap::new(),
                        });
                entry.online = online;
            }
            GatewayEvent::Property {
                device,
                endpoint,
                property,
                value,
            } => {
                let device_id = device.to_string();
                let entry =
                    self.devices
                        .entry(device_id.clone())
                        .or_insert_with(|| DeviceSnapshot {
                            device_id,
                            online: true,
                            endpoints: BTreeMap::new(),
                        });
                entry.online = true;
                entry
                    .endpoints
                    .entry(endpoint.to_string())
                    .or_default()
                    .properties
                    .insert(property.name().to_string(), (property, value).into());
            }
        }
    }

    pub fn info_json(&self) -> Json {
        json!({
            "schema_version": SCHEMA_VERSION,
            "gateway_id": self.info.gateway_id,
            "hostname": self.info.hostname,
            "instance_name": self.info.instance_name,
            "firmware": FIRMWARE_VERSION,
            "boot_id": self.info.boot_id,
            "boot_counter": self.info.boot_counter,
            "wifi_connected": self.wifi_connected,
            "ip": self.ip.map(ipv4_string),
            "port": self.info.port,
            "zigbee_ready": self.zigbee_ready,
            "device_count": self.devices.len(),
        })
    }

    pub fn devices_json(&self) -> Json {
        let devices: Vec<&DeviceSnapshot> = self.devices.values().collect();
        json!({
            "schema_version": SCHEMA_VERSION,
            "gateway_id": self.info.gateway_id,
            "devices": devices,
        })
    }
}

pub fn ipv4_string(ip: [u8; 4]) -> String {
    format!("{}.{}.{}.{}", ip[0], ip[1], ip[2], ip[3])
}

static STATE: Mutex<Option<ManagementState>> = Mutex::new(None);

fn state_lock() -> MutexGuard<'static, Option<ManagementState>> {
    STATE.lock().unwrap_or_else(|poison| poison.into_inner())
}

pub fn init_state(info: GatewayInfo) {
    *state_lock() = Some(ManagementState::new(info));
}

pub fn update(change: impl FnOnce(&mut ManagementState)) {
    if let Some(state) = state_lock().as_mut() {
        change(state);
    }
}

pub fn with_state<R>(read: impl FnOnce(&ManagementState) -> R) -> Option<R> {
    state_lock().as_ref().map(read)
}

pub fn info_json() -> Option<Json> {
    with_state(ManagementState::info_json)
}

pub fn devices_json() -> Option<Json> {
    with_state(ManagementState::devices_json)
}

pub fn ip() -> Option<[u8; 4]> {
    with_state(ManagementState::ip).flatten()
}

pub fn gateway_id() -> Option<String> {
    with_state(|state| state.info.gateway_id.clone())
}

/// Boot identity used by the MQTT uplink thread.
pub fn info_snapshot() -> Option<GatewayInfo> {
    with_state(|state| state.info.clone())
}
