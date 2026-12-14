//! ZCL attribute decoding and reporting parameters.
use super::{
    ATTRIBUTE_VALUE, CLUSTER_ILLUMINANCE, CLUSTER_ONOFF, CLUSTER_TEMPERATURE, ILLUMINANCE_CHANGE,
    PROFILE_HA, REPORT_INTERVAL_S, TEMPERATURE_CHANGE, ZCL_BOOLEAN, ZCL_INT16, ZCL_UINT16,
};
use crate::drivers::radio::zigbee_event::{Attribute, Reporting};
use crate::gateway::model::{Property, Value};

pub(crate) fn decode(attribute: &Attribute) -> Option<(Property, Value)> {
    if attribute.id != ATTRIBUTE_VALUE
        || attribute.status != 0
        || attribute.source.profile != PROFILE_HA
        || !matches!(attribute.source.manufacturer, 0 | 0xffff)
    {
        return None;
    }
    match (
        attribute.source.target.cluster,
        attribute.value_type,
        attribute.payload.complete()?,
    ) {
        (CLUSTER_TEMPERATURE, ZCL_INT16, &[low, high]) => {
            let temperature = i16::from_le_bytes([low, high]);
            (temperature != i16::MIN).then_some((
                Property::Temperature,
                Value::Number(f32::from(temperature) / 100.0),
            ))
        }
        (CLUSTER_ILLUMINANCE, ZCL_UINT16, &[low, high]) => {
            // ZCL reserves 0x0000 and 0xFFFF for "invalid".
            let measured = u16::from_le_bytes([low, high]);
            (measured != 0 && measured != u16::MAX).then(|| {
                (
                    Property::Illuminance,
                    Value::Number(zcl_measured_to_lux(measured)),
                )
            })
        }
        (CLUSTER_ONOFF, ZCL_BOOLEAN, &[on @ 0..=1]) => {
            Some((Property::Power, Value::Bool(on == 1)))
        }
        _ => None,
    }
}

/// ZCL Illuminance Measurement encoding: `lux = 10^((measured - 1) / 10000)`.
///
/// The demo node emits `measured = 400 * pct + 1`, i.e. 0..=100 % mapped onto
/// 1..=10000 lx on a log axis; servers can recover `pct = 25 * log10(lux)`.
fn zcl_measured_to_lux(measured: u16) -> f32 {
    10.0_f32.powf((f32::from(measured) - 1.0) / 10_000.0)
}

pub(crate) fn reporting(cluster: u16) -> Reporting {
    let (value_type, min_interval_s, change): (u8, u16, &[u8]) = match cluster {
        CLUSTER_TEMPERATURE => (ZCL_INT16, 5, &TEMPERATURE_CHANGE),
        CLUSTER_ILLUMINANCE => (ZCL_UINT16, 5, &ILLUMINANCE_CHANGE),
        _ => (ZCL_BOOLEAN, 1, &[]),
    };
    Reporting {
        attribute: ATTRIBUTE_VALUE,
        value_type,
        min_interval_s,
        max_interval_s: REPORT_INTERVAL_S,
        change,
    }
}

pub(crate) fn supported(cluster: u16) -> bool {
    matches!(
        cluster,
        CLUSTER_TEMPERATURE | CLUSTER_ILLUMINANCE | CLUSTER_ONOFF
    )
}
