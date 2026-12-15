//! Provisioning service: BLE peripheral + Wi-Fi onboarding.
//!
//! Owns the `tg_ble` host and the `tg_wifi` station while provisioning runs.
//! Writes arrive through the C provisioning queue; this task applies them and
//! publishes status on the BLE status characteristic. When the station gets an
//! IP the QR view is dismissed and the panel returns to the status page.
use crate::drivers::radio::{ble_provision as ble, connectivity, wifi};
use crate::drivers::sys::{ClockSync, unix_seconds};
use crate::gateway::{bus, command};
use embassy_time::{Duration, Timer};
use log::{info, warn};

const POLL_INTERVAL: Duration = Duration::from_millis(50);
const ZIGBEE_SETTLE_TIMEOUT: Duration = Duration::from_secs(15);

#[embassy_executor::task]
pub async fn provisioning_task(name: String) {
    wait_for_zigbee().await;
    if let Err(err) = ble::init() {
        warn!("BLE provisioning init: {err:#}");
        return;
    }
    let mut ready = false;
    for _ in 0..100 {
        if ble::ready() {
            ready = true;
            break;
        }
        Timer::after(POLL_INTERVAL).await;
    }
    if !ready {
        warn!("BLE provisioning: host did not become ready");
        return;
    }
    if let Err(err) = ble::prov_start(&name) {
        warn!("BLE provisioning start: {err:#}");
        return;
    }
    info!("BLE provisioning advertising as {name}");

    let mut wifi_initialized = false;
    let mut wifi_requested = false;
    let mut wifi_online = false;
    let mut sntp: Option<ClockSync> = None;
    let mut sntp_attempted = false;
    let mut time_synced = false;
    let mut wifi_ready = false;
    let mut ble_ready = false;

    loop {
        if let Some((kind, data)) = ble::prov_poll() {
            match kind {
                ble::KIND_WIFI => {
                    if wifi_online {
                        let _ = ble::prov_notify("{\"state\":\"online\"}");
                    } else {
                        let (ssid, password) = split_credentials(&data);
                        info!(
                            "BLE provisioning: Wi-Fi credentials received (ssid {} bytes)",
                            ssid.len()
                        );
                        if ssid.is_empty() {
                            let _ = ble::prov_notify("{\"state\":\"failed\",\"reason\":\"ssid\"}");
                        } else {
                            if !wifi_initialized {
                                match wifi::init() {
                                    Ok(()) => wifi_initialized = true,
                                    Err(err) => {
                                        warn!("Wi-Fi init: {err:#}");
                                        let _ = ble::prov_notify(
                                            "{\"state\":\"failed\",\"reason\":\"wifi_init\"}",
                                        );
                                        continue;
                                    }
                                }
                            }
                            match wifi::connect(ssid, password) {
                                Ok(()) => {
                                    wifi_requested = true;
                                    let _ = ble::prov_notify("{\"state\":\"connecting\"}");
                                }
                                Err(err) => {
                                    warn!("Wi-Fi connect: {err:#}");
                                    let _ = ble::prov_notify(
                                        "{\"state\":\"failed\",\"reason\":\"connect\"}",
                                    );
                                }
                            }
                        }
                    }
                }
                ble::KIND_TERMINAL => handle_terminal(&data),
                _ => {}
            }
        }

        // Status page indicators follow the live driver state, not just the
        // provisioning transition (an uplink that drops turns the icon off).
        let (has_ip, ip) = wifi::status();
        if has_ip != wifi_ready {
            wifi_ready = has_ip;
            bus::set_wifi_ready(has_ip);
        }
        let links_up = connectivity::ble_links() > 0;
        if links_up != ble_ready {
            ble_ready = links_up;
            bus::set_ble_ready(links_up);
        }

        if wifi_requested && !wifi_online && has_ip {
            wifi_online = true;
            let text = format!(
                "{{\"state\":\"online\",\"ip\":\"{}.{}.{}.{}\"}}",
                ip[0], ip[1], ip[2], ip[3]
            );
            let _ = ble::prov_notify(&text);
            bus::set_provisioning_active(false);
            info!("Provisioning complete, uplink {text}");
        }

        if wifi_online && !sntp_attempted {
            sntp_attempted = true;
            match ClockSync::start() {
                Ok(client) => {
                    info!("SNTP started, waiting for wall clock");
                    sntp = Some(client);
                }
                Err(err) => warn!("SNTP start: {err:#}"),
            }
        }

        if !time_synced
            && let Some(client) = sntp.as_ref()
            && client.synced()
        {
            time_synced = true;
            bus::set_time_synced(true);
            command::set_network_time(crate::drivers::sys::unix_millis());
            info!(
                "SNTP synced, wall clock valid (epoch {})",
                unix_seconds().unwrap_or(0)
            );
        }

        Timer::after(POLL_INTERVAL).await;
    }
}

