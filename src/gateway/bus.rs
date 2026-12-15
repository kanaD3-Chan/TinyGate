//! UI reads a snapshot. Uplink receives an independent, bounded observation feed.
//! Command delivery uses the durable command journal, separate from telemetry.
use crate::gateway::model::{GatewayEvent, Property, Value};
use core::cell::Cell;
use embassy_sync::blocking_mutex::{Mutex, raw::CriticalSectionRawMutex};
use embassy_sync::channel::{Channel, Receiver};
use std::sync::atomic::{AtomicU32, Ordering};

pub const CAPACITY: usize = 32;
/// Number of per-property readouts the UI can show at once (rows 4..=7).
pub const LATEST_SLOTS: usize = 4;
pub type UplinkReceiver = Receiver<'static, CriticalSectionRawMutex, GatewayEvent, CAPACITY>;

#[derive(Clone, Copy)]
pub struct UiSnapshot {
    pub zigbee_ready: bool,
    /// Wi-Fi station has an IPv4 uplink address.
    pub wifi_ready: bool,
    /// At least one BLE terminal link is connected.
    pub ble_ready: bool,
    /// SNTP has completed at least one successful sync; the wall clock is valid.
    pub time_synced: bool,
    pub peer: Option<(u16, bool)>,
    /// Latest value per property; one OLED row each so several sensors can be
    /// visible at the same time instead of overwriting a single line.
    pub latest: [Option<(Property, Value)>; LATEST_SLOTS],
    /// The provisioning QR owns the panel while this is true.
    pub provisioning_active: bool,
}

impl Default for UiSnapshot {
    fn default() -> Self {
        Self {
            zigbee_ready: false,
            wifi_ready: false,
            ble_ready: false,
            time_synced: false,
            peer: None,
            latest: [None; LATEST_SLOTS],
            provisioning_active: false,
        }
    }
}

static UI: Mutex<CriticalSectionRawMutex, Cell<UiSnapshot>> = Mutex::new(Cell::new(UiSnapshot {
    zigbee_ready: false,
    wifi_ready: false,
    ble_ready: false,
    time_synced: false,
    peer: None,
    latest: [None; LATEST_SLOTS],
    provisioning_active: false,
}));
static UPLINK: Channel<CriticalSectionRawMutex, GatewayEvent, CAPACITY> = Channel::new();
static UPLINK_DROPPED: AtomicU32 = AtomicU32::new(0);

#[cfg(test)]
pub(crate) static TEST_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

pub(crate) fn publish(event: GatewayEvent) {
    UI.lock(|snapshot| {
        let mut state = snapshot.get();
        match event {
            GatewayEvent::RadioZigbee { ready } => state.zigbee_ready = ready,
            GatewayEvent::PeerPresence {
                device,
                address,
                online,
            } => {
                if device.ble_address().is_none() {
                    state.peer = Some((address, online));
                }
            }
            GatewayEvent::Property {
                property, value, ..
            } => {
                let slot = state.latest.iter().position(|entry| {
                    entry.is_some_and(|(known, _)| known.name() == property.name())
                });
                let index = match slot {
                    Some(index) => index,
                    None => match state.latest.iter().position(|entry| entry.is_none()) {
                        Some(index) => index,
                        None => {
                            // All slots taken: drop the oldest readout.
                            state.latest.rotate_left(1);
                            LATEST_SLOTS - 1
                        }
                    },
                };
                state.latest[index] = Some((property, value));
            }
        }
        snapshot.set(state);
    });
    if UPLINK.try_send(event).is_err() {
        UPLINK_DROPPED.fetch_add(1, Ordering::Relaxed);
    }
}

pub fn ui_snapshot() -> UiSnapshot {
    UI.lock(Cell::get)
}

/// The provisioning service toggles this when the QR view starts or finishes.
pub fn set_provisioning_active(active: bool) {
    update(|state| state.provisioning_active = active);
}

/// Connection indicators and wall-clock validity for the status page.
pub fn set_wifi_ready(ready: bool) {
    update(|state| state.wifi_ready = ready);
}

pub fn set_ble_ready(ready: bool) {
    update(|state| state.ble_ready = ready);
}

pub fn set_time_synced(synced: bool) {
    update(|state| state.time_synced = synced);
}

fn update(change: impl FnOnce(&mut UiSnapshot)) {
    UI.lock(|snapshot| {
        let mut state = snapshot.get();
        change(&mut state);
        snapshot.set(state);
    });
}

/// Intended for the single uplink task. A slow consumer can lose observations.
pub fn uplink_receiver() -> UplinkReceiver {
    UPLINK.receiver()
}

pub fn uplink_dropped() -> u32 {
    UPLINK_DROPPED.load(Ordering::Relaxed)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn independent_ui_snapshot_keeps_up_with_a_stalled_uplink() {
        let _lock = TEST_LOCK.lock().unwrap();
        let receiver = uplink_receiver();
        while receiver.try_receive().is_ok() {}
        let before = uplink_dropped();
        let device = crate::gateway::model::DeviceId::from_ieee([0x5a; 8]).unwrap();
        for index in 0..=(CAPACITY + 1) {
            publish(GatewayEvent::Property {
                device,
                endpoint: 1,
                property: crate::gateway::model::TEMPERATURE,
                value: Value::Number(index as f32),
            });
        }
        assert_eq!(
            ui_snapshot().latest[0],
            Some((
                crate::gateway::model::TEMPERATURE,
                Value::Number((CAPACITY + 1) as f32)
            ))
        );
        assert!(uplink_dropped().wrapping_sub(before) >= 2);
        assert!(matches!(
            receiver.try_receive(),
            Ok(GatewayEvent::Property { .. })
        ));
    }
}
