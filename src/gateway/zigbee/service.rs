//! Zigbee access state machine: presence, discovery, reporting and set_power.
//!
//! The service talks only to the [`Radio`] seam and the [`Store`] seam, so the
//! whole policy runs on the host with a fake radio and an in-memory store.
//!
//! State is grouped by concern: `peer` owns the device table, `pending` matches
//! request receipts, `command` runs set_power jobs, `setup` configures
//! endpoints, and `decode` maps ZCL attributes. This file keeps the service
//! orchestration and the shared timing table.
use crate::drivers::radio::zigbee_event::{Event, Radio, Status};
use crate::gateway::bus;
use crate::gateway::command::{Failure, Outcome, Store};
use crate::gateway::model::{DeviceId, GatewayEvent};
use embassy_time::{Duration, Instant};
use log::{info, warn};
use std::collections::HashMap;

#[path = "service/command.rs"]
mod command;
#[path = "service/decode.rs"]
pub(crate) mod decode;
#[path = "service/peer.rs"]
pub(crate) mod peer;
#[path = "service/pending.rs"]
pub(crate) mod pending;
#[path = "service/setup.rs"]
mod setup;

use self::command::CommandJob;
use self::decode::decode;
use self::peer::{Peer, Phase, Sighting, is_peer, mark_offline};
use self::setup::SetupJob;

// Timing and capacity limits. Kept in one table so the tuning knobs stay
// together; the concern modules read them through `super::`.
pub(super) const TICK: Duration = Duration::from_millis(20);
const ROUTE_RETRY: Duration = Duration::from_secs(1);
const SEND_RETRY: Duration = Duration::from_millis(100);
const DISCOVERY_RETRY: Duration = Duration::from_secs(5);
const RESOLVE_TRIES: u8 = 3;
const SETUP_TIMEOUT: Duration = Duration::from_secs(4);
const RECOVERY_GRACE: Duration = Duration::from_secs(45);
const RESULT_RETRY_LIMIT: u8 = 30;
const JOIN_WINDOW: u8 = 60;
const JOIN_RETRY: Duration = Duration::from_secs(1);
const JOIN_ATTEMPTS: u8 = 5;
const MAX_PEERS: usize = 16;
const MAX_ENDPOINTS_PER_PEER: usize = 16;
pub(super) const EVENTS_PER_TICK: usize = 16;

// Zigbee HA profile and the attributes this gateway understands.
const PROFILE_HA: u16 = 0x0104;
const CLUSTER_TEMPERATURE: u16 = 0x0402;
const CLUSTER_ILLUMINANCE: u16 = 0x0400;
const CLUSTER_ONOFF: u16 = 0x0006;
const ATTRIBUTE_VALUE: u16 = 0x0000;
const ZCL_BOOLEAN: u8 = 0x10;
const ZCL_INT16: u8 = 0x29;
const ZCL_UINT16: u8 = 0x21;
const TEMPERATURE_CHANGE: [u8; 2] = 50i16.to_le_bytes();
// Two points of the node's 0..=100 scale; the node encodes 4 units per point.
const ILLUMINANCE_CHANGE: [u8; 2] = 8u16.to_le_bytes();
const REPORT_INTERVAL_S: u16 = 60;
const PRESENCE_TIMEOUT: Duration = Duration::from_secs(REPORT_INTERVAL_S as u64 * 3);
const POLL_INTERVAL: Duration = Duration::from_secs(REPORT_INTERVAL_S as u64);

struct Resolve {
    due: Instant,
    tries: u8,
}

pub struct Service<S: Store> {
    pub(crate) store: S,
    ready: bool,
    join_opened: bool,
    join_attempts: u8,
    join_retry: Instant,
    dropped: u32,
    pub(crate) peers: HashMap<DeviceId, Peer>,
    unresolved: HashMap<u16, Resolve>,
    ids: u32,
    command: Option<CommandJob>,
    pub(crate) setup: Option<SetupJob>,
    completion: Option<(String, Outcome)>,
    retry_at: Instant,
    result_retries: u8,
    recovery_until: Instant,
    probe_at: Instant,
}

impl<S: Store> Service<S> {
    pub fn new(store: S) -> Self {
        let now = Instant::now();
        Self {
            store,
            ready: false,
            join_opened: false,
            join_attempts: 0,
            join_retry: now,
            dropped: 0,
            peers: HashMap::new(),
            unresolved: HashMap::new(),
            ids: 0,
            command: None,
            setup: None,
            completion: None,
            retry_at: now,
            result_retries: 0,
            recovery_until: now + RECOVERY_GRACE,
            probe_at: now,
        }
    }