/// Starting NimBLE while the Zigbee coordinator forms its first network can
/// stall BDB formation on a virgin `zb_nvs` partition. Bounded wait keeps
/// provisioning available even if the radio stack fails.
async fn wait_for_zigbee() {
    let mut waited = Duration::from_millis(0);
    while !bus::ui_snapshot().zigbee_ready && waited < ZIGBEE_SETTLE_TIMEOUT {
        Timer::after(POLL_INTERVAL).await;
        waited += POLL_INTERVAL;
    }
    if !bus::ui_snapshot().zigbee_ready {
        warn!("BLE provisioning: Zigbee not ready after {ZIGBEE_SETTLE_TIMEOUT:?}, continuing");
    }
}

fn split_credentials(data: &str) -> (&str, &str) {
    let data = data.trim_end_matches(['\r', '\0']);
    match data.split_once('\n') {
        Some((ssid, password)) => (ssid.trim_end_matches('\r'), password.trim_end_matches('\r')),
        None => (data, ""),
    }
}

fn handle_terminal(data: &str) {
    info!("BLE provisioning: terminal write: {data}");
    match parse_terminal(data) {
        Some((address_type, address)) => match ble::connect(address, address_type) {
            Ok(()) => {
                info!("BLE terminal connect requested");
                let _ = ble::prov_notify("{\"state\":\"terminal\",\"result\":\"connecting\"}");
            }
            Err(err) => {
                warn!("BLE terminal connect: {err:#}");
                let _ = ble::prov_notify("{\"state\":\"terminal\",\"result\":\"failed\"}");
            }
        },
        None => {
            let _ = ble::prov_notify("{\"state\":\"terminal\",\"result\":\"invalid\"}");
        }
    }
}

/// Parse `<sensor|controller> <addr> [public|random]`; the address may use
/// `AA:BB:CC:DD:EE:FF` or 12 hex digits. Returns the NimBLE little-endian
/// address plus the address type (0 public, 1 random).
pub(crate) fn parse_terminal(data: &str) -> Option<(u8, [u8; 6])> {
    let mut parts = data.split_whitespace();
    let role = parts.next()?;
    if !role.eq_ignore_ascii_case("sensor") && !role.eq_ignore_ascii_case("controller") {
        return None;
    }
    let address = parse_address(parts.next()?)?;
    let kind = parts.next().unwrap_or("random");
    let address_type = if kind.eq_ignore_ascii_case("public") {
        0
    } else if kind.eq_ignore_ascii_case("random") {
        1
    } else {
        return None;
    };
    Some((address_type, address))
}

fn parse_address(text: &str) -> Option<[u8; 6]> {
    let hex: String = text.chars().filter(|c| c.is_ascii_hexdigit()).collect();
    if hex.len() != 12 {
        return None;
    }
    let mut big_endian = [0u8; 6];
    for (index, slot) in big_endian.iter_mut().enumerate() {
        *slot = u8::from_str_radix(&hex[index * 2..index * 2 + 2], 16).ok()?;
    }
    let mut little_endian = [0u8; 6];
    for index in 0..6 {
        little_endian[index] = big_endian[5 - index];
    }
    Some(little_endian)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn credentials_split_on_the_first_newline() {
        assert_eq!(split_credentials("home\nsecret123"), ("home", "secret123"));
        assert_eq!(split_credentials("home"), ("home", ""));
    }

    #[test]
    fn terminal_parses_colon_and_plain_addresses() {
        assert_eq!(
            parse_terminal("sensor AA:BB:CC:DD:EE:FF public"),
            Some((0, [0xff, 0xee, 0xdd, 0xcc, 0xbb, 0xaa]))
        );
        assert_eq!(
            parse_terminal("controller aabbccddeeff"),
            Some((1, [0xff, 0xee, 0xdd, 0xcc, 0xbb, 0xaa]))
        );
        assert_eq!(parse_terminal("sensor zz"), None);
        assert_eq!(parse_terminal("light aabbccddeeff"), None);
    }
}
