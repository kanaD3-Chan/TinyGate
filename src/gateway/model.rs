//! Protocol-neutral device vocabulary and the facts the gateway publishes.
use serde::{Deserialize, Deserializer, Serialize, Serializer};
use std::fmt;

/// Stable device identity: Zigbee EUI-64 (SDK byte order) or a BLE MAC address
/// in display byte order.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum DeviceId {
    Zigbee([u8; 8]),
    Ble([u8; 6]),
}

impl DeviceId {
    pub fn from_ieee(ieee: [u8; 8]) -> Option<Self> {
        (ieee != [0; 8] && ieee != [0xff; 8]).then_some(Self::Zigbee(ieee))
    }

    /// Public/static BLE address in canonical display order (`3C:DC:...`).
    pub fn from_ble(address: [u8; 6]) -> Option<Self> {
        (address != [0; 6] && address != [0xff; 6]).then_some(Self::Ble(address))
    }

    pub fn ieee(self) -> [u8; 8] {
        match self {
            Self::Zigbee(ieee) => ieee,
            Self::Ble(_) => [0; 8],
        }
    }

    pub fn ble_address(self) -> Option<[u8; 6]> {
        match self {
            Self::Ble(address) => Some(address),
            Self::Zigbee(_) => None,
        }
    }
}

impl fmt::Display for DeviceId {
    fn fmt(&self, out: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Zigbee(ieee) => {
                out.write_str("zb_")?;
                for byte in ieee.iter().rev() {
                    write!(out, "{byte:02x}")?;
                }
            }
            Self::Ble(address) => {
                out.write_str("ble_")?;
                for byte in address {
                    write!(out, "{byte:02x}")?;
                }
            }
        }
        Ok(())
    }
}

impl std::str::FromStr for DeviceId {
    type Err = &'static str;

    fn from_str(text: &str) -> Result<Self, Self::Err> {
        if let Some(hex) = text
            .strip_prefix("zb_")
            .filter(|hex| hex.len() == 16 && hex.is_ascii())
        {
            const INVALID: &str = "invalid Zigbee device ID";
            let mut ieee = [0; 8];
            for (index, byte) in ieee.iter_mut().rev().enumerate() {
                *byte = u8::from_str_radix(&hex[index * 2..index * 2 + 2], 16).map_err(|_| INVALID)?;
            }
            return Self::from_ieee(ieee).ok_or(INVALID);
        }
        if let Some(hex) = text
            .strip_prefix("ble_")
            .filter(|hex| hex.len() == 12 && hex.is_ascii())
        {
            const INVALID: &str = "invalid BLE device ID";
            let mut address = [0; 6];
            for (index, byte) in address.iter_mut().enumerate() {
                *byte = u8::from_str_radix(&hex[index * 2..index * 2 + 2], 16).map_err(|_| INVALID)?;
            }
            return Self::from_ble(address).ok_or(INVALID);
        }
        Err("invalid device ID")
    }
}

impl Serialize for DeviceId {
    fn serialize<S: Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
        match self {
            // Preserve the legacy command-journal JSON shape: eight byte values.
            Self::Zigbee(ieee) => ieee.serialize(serializer),
            Self::Ble(_) => serializer.serialize_str(&self.to_string()),
        }
    }
}

impl<'de> Deserialize<'de> for DeviceId {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        struct DeviceVisitor;

        impl<'de> serde::de::Visitor<'de> for DeviceVisitor {
            type Value = DeviceId;

            fn expecting(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
                formatter.write_str("a Zigbee byte array or ble_/zb_ device ID string")
            }

            fn visit_str<E: serde::de::Error>(self, value: &str) -> Result<Self::Value, E> {
                value.parse().map_err(E::custom)
            }