    pub fn status(&mut self, status: Status, radio: &mut dyn Radio) {
        if self.ready != status.ready {
            self.ready = status.ready;
            bus::publish(GatewayEvent::RadioZigbee {
                ready: status.ready,
            });
            if status.ready {
                info!(
                    "Zigbee ready PAN={:04X} channel={}",
                    status.pan_id, status.channel
                );
            } else {
                self.resynchronize();
                for (device, peer) in &mut self.peers {
                    mark_offline(*device, peer);
                }
            }
        }
        if status.dropped_events != self.dropped {
            warn!("Zigbee event overflow: {} dropped", status.dropped_events);
            self.dropped = status.dropped_events;
            self.resynchronize();
            self.unresolved(status.last_peer);
        }
        let now = Instant::now();
        if self.ready
            && !self.join_opened
            && self.join_attempts < JOIN_ATTEMPTS
            && now >= self.join_retry
        {
            match radio.permit_join(JOIN_WINDOW) {
                Ok(()) => {
                    self.join_opened = true;
                    info!("Zigbee permit join open for {JOIN_WINDOW}s");
                }
                Err(err) => {
                    self.join_attempts += 1;
                    self.join_retry = now + JOIN_RETRY;
                    warn!(
                        "Zigbee join window attempt {}/{}: {err:#}",
                        self.join_attempts, JOIN_ATTEMPTS
                    );
                }
            }
        }
    }

    fn resynchronize(&mut self) {
        self.finish_command(Outcome::Failed(Failure::ExecutionUncertain));
        self.setup = None;
        let now = Instant::now();
        for peer in self.peers.values_mut() {
            peer.discover_at = now;
            for endpoint in &mut peer.endpoints {
                endpoint.phase = Phase::Read;
                endpoint.next_at = now;
            }
        }
    }

    pub fn event(&mut self, event: Event) {
        let now = Instant::now();
        match event {
            Event::Join { address, ieee } => {
                self.observe(address, ieee, now, Sighting::Announced);
            }
            Event::Identity {
                address,
                ieee,
                status: 0,
            } => {
                self.observe(address, ieee, now, Sighting::Resolved);
            }
            Event::Endpoint(source) if source.profile == PROFILE_HA => {
                if let Some(device) =
                    self.observe(source.target.address, source.ieee, now, Sighting::Traffic)
                    && let Some(peer) = self.peers.get_mut(&device)
                {
                    peer.add_endpoint(source.target, now);
                }
            }
            Event::Attribute(attribute) => {
                if let Some((property, value)) = decode(&attribute) {
                    let target = attribute.source.target;
                    info!("Zigbee {} = {:?} from {target:?}", property.name(), value);
                    if let Some(device) = self.observe(
                        target.address,
                        attribute.source.ieee,
                        now,
                        Sighting::Traffic,
                    ) {
                        bus::publish(GatewayEvent::Property {
                            device,
                            endpoint: target.endpoint,
                            property,
                            value,
                        });
                    }
                } else if decode::supported(attribute.source.target.cluster) {
                    warn!("Zigbee attribute not decoded: {attribute:?}");
                } else {
                    log::debug!("Unmapped Zigbee attribute: {:?}", attribute);
                }
            }
            Event::Leave { address, ieee } => {
                if let Some(device) = DeviceId::from_ieee(ieee).or_else(|| self.device_at(address))
                    && let Some(peer) = self
                        .peers
                        .get_mut(&device)
                        .filter(|peer| peer.address == address)
                {
                    mark_offline(device, peer);
                    peer.address = 0xffff;
                    peer.endpoints.clear();
                }
            }
            Event::Error { address, status } => warn!("Zigbee error at {address:#06x}: {status}"),
            _ => {}
        }
        self.command_event(event, now);
        self.setup_event(event);
    }

    fn observe(
        &mut self,
        address: u16,
        ieee: [u8; 8],
        now: Instant,
        sighting: Sighting,
    ) -> Option<DeviceId> {
        if !self.ready || !is_peer(address) {
            return None;
        }
        let Some(device) = DeviceId::from_ieee(ieee) else {
            self.unresolved(address);
            return None;
        };
        if let Some(previous) = self
            .device_at(address)
            .filter(|previous| *previous != device)
            && let Some(peer) = self.peers.get_mut(&previous)
        {
            mark_offline(previous, peer);
            peer.address = 0xffff;
            peer.endpoints.clear();
        }
        if let Some(peer) = self.peers.get_mut(&device) {
            if peer.address != address {
                mark_offline(device, peer);
                *peer = Peer::new(address, now);
            }
        } else {
            if self.peers.len() >= MAX_PEERS {
                let oldest = self
                    .peers
                    .iter()
                    .filter(|(_, peer)| !peer.online)
                    .min_by_key(|(_, peer)| peer.seen)
                    .map(|(device, _)| *device);
                let Some(oldest) = oldest else {
                    warn!("Zigbee peer table full; dropping {device}");
                    return None;
                };
                self.peers.remove(&oldest);
            }
            self.peers.insert(device, Peer::new(address, now));
        }
        self.unresolved.remove(&address);
        let peer = self.peers.get_mut(&device)?;
        let live = !matches!(sighting, Sighting::Resolved);
        if live && !peer.online {
            peer.online = true;
            bus::publish(GatewayEvent::PeerPresence {
                device,
                address,
                online: true,
            });
        }
        if live {
            peer.seen = now;
        }
        Some(device)
    }

