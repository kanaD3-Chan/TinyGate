//! Pure Wi-Fi station keepalive & reconnect policy state machine.
//!
//! Tracks saved or BLE-provisioned credentials, reconnects automatically after
//! transient disconnects or boot-time AP unavailability with bounded exponential
//! backoff, breaks out of stalled association/DHCP attempts via disconnect, and
//! reports when Wi-Fi is actively recovering so lower-priority BLE/Zigbee work
//! can yield the 2.4 GHz radio (`Wi-Fi > BLE > Zigbee`).
use embassy_time::{Duration, Instant};

const INITIAL_RETRY_DELAY: Duration = Duration::from_secs(2);
const MAX_RETRY_DELAY: Duration = Duration::from_secs(30);
const RETRY_AFTER_DROP_DELAY: Duration = Duration::from_secs(1);
const STALL_TIMEOUT: Duration = Duration::from_secs(25);
const DISCONNECT_GUARD: Duration = Duration::from_secs(3);

/// Read-only station status snapshot fed into [`WifiKeepalive::poll`].
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct LinkSnapshot {
    pub initialized: bool,
    pub scanning: bool,
    pub connecting: bool,
    pub disconnecting: bool,
    pub associated: bool,
    pub has_ip: bool,
    pub disconnect_reason: u16,
}

/// Hardware driver action requested by the keepalive policy.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Action {
    None,
    Disconnect,
    Connect { ssid: String, password: String },
}

/// Bounded transition flags emitted by [`WifiKeepalive::poll`].
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Transition {
    pub gained_ip: bool,
    pub lost_ip: bool,
}

/// Compute bounded doubled backoff duration cleanly for `embassy_time::Duration`.
pub(crate) fn next_backoff(current: Duration, max: Duration) -> Duration {
    Duration::from_millis(current.as_millis().saturating_mul(2)).min(max)
}

#[derive(Default)]
pub struct WifiKeepalive {
    credentials: Option<(String, String)>,
    pending_save: bool,
    notify_online: bool,
    pending_switch_disconnect: bool,
    next_retry: Option<Instant>,
    retry_delay: Duration,
    stall_since: Option<Instant>,
    disconnect_issued_at: Option<Instant>,
}

impl WifiKeepalive {
    pub fn new() -> Self {
        Self {
            credentials: None,
            pending_save: false,
            notify_online: false,
            pending_switch_disconnect: false,
            next_retry: None,
            retry_delay: INITIAL_RETRY_DELAY,
            stall_since: None,
            disconnect_issued_at: None,
        }
    }

    /// Seed credentials loaded from flash at boot; first connect runs immediately.
    pub fn set_saved(&mut self, ssid: String, password: String, now: Instant) {
        self.credentials = Some((ssid, password));
        self.pending_save = false;
        self.notify_online = false;
        self.pending_switch_disconnect = false;
        self.retry_delay = INITIAL_RETRY_DELAY;
        self.next_retry = Some(now);
        self.stall_since = None;
        self.disconnect_issued_at = None;
    }

    /// Accept newly provisioned credentials (never persisted until IP succeeds).
    /// Returns `true` if a disconnect of an active/stalled station link is needed first.
    pub fn set_provisioned(&mut self, ssid: String, password: String, now: Instant) {
        self.credentials = Some((ssid, password));
        self.pending_save = true;
        self.notify_online = true;
        self.pending_switch_disconnect = true;
        self.retry_delay = INITIAL_RETRY_DELAY;
        self.next_retry = Some(now);
        self.stall_since = None;
        self.disconnect_issued_at = None;
    }

    pub fn has_credentials(&self) -> bool {
        self.credentials.is_some()
    }

    /// Credentials waiting to be committed to NVS once IPv4 uplink succeeds.
    pub fn take_pending_save(&mut self) -> Option<(String, String)> {
        if self.pending_save {
            self.pending_save = false;
            self.credentials.clone()
        } else {
            None
        }
    }

    /// True if BLE provisioning is waiting for the `"online"` notification.
    pub fn take_notify_online(&mut self) -> bool {
        let notify = self.notify_online;
        self.notify_online = false;
        notify
    }

    /// True while Wi-Fi is actively negotiating link/IP on 2.4 GHz, so BLE
    /// terminal background retries should yield until Wi-Fi finishes or backs off.
    pub fn should_yield_ble_retry(&self, status: &LinkSnapshot) -> bool {
        status.scanning
            || status.connecting
            || status.disconnecting
            || (status.associated && !status.has_ip)
    }