            fn visit_seq<A: serde::de::SeqAccess<'de>>(
                self,
                mut sequence: A,
            ) -> Result<Self::Value, A::Error> {
                let mut bytes = [0u8; 8];
                for slot in &mut bytes {
                    *slot = sequence
                        .next_element()?
                        .ok_or_else(|| serde::de::Error::invalid_length(8, &self))?;
                }
                DeviceId::from_ieee(bytes)
                    .ok_or_else(|| serde::de::Error::custom("invalid Zigbee device ID"))
            }
        }

        deserializer.deserialize_any(DeviceVisitor)
    }
}

/// A discovered sensor property: contract field name, unit and OLED labels.
///
/// Properties are data supplied by the standard-cluster registry in
/// `gateway::zigbee::service::decode`, so adding a sensor type does not add a
/// code branch here. Names and units are what the contract publishes.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Property {
    pub name: &'static str,
    pub unit: &'static str,
    pub label: &'static str,
    pub display_unit: &'static str,
}

impl Property {
    pub const fn new(
        name: &'static str,
        unit: &'static str,
        label: &'static str,
        display_unit: &'static str,
    ) -> Self {
        Self {
            name,
            unit,
            label,
            display_unit,
        }
    }

    /// Contract field name (`snake_case`, stable).
    pub fn name(&self) -> &'static str {
        self.name
    }
}

pub const TEMPERATURE: Property = Property::new("temperature", "degC", "TEMP", " C");
pub const HUMIDITY: Property = Property::new("humidity", "%RH", "RH", " %RH");
pub const ILLUMINANCE: Property = Property::new("illuminance", "lux", "LUX", " lx");
pub const POWER: Property = Property::new("power", "", "PWR", "");
pub const BRIGHTNESS: Property = Property::new("brightness", "%", "LED", " %");

/// A property value; contracts allow `boolean|number|string`, never null.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Value {
    Bool(bool),
    Number(f32),
    Text(&'static str),
}

/// A radio observation worth showing, and later, uploading.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum GatewayEvent {
    RadioZigbee {
        ready: bool,
    },
    PeerPresence {
        device: DeviceId,
        address: u16,
        online: bool,
    },
    Property {
        device: DeviceId,
        endpoint: u8,
        property: Property,
        value: Value,
    },
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn property_metadata_matches_the_contract() {
        assert_eq!(TEMPERATURE.name(), "temperature");
        assert_eq!(TEMPERATURE.unit, "degC");
        assert_eq!(HUMIDITY.name(), "humidity");
        assert_eq!(HUMIDITY.unit, "%RH");
        assert_eq!(ILLUMINANCE.unit, "lux");
        assert_eq!(POWER.unit, "");
        assert_eq!(BRIGHTNESS.name(), "brightness");
        assert_eq!(BRIGHTNESS.unit, "%");
    }

    #[test]
    fn device_id_round_trips_in_canonical_order() {
        let device = DeviceId::from_ieee([8, 7, 6, 5, 4, 3, 2, 1]).unwrap();
        assert_eq!(device.to_string(), "zb_0102030405060708");
        assert_eq!(device.to_string().parse(), Ok(device));
        assert!("zb_ffffffffffffffff".parse::<DeviceId>().is_err());

        let ble = DeviceId::from_ble([0x3c, 0xdc, 0x75, 0x72, 0x3e, 0xe6]).unwrap();
        assert_eq!(ble.to_string(), "ble_3cdc75723ee6");
        assert_eq!(ble.to_string().parse(), Ok(ble));
        assert!("ble_000000000000".parse::<DeviceId>().is_err());
    }

    #[test]
    fn zigbee_serde_keeps_legacy_byte_array_shape() {
        let device = DeviceId::from_ieee([1; 8]).unwrap();
        let encoded = serde_json::to_vec(&device).unwrap();
        assert_eq!(encoded, b"[1,1,1,1,1,1,1,1]");
        let decoded: DeviceId = serde_json::from_slice(&encoded).unwrap();
        assert_eq!(decoded, device);
    }
}
