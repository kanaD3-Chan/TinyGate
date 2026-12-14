//! Endpoint setup pipeline: read, bind, configure reporting, then poll.
use super::decode::{decode, reporting};
use super::peer::Phase;
use super::pending::{Op, Pending, Receipt};
use super::{ATTRIBUTE_VALUE, POLL_INTERVAL, SETUP_TIMEOUT, Service, TICK};
use crate::drivers::radio::zigbee_event::{Event, Radio, Target};
use crate::gateway::command::Store;
use crate::gateway::model::DeviceId;
use embassy_time::Instant;

pub(crate) struct SetupJob {
    pub(crate) id: u32,
    device: DeviceId,
    target: Target,
    pub(crate) phase: Phase,
    pending: Pending,
}

impl<S: Store> Service<S> {
    pub(super) fn finish_expired_setup(&mut self, now: Instant) {
        if self
            .setup
            .as_ref()
            .is_some_and(|setup| now >= setup.pending.deadline())
        {
            self.finish_setup(false);
        }
    }

    pub(super) fn maintain_setup(&mut self, radio: &mut dyn Radio, now: Instant) {
        // One endpoint setup may be in flight at a time. Without this guard the
        // due endpoint is still "due" on the next tick, so the service would
        // replace its pending request every tick until the response arrived.
        if self.setup.is_some() {
            return;
        }
        let due = self
            .peers
            .iter()
            .flat_map(|(device, peer)| {
                peer.endpoints
                    .iter()
                    .map(move |endpoint| (*device, endpoint))
            })
            .filter(|(_, endpoint)| endpoint.phase != Phase::Subscribed && endpoint.next_at <= now)
            .min_by_key(|(_, endpoint)| endpoint.next_at)
            .map(|(device, endpoint)| (device, endpoint.target, endpoint.phase));
        let Some((device, target, phase)) = due else {
            return;
        };
        let id = self.next_id();
        let (sent, op) = match phase {
            Phase::Read | Phase::Poll => (
                radio.read(target, ATTRIBUTE_VALUE, id),
                Op::Read(ATTRIBUTE_VALUE),
            ),
            Phase::Bind => (radio.bind(target, device.ieee(), id), Op::Bind),
            Phase::Configure => (
                radio.reporting(target, reporting(target.cluster), id),
                Op::Configure(ATTRIBUTE_VALUE),
            ),
            Phase::Subscribed => return,
        };
        let pending = Pending::new(id, target, device.ieee(), op, now + SETUP_TIMEOUT);
        self.setup = Some(SetupJob {
            id,
            device,
            target,
            phase,
            pending,
        });
        if let Err(err) = sent {
            log::debug!("Zigbee {phase:?} for {target:?}: {err:#}");
            self.finish_setup(false);
        }
    }

    pub(super) fn setup_event(&mut self, event: Event) {
        let Some(setup) = &mut self.setup else {
            return;
        };
        let success = match (setup.phase, setup.pending.feed(event)) {
            (Phase::Bind, Some(Receipt::Bound(status))) => status == 0,
            (Phase::Read | Phase::Poll, Some(Receipt::Attribute(attribute))) => {
                decode(&attribute).is_some()
            }
            (Phase::Configure, Some(Receipt::Configured)) => true,
            (_, Some(Receipt::Rejected | Receipt::Failed)) => false,
            _ => return,
        };
        self.finish_setup(success);
    }

    fn finish_setup(&mut self, success: bool) {
        let Some(setup) = self.setup.take() else {
            return;
        };
        if success {
            log::info!("Zigbee setup {:?} ok for {:?}", setup.phase, setup.target);
        } else {
            log::warn!(
                "Zigbee setup step {:?} failed for {:?}",
                setup.phase,
                setup.target
            );
        }
        let Some(endpoint) = self
            .peers
            .get_mut(&setup.device)
            .and_then(|peer| peer.endpoint_mut(setup.target))
            .filter(|endpoint| endpoint.phase == setup.phase)
        else {
            return;
        };
        endpoint.phase = match (setup.phase, success) {
            (Phase::Read, _) => Phase::Bind,
            (Phase::Bind, true) => Phase::Configure,
            (Phase::Configure, true) => Phase::Subscribed,
            _ => Phase::Poll,
        };
        endpoint.next_at = Instant::now()
            + if endpoint.phase == Phase::Poll {
                POLL_INTERVAL
            } else {
                TICK
            };
    }
}