    /// Advance keepalive state for one service tick.
    pub fn poll(
        &mut self,
        status: &LinkSnapshot,
        was_online: bool,
        now: Instant,
    ) -> (Transition, Action) {
        let mut transition = Transition::default();

        if status.has_ip && !was_online {
            transition.gained_ip = true;
            self.retry_delay = INITIAL_RETRY_DELAY;
            self.next_retry = None;
            self.stall_since = None;
            self.pending_switch_disconnect = false;
            self.disconnect_issued_at = None;
            return (transition, Action::None);
        }

        if !status.has_ip && was_online {
            transition.lost_ip = true;
            self.retry_delay = INITIAL_RETRY_DELAY;
            self.next_retry = Some(now + RETRY_AFTER_DROP_DELAY);
            self.stall_since = None;
            self.disconnect_issued_at = None;
        }

        if status.has_ip {
            self.stall_since = None;
            self.disconnect_issued_at = None;
            return (transition, Action::None);
        }

        if !status.initialized || status.scanning || status.disconnecting {
            return (transition, Action::None);
        }

        let Some((ssid, password)) = self.credentials.as_ref() else {
            return (transition, Action::None);
        };

        // Credentials were replaced while an old session or connect attempt was active.
        if self.pending_switch_disconnect && (status.connecting || status.associated) {
            if self.can_issue_disconnect(now) {
                self.disconnect_issued_at = Some(now);
                return (transition, Action::Disconnect);
            }
            return (transition, Action::None);
        }

        // Station returned idle: either retry immediately (fresh switch), back off
        // after a failed attempt, or launch once retry deadline elapses.
        if !status.connecting && !status.associated {
            if self.stall_since.take().is_some() && !self.pending_switch_disconnect {
                let delay = self.retry_delay;
                self.next_retry = Some(now + delay);
                self.retry_delay = next_backoff(delay, MAX_RETRY_DELAY);
            }
            self.disconnect_issued_at = None;
            self.pending_switch_disconnect = false;
            let due = self.next_retry.unwrap_or(now);
            if now >= due {
                return (
                    transition,
                    Action::Connect {
                        ssid: ssid.clone(),
                        password: password.clone(),
                    },
                );
            }
            return (transition, Action::None);
        }

        // Actively connecting or associated without IP (DHCP pending / lost IP):
        // bound how long we stay stuck before issuing a clean disconnect + retry.
        let since = *self.stall_since.get_or_insert(now);
        if now.saturating_duration_since(since) >= STALL_TIMEOUT && self.can_issue_disconnect(now) {
            self.disconnect_issued_at = Some(now);
            return (transition, Action::Disconnect);
        }

        (transition, Action::None)
    }

    /// Record outcome after calling `wifi::connect(...)`.
    pub fn on_connect_submitted(&mut self, now: Instant, succeeded: bool) {
        self.pending_switch_disconnect = false;
        self.disconnect_issued_at = None;
        if succeeded {
            self.stall_since = Some(now);
            // Guard against instant retry if driver hasn't flipped `connecting` yet;
            // real backoff is armed when the in-flight attempt returns to idle.
            self.next_retry = Some(now + RETRY_AFTER_DROP_DELAY);
        } else {
            self.stall_since = None;
            let delay = self.retry_delay;
            self.next_retry = Some(now + delay);
            self.retry_delay = next_backoff(delay, MAX_RETRY_DELAY);
        }
    }

    /// Record outcome after calling `wifi::disconnect()`.
    pub fn on_disconnect_submitted(&mut self, now: Instant, succeeded: bool) {
        if succeeded {
            self.stall_since = None;
            self.next_retry = Some(now + RETRY_AFTER_DROP_DELAY);
        } else {
            let delay = self.retry_delay;
            self.next_retry = Some(now + delay);
            self.retry_delay = next_backoff(delay, MAX_RETRY_DELAY);
        }
    }

