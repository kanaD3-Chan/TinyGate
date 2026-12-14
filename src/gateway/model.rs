//! Protocol-neutral device vocabulary and the facts the gateway publishes.
use serde::{Deserialize, Serialize};

/// Stable Zigbee identity in SDK byte order. Short addresses are only routes.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub struct DeviceId([u8; 8]);

impl DeviceId {
    pub fn from_ieee(ieee: [u8; 8]) -> Option<Self> {
        (ieee != [0; 8] && ieee != [0xff; 8]).then_some(Self(ieee))
    }

    pub fn ieee(self) -> [u8; 8] {
        self.0
    }
}

impl std::fmt::Display for DeviceId {
    fn fmt(&self, out: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        out.write_str("zb_")?;
        for byte in self.0.iter().rev() {
            write!(out, "{byte:02x}")?;
        }
        Ok(())
    }
}

impl std::str::FromStr for DeviceId {
    type Err = &'static str;

    fn from_str(text: &str) -> Result<Self, Self::Err> {
        const INVALID: &str = "invalid Zigbee device ID";
        let hex = text
            .strip_prefix("zb_")
            .filter(|hex| hex.len() == 16 && hex.is_ascii())
            .ok_or(INVALID)?;
        let mut ieee = [0; 8];
        for (index, byte) in ieee.iter_mut().rev().enumerate() {
            *byte = u8::from_str_radix(&hex[index * 2..index * 2 + 2], 16).map_err(|_| INVALID)?;
        }
        Self::from_ieee(ieee).ok_or(INVALID)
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
    }

    #[test]
    fn device_id_round_trips_in_canonical_ieee_order() {
        let device = DeviceId::from_ieee([8, 7, 6, 5, 4, 3, 2, 1]).unwrap();
        assert_eq!(device.to_string(), "zb_0102030405060708");
        assert_eq!(device.to_string().parse(), Ok(device));
        assert!("zb_ffffffffffffffff".parse::<DeviceId>().is_err());
    }
}
