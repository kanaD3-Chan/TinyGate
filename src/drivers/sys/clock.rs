//! Wall-clock synchronization over SNTP (ESP-IDF lwIP client).
//!
//! The owner keeps the `ClockSync` value alive for the lifetime of the task:
//! dropping it stops the SNTP client and releases the single-instance slot.
use anyhow::{Result, anyhow};
use esp_idf_svc::sntp::{EspSntp, OperatingMode, SntpConf, SyncMode, SyncStatus};

pub(crate) struct ClockSync {
    sntp: EspSntp<'static>,
}

impl ClockSync {
    /// Start SNTP polling. Call only after the station has an IP address.
    pub(crate) fn start() -> Result<Self> {
        let mut conf = SntpConf {
            operating_mode: OperatingMode::Poll,
            sync_mode: SyncMode::Immediate,
            ..Default::default()
        };
        // Reachable inside mainland China first; the remaining slots are used
        // when CONFIG_LWIP_SNTP_MAX_SERVERS is raised above one.
        for (slot, server) in
            conf.servers
                .iter_mut()
                .zip(["ntp.aliyun.com", "ntp.tencent.com", "pool.ntp.org"])
        {
            *slot = server;
        }
        let sntp = EspSntp::new(&conf).map_err(|err| anyhow!("SNTP start: {err:?}"))?;
        Ok(Self { sntp })
    }

    /// True once the first SNTP reply has been applied to the system clock.
    /// `sntp_get_sync_status()` clears COMPLETED when read, so also accept a
    /// wall clock that has clearly been set (after 2024-01-01).
    pub(crate) fn synced(&self) -> bool {
        if self.sntp.get_sync_status() == SyncStatus::Completed {
            return true;
        }
        unix_seconds().is_some_and(|seconds| seconds > 1_704_067_200)
    }
}

/// Current Unix time when the system clock is past the 1970 epoch.
pub(crate) fn unix_seconds() -> Option<u64> {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .ok()
        .map(|duration| duration.as_secs())
}

/// Wall-clock milliseconds, or `None` until SNTP has set a plausible time.
pub(crate) fn unix_millis() -> Option<u64> {
    let millis = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .ok()?
        .as_millis()
        .try_into()
        .ok()?;
    (millis > 1_704_067_200_000).then_some(millis)
}
