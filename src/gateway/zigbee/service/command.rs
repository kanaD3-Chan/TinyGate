//! Set_power job execution: write, TX confirm, readback and final outcome.
use super::decode::decode;
use super::peer::Sighting;
use super::pending::{Op, Pending, Receipt};
use super::{ATTRIBUTE_VALUE, DISCOVERY_RETRY, ROUTE_RETRY, SEND_RETRY, Service};
use crate::drivers::radio::zigbee_event::{Event, OnOffError, Radio, Target};
use crate::gateway::command::{Failure, Outcome, Store, Work, utc_now};
use crate::gateway::model::{POWER, Value};
use embassy_time::Instant;
use log::warn;

#[derive(Clone, Copy, PartialEq, Eq)]
enum Stage {
    Send,
    Readback,
}

pub(crate) struct CommandJob {
    work: Work,
    target: Target,
    expires: Instant,
    stage: Stage,
    pending: Option<Pending>,
    next_try: Instant,
    route_woken: bool,
}

impl CommandJob {
    fn expired(&self, now: Instant) -> bool {
        now >= self.expires || self.gateway_deadline_passed()
    }

    fn gateway_deadline_passed(&self) -> bool {
        self.work
            .command
            .expires_at_ms
            .zip(utc_now())
            .is_some_and(|(expires, now)| now >= expires)
    }

    fn expiration(&self) -> Outcome {
        if self.work.command.expires_at_ms.is_some() && self.gateway_deadline_passed() {
            Outcome::Expired
        } else if self.work.recovery {
            Outcome::Failed(Failure::ExecutionUncertain)
        } else if self.work.command.expires_at_ms.is_none() {
            Outcome::Expired
        } else {
            Outcome::Failed(Failure::DeviceTimeout)
        }
    }

    fn route_lost(&self) -> Outcome {
        if self.stage == Stage::Send && self.pending.is_none() {
            Outcome::Failed(Failure::DeviceOffline)
        } else {
            Outcome::Failed(Failure::ExecutionUncertain)
        }
    }

    pub(super) fn pending_id(&self) -> Option<u32> {
        self.pending.as_ref().map(Pending::id)
    }
}

impl<S: Store> Service<S> {
    fn power_target(&self, work: &Work) -> Result<Target, Failure> {
        if !self.ready {
            return Err(Failure::DeviceOffline);
        }
        let peer = self
            .peers
            .get(&work.command.device)
            .filter(|peer| peer.online)
            .ok_or(Failure::DeviceOffline)?;
        peer.power_target(work.command.endpoint)
            .ok_or(Failure::UnsupportedAction)
    }

    pub(super) fn start_command(&mut self, radio: Option<&mut dyn Radio>, now: Instant) {
        let Some(work) = self.store.next(false).or_else(|| self.store.next(true)) else {
            return;
        };
        let target = self.power_target(&work);
        let deadline = work.deadline();

        if work.recovery {
            if !work.was_accepted {
                self.complete(
                    work.command.command_id,
                    Outcome::Failed(Failure::ExecutionUncertain),
                    now,
                );
                return;
            }
            if matches!(deadline, Err(Outcome::Expired)) {
                self.complete(work.command.command_id, Outcome::Expired, now);
                return;
            }
            let (target, radio) = match (target, radio) {
                (Ok(target), Some(radio)) => (target, radio),
                (target, radio) => {
                    self.wait_recovery(&work, target.is_err(), radio, now);
                    return;
                }
            };
            let expires = deadline.ok().map_or(self.recovery_until, |deadline| {
                deadline.min(self.recovery_until)
            });
            self.command = Some(CommandJob {
                work,
                target,
                expires,
                stage: Stage::Readback,
                pending: None,
                next_try: now,
                route_woken: true,
            });
            self.start_read(radio);
            return;
        }

        let deadline = match deadline {
            Ok(deadline) => deadline,
            Err(outcome) => {
                self.complete(work.command.command_id, outcome, now);
                return;
            }
        };
        if now >= deadline {
            self.complete(work.command.command_id, Outcome::Expired, now);
            return;
        }
        let target = match target {
            Ok(target) => target,
            Err(failure) => {
                self.complete(work.command.command_id, Outcome::Failed(failure), now);
                return;
            }
        };
        let Some(radio) = radio else {
            return;
        };
        if let Err(err) = self
            .store
            .record(&work.command.command_id, Outcome::Accepted)
        {
            warn!("Could not persist accepted command: {err:#}");
            self.complete(
                work.command.command_id,
                Outcome::Failed(Failure::ExecutionUncertain),
                now,
            );
            return;
        }
        self.command = Some(CommandJob {
            work,
            target,
            expires: deadline,
            stage: Stage::Send,
            pending: None,
            next_try: now,
            route_woken: false,
        });
        self.start_write(radio, now);
    }

    fn wait_recovery(
        &mut self,
        work: &Work,
        target_missing: bool,
        radio: Option<&mut dyn Radio>,
        now: Instant,
    ) {
        if matches!(self.power_target(work), Err(Failure::UnsupportedAction)) {
            self.complete(
                work.command.command_id.clone(),
                Outcome::Failed(Failure::UnsupportedAction),
                now,
            );
            return;
        }
        if now >= self.recovery_until {
            self.complete(
                work.command.command_id.clone(),
                Outcome::Failed(Failure::ExecutionUncertain),
                now,
            );
            return;
        }
        if target_missing && now >= self.probe_at {
            self.probe_at = now + DISCOVERY_RETRY;
            if let Some(radio) = radio
                && let Ok(address) = radio.address_for(work.command.device.ieee())
            {
                self.observe(address, work.command.device.ieee(), now, Sighting::Resolved);
            }
        }
    }

