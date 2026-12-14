//! ZCL attribute decoding driven by the standard-cluster registry.
//!
//! When a Zigbee device joins, the coordinator discovers its endpoints and
//! server clusters (Active Endpoints + Simple Descriptor). Each discovered
//! cluster is matched against `REGISTRY`; a matching entry turns the raw ZCL
//! attribute into a contract property with an explicit unit. Adding a sensor
//! type is a new registry row (and a coordinator client cluster on the C
//! side), not a new code path in the service.
use super::{ATTRIBUTE_VALUE, PROFILE_HA, REPORT_INTERVAL_S};
use crate::drivers::radio::zigbee_event::{Attribute, Reporting};
use crate::gateway::model::{HUMIDITY, ILLUMINANCE, POWER, Property, TEMPERATURE, Value};

const CLUSTER_ONOFF: u16 = 0x0006;
const CLUSTER_ILLUMINANCE: u16 = 0x0400;
const CLUSTER_TEMPERATURE: u16 = 0x0402;
const CLUSTER_HUMIDITY: u16 = 0x0405;

const ZCL_BOOLEAN: u8 = 0x10;
const ZCL_UINT16: u8 = 0x21;
const ZCL_INT16: u8 = 0x29;

const TEMPERATURE_CHANGE: [u8; 2] = 50i16.to_le_bytes();
const HUMIDITY_CHANGE: [u8; 2] = 100u16.to_le_bytes();
const ILLUMINANCE_CHANGE: [u8; 2] = 8u16.to_le_bytes();

/// How to turn the raw little-endian ZCL payload into the contract value.
#[derive(Clone, Copy)]
enum Convert {
    /// Signed int16 in 0.01 units (0x8000 = invalid).
    CentiSigned,
    /// Unsigned uint16 in 0.01 units (0xFFFF = invalid).
    CentiUnsigned,
    /// `lux = 10^((measured - 1) / 10000)`; 0 and 0xFFFF are invalid.
    ZclLux,
    /// Boolean on/off.
    Bool,
}

/// One standard-cluster attribute mapped to a contract property.
struct Mapping {
    cluster: u16,
    attribute: u16,
    value_type: u8,
    property: Property,
    convert: Convert,
    min_interval_s: u16,
    change: &'static [u8],
}

/// Standard ZCL clusters the gateway understands.
const REGISTRY: &[Mapping] = &[
    Mapping {
        cluster: CLUSTER_TEMPERATURE,
        attribute: ATTRIBUTE_VALUE,
        value_type: ZCL_INT16,
        property: TEMPERATURE,
        convert: Convert::CentiSigned,
        min_interval_s: 5,
        change: &TEMPERATURE_CHANGE,
    },
    Mapping {
        cluster: CLUSTER_HUMIDITY,
        attribute: ATTRIBUTE_VALUE,
        value_type: ZCL_UINT16,
        property: HUMIDITY,
        convert: Convert::CentiUnsigned,
        min_interval_s: 5,
        change: &HUMIDITY_CHANGE,
    },
    Mapping {
        cluster: CLUSTER_ILLUMINANCE,
        attribute: ATTRIBUTE_VALUE,
        value_type: ZCL_UINT16,
        property: ILLUMINANCE,
        convert: Convert::ZclLux,
        min_interval_s: 5,
        change: &ILLUMINANCE_CHANGE,
    },
    Mapping {
        cluster: CLUSTER_ONOFF,
        attribute: ATTRIBUTE_VALUE,
        value_type: ZCL_BOOLEAN,
        property: POWER,
        convert: Convert::Bool,
        min_interval_s: 1,
        change: &[],
    },
];

fn convert(convert: Convert, payload: &[u8]) -> Option<Value> {
    match convert {
        Convert::CentiSigned => match payload {
            &[low, high] => {
                let raw = i16::from_le_bytes([low, high]);
                (raw != i16::MIN).then_some(Value::Number(f32::from(raw) / 100.0))
            }
            _ => None,
        },
        Convert::CentiUnsigned => match payload {
            &[low, high] => {
                let raw = u16::from_le_bytes([low, high]);
                (raw != u16::MAX).then_some(Value::Number(f32::from(raw) / 100.0))
            }
            _ => None,
        },
        Convert::ZclLux => match payload {
            &[low, high] => {
                let measured = u16::from_le_bytes([low, high]);
                (measured != 0 && measured != u16::MAX)
                    .then_some(Value::Number(zcl_measured_to_lux(measured)))
            }
            _ => None,
        },
        Convert::Bool => match payload {
            &[on @ 0..=1] => Some(Value::Bool(on == 1)),
            _ => None,
        },
    }
}

/// ZCL Illuminance Measurement encoding: `lux = 10^((measured - 1) / 10000)`.
///
/// The demo node emits `measured = 400 * pct + 1`, i.e. 0..=100 % mapped onto
/// 1..=10000 lx on a log axis; servers can recover `pct = 25 * log10(lux)`.
fn zcl_measured_to_lux(measured: u16) -> f32 {
    10.0_f32.powf((f32::from(measured) - 1.0) / 10_000.0)
}

pub(crate) fn decode(attribute: &Attribute) -> Option<(Property, Value)> {
    if attribute.id != ATTRIBUTE_VALUE
        || attribute.status != 0
        || attribute.source.profile != PROFILE_HA
        || !matches!(attribute.source.manufacturer, 0 | 0xffff)
    {
        return None;
    }
    let payload = attribute.payload.complete()?;
    let mapping = REGISTRY.iter().find(|mapping| {
        mapping.cluster == attribute.source.target.cluster
            && mapping.attribute == attribute.id
            && mapping.value_type == attribute.value_type
    })?;
    Some((mapping.property, convert(mapping.convert, payload)?))
}

pub(crate) fn reporting(cluster: u16) -> Reporting {
    let mapping = REGISTRY.iter().find(|mapping| mapping.cluster == cluster);
    match mapping {
        Some(mapping) => Reporting {
            attribute: mapping.attribute,
            value_type: mapping.value_type,
            min_interval_s: mapping.min_interval_s,
            max_interval_s: REPORT_INTERVAL_S,
            change: mapping.change,
        },
        None => Reporting {
            attribute: ATTRIBUTE_VALUE,
            value_type: ZCL_BOOLEAN,
            min_interval_s: 1,
            max_interval_s: REPORT_INTERVAL_S,
            change: &[],
        },
    }
}

pub(crate) fn supported(cluster: u16) -> bool {
    REGISTRY.iter().any(|mapping| mapping.cluster == cluster)
}