    fn can_issue_disconnect(&self, now: Instant) -> bool {
        self.disconnect_issued_at
            .is_none_or(|issued| now.saturating_duration_since(issued) >= DISCONNECT_GUARD)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn idle_init() -> LinkSnapshot {
        LinkSnapshot {
            initialized: true,
            ..LinkSnapshot::default()
        }
    }

    #[test]
    fn reconnects_with_bounded_backoff_on_boot_failure_and_link_drop() {
        let t0 = Instant::from_secs(10);
        let mut keepalive = WifiKeepalive::new();
        keepalive.set_saved("HomeAP".into(), "secret123".into(), t0);

        // Initial attempt due immediately.
        let (tr, act) = keepalive.poll(&idle_init(), false, t0);
        assert_eq!(tr, Transition::default());
        assert_eq!(
            act,
            Action::Connect {
                ssid: "HomeAP".into(),
                password: "secret123".into(),
            }
        );
        keepalive.on_connect_submitted(t0, true);

        // Attempt fails cleanly (station becomes idle again) -> waits INITIAL_RETRY_DELAY (2s).
        let (tr, act) = keepalive.poll(&idle_init(), false, t0 + Duration::from_millis(500));
        assert_eq!(tr, Transition::default());
        assert_eq!(act, Action::None);

        let t_fail1 = t0 + Duration::from_millis(500);
        assert_eq!(
            keepalive
                .poll(&idle_init(), false, t_fail1 + Duration::from_secs(1))
                .1,
            Action::None
        );

        let t1 = t_fail1 + Duration::from_secs(2);
        let (_, act) = keepalive.poll(&idle_init(), false, t1);
        assert!(matches!(act, Action::Connect { .. }));
        keepalive.on_connect_submitted(t1, false);

        // Subsequent retries double up to 30s cap: 4s, 8s, 16s, 30s, 30s.
        let expected_secs = [4u64, 8, 16, 30, 30];
        let mut now = t1;
        for secs in expected_secs {
            let before = now + Duration::from_secs(secs - 1);
            assert_eq!(keepalive.poll(&idle_init(), false, before).1, Action::None);
            now += Duration::from_secs(secs);
            assert!(matches!(
                keepalive.poll(&idle_init(), false, now).1,
                Action::Connect { .. }
            ));
            keepalive.on_connect_submitted(now, false);
        }

        // Link comes up -> resets backoff.
        let online = LinkSnapshot {
            initialized: true,
            associated: true,
            has_ip: true,
            ..LinkSnapshot::default()
        };
        let t_up = now + Duration::from_secs(2);
        let (tr, act) = keepalive.poll(&online, false, t_up);
        assert!(tr.gained_ip);
        assert_eq!(act, Action::None);

        // Later drops -> transitions lost_ip and reconnects gently after 1s, reset to 2s backoff.
        let t_drop = t_up + Duration::from_secs(100);
        let (tr, act) = keepalive.poll(&idle_init(), true, t_drop);
        assert!(tr.lost_ip);
        assert_eq!(act, Action::None);
        let (_, act) = keepalive.poll(&idle_init(), false, t_drop + Duration::from_secs(1));
        assert!(matches!(act, Action::Connect { .. }));
    }

    #[test]
    fn disconnects_stalled_assoc_without_ip_and_allows_reprovisioning() {
        let t0 = Instant::from_secs(1);
        let mut keepalive = WifiKeepalive::new();
        keepalive.set_saved("OldAP".into(), "password1".into(), t0);
        assert!(matches!(
            keepalive.poll(&idle_init(), false, t0).1,
            Action::Connect { .. }
        ));
        keepalive.on_connect_submitted(t0, true);

        // Stuck associated without DHCP IP for 25s triggers Disconnect.
        let assoc_no_ip = LinkSnapshot {
            initialized: true,
            associated: true,
            has_ip: false,
            ..LinkSnapshot::default()
        };
        assert!(keepalive.should_yield_ble_retry(&assoc_no_ip));
        assert_eq!(
            keepalive
                .poll(&assoc_no_ip, false, t0 + Duration::from_secs(24))
                .1,
            Action::None
        );
        assert_eq!(
            keepalive
                .poll(&assoc_no_ip, false, t0 + Duration::from_secs(25))
                .1,
            Action::Disconnect
        );
        keepalive.on_disconnect_submitted(t0 + Duration::from_secs(25), true);

        // User writes new credentials over BLE while old attempt is connecting.
        let t_prov = t0 + Duration::from_secs(40);
        let connecting = LinkSnapshot {
            initialized: true,
            connecting: true,
            ..LinkSnapshot::default()
        };
        keepalive.set_provisioned("NewAP".into(), "password2".into(), t_prov);
        assert_eq!(
            keepalive.poll(&connecting, false, t_prov).1,
            Action::Disconnect
        );

        // Once station becomes idle, connects immediately with the new SSID.
        let (_, act) = keepalive.poll(&idle_init(), false, t_prov + Duration::from_millis(50));
        assert_eq!(
            act,
            Action::Connect {
                ssid: "NewAP".into(),
                password: "password2".into(),
            }
        );
        let online = LinkSnapshot {
            initialized: true,
            associated: true,
            has_ip: true,
            ..LinkSnapshot::default()
        };
        let (tr, _) = keepalive.poll(&online, false, t_prov + Duration::from_secs(2));
        assert!(tr.gained_ip);
        assert!(keepalive.take_notify_online());
        assert_eq!(
            keepalive.take_pending_save(),
            Some(("NewAP".into(), "password2".into()))
        );
    }
}