    fn unresolved(&mut self, address: u16) {
        if !is_peer(address) {
            return;
        }
        if let Some(entry) = self.unresolved.get_mut(&address) {
            entry.due = Instant::now();
            entry.tries = 0;
            return;
        }
        if self.unresolved.len() < MAX_PEERS {
            self.unresolved.insert(
                address,
                Resolve {
                    due: Instant::now(),
                    tries: 0,
                },
            );
        }
    }

    fn device_at(&self, address: u16) -> Option<DeviceId> {
        self.peers
            .iter()
            .find(|(_, peer)| peer.address == address)
            .map(|(device, _)| *device)
    }

    pub fn tick(&mut self, radio: Option<&mut dyn Radio>) {
        let now = Instant::now();
        for (device, peer) in &mut self.peers {
            if peer.online && now - peer.seen >= PRESENCE_TIMEOUT {
                mark_offline(*device, peer);
                for endpoint in &mut peer.endpoints {
                    endpoint.phase = Phase::Poll;
                    endpoint.next_at = now;
                }
            }
        }
        self.finish_expired_setup(now);
        self.finish_stale_command(now);
        if let Some((id, outcome)) = &self.completion
            && now >= self.retry_at
            && self.result_retries <= RESULT_RETRY_LIMIT
        {
            match self.store.record(id, *outcome) {
                Ok(()) => {
                    self.completion = None;
                    self.result_retries = 0;
                }
                Err(err) => {
                    self.result_retries = self.result_retries.saturating_add(1);
                    self.retry_at = now + Duration::from_secs(1);
                    if self.result_retries > RESULT_RETRY_LIMIT {
                        warn!(
                            "Giving up persisting command result after {} attempts: {err:#}",
                            RESULT_RETRY_LIMIT
                        );
                    } else {
                        warn!("Could not persist command result: {err:#}");
                    }
                }
            }
        }

        if let Some(radio) = radio {
            if self.ready {
                self.command_tick(&mut *radio, now);
                if self.command.is_none() && self.completion.is_none() {
                    self.start_command(Some(&mut *radio), now);
                }
                if self.command.is_none() {
                    self.maintain(&mut *radio, now);
                }
            } else if self.command.is_none() && self.completion.is_none() {
                self.start_command(None, now);
            }
        } else if self.command.is_none() && self.completion.is_none() {
            self.start_command(None, now);
        }
    }

    pub(crate) fn maintain(&mut self, radio: &mut dyn Radio, now: Instant) {
        if let Some((address, resolve)) = self
            .unresolved
            .iter_mut()
            .find(|(_, resolve)| resolve.due <= now)
        {
            let address = *address;
            resolve.due = now + DISCOVERY_RETRY;
            resolve.tries += 1;
            let last = resolve.tries >= RESOLVE_TRIES;
            if let Err(err) = radio.resolve(address) {
                log::debug!("Resolve {address:#06x}: {err:#}");
            }
            if last {
                self.unresolved.remove(&address);
            }
            return;
        }
        if let Some(peer) = self.peers.values_mut().find(|peer| {
            is_peer(peer.address)
                && (peer.online || peer.endpoints.is_empty())
                && peer.discover_at <= now
        }) {
            peer.discover_at = now
                + if peer.endpoints.is_empty() {
                    DISCOVERY_RETRY
                } else {
                    POLL_INTERVAL
                };
            if let Err(err) = radio.discover(peer.address) {
                log::debug!("Discover {:#06x}: {err:#}", peer.address);
            }
            return;
        }
        self.maintain_setup(radio, now);
    }

    fn next_id(&mut self) -> u32 {
        loop {
            self.ids = self.ids.wrapping_add(1);
            if self.ids != 0 && !self.in_use(self.ids) {
                return self.ids;
            }
        }
    }

    fn in_use(&self, id: u32) -> bool {
        self.setup.as_ref().is_some_and(|setup| setup.id == id)
            || self
                .command
                .as_ref()
                .and_then(CommandJob::pending_id)
                .is_some_and(|pending| pending == id)
    }
}