    /// End the active command once it expired or its route no longer resolves.
    /// Returns whether a command was finished.
    pub(super) fn finish_stale_command(&mut self, now: Instant) -> bool {
        let Some(command) = &self.command else {
            return false;
        };
        let outcome = if command.expired(now) {
            command.expiration()
        } else if self.power_target(&command.work) != Ok(command.target) {
            command.route_lost()
        } else {
            return false;
        };
        self.finish_command(outcome);
        true
    }

    pub(super) fn command_tick(&mut self, radio: &mut dyn Radio, now: Instant) {
        if self.finish_stale_command(now) {
            return;
        }
        let Some(command) = &self.command else {
            return;
        };
        let (stage, idle, next_try) = (command.stage, command.pending.is_none(), command.next_try);
        match stage {
            Stage::Send if idle && now >= next_try => self.start_write(radio, now),
            Stage::Readback if idle => self.start_read(radio),
            _ => {}
        }
    }

    fn start_write(&mut self, radio: &mut dyn Radio, now: Instant) {
        let id = self.next_id();
        let Some(command) = &self.command else {
            return;
        };
        let target = command.target;
        let ieee = command.work.command.device.ieee();
        let on = command.work.command.on;
        let expires = command.expires;
        match radio.onoff(target, ieee, on, id) {
            Ok(()) => {
                if let Some(command) = &mut self.command {
                    command.pending = Some(Pending::new(id, target, ieee, Op::Send(on), expires));
                }
            }
            Err(OnOffError::RouteUnknown) => {
                if let Some(command) = &mut self.command {
                    command.next_try = now + ROUTE_RETRY;
                }
                if let Err(err) = radio.resolve(target.address) {
                    log::debug!("Resolve command route {target:?}: {err:#}");
                }
            }
            Err(OnOffError::Busy) => {
                if let Some(command) = &mut self.command {
                    command.next_try = now + SEND_RETRY;
                }
            }
            Err(OnOffError::RouteChanged) => {
                self.unresolved(target.address);
                self.finish_command(Outcome::Failed(Failure::DeviceOffline));
            }
            Err(OnOffError::Submit(code)) => {
                warn!("Could not submit Zigbee command to {target:?}: ESP error {code:#x}");
                self.finish_command(Outcome::Failed(Failure::ExecutionUncertain));
            }
        }
    }

    fn start_read(&mut self, radio: &mut dyn Radio) {
        let id = self.next_id();
        let Some(command) = &self.command else {
            return;
        };
        let target = command.target;
        let ieee = command.work.command.device.ieee();
        let expires = command.expires;
        if let Err(err) = radio.read(target, ATTRIBUTE_VALUE, id) {
            warn!("Could not read back Zigbee command: {err:#}");
            self.finish_command(Outcome::Failed(Failure::ExecutionUncertain));
        } else if let Some(command) = &mut self.command {
            command.pending = Some(Pending::new(
                id,
                target,
                ieee,
                Op::Read(ATTRIBUTE_VALUE),
                expires,
            ));
        }
    }

    pub(crate) fn command_event(&mut self, event: Event, now: Instant) {
        if self.finish_stale_command(now) {
            return;
        }
        if let Some(command) = &mut self.command
            && command.stage == Stage::Send
            && command.pending.is_none()
            && !command.route_woken
            && matches!(event, Event::Identity { address, ieee, status: 0 }
                    if address == command.target.address
                        && ieee == command.work.command.device.ieee())
        {
            command.next_try = now;
            command.route_woken = true;
        }
        let reply = self
            .command
            .as_mut()
            .and_then(|command| command.pending.as_mut())
            .and_then(|pending| pending.feed(event));
        let Some(reply) = reply else {
            return;
        };
        match reply {
            Receipt::Sent => {
                if let Some(command) = &mut self.command {
                    command.stage = Stage::Readback;
                    command.pending = None;
                }
            }
            Receipt::Attribute(attribute) => {
                let expected = self.command.as_ref().map(|command| command.work.command.on);
                let outcome = match (expected, decode(&attribute)) {
                    (Some(on), Some((POWER, Value::Bool(actual)))) if on == actual => {
                        Outcome::Succeeded
                    }
                    _ => Outcome::Failed(Failure::ExecutionUncertain),
                };
                self.finish_command(outcome);
            }
            Receipt::Rejected => {
                self.finish_command(Outcome::Failed(Failure::Rejected));
            }
            Receipt::Failed => {
                self.finish_command(Outcome::Failed(Failure::ExecutionUncertain));
            }
            _ => {}
        }
    }

    pub(super) fn finish_command(&mut self, outcome: Outcome) {
        if let Some(command) = self.command.take() {
            self.completion = Some((command.work.command.command_id, outcome));
            self.retry_at = Instant::now();
            self.result_retries = 0;
        }
    }

    fn complete(&mut self, id: String, outcome: Outcome, now: Instant) {
        self.completion = Some((id, outcome));
        self.retry_at = now;
        self.result_retries = 0;
    }
}
