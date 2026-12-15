//! Provisioning service: BLE peripheral + Wi-Fi onboarding + terminal scan.
//!
//! Owns the `tg_ble` host and the `tg_wifi` station while provisioning runs.
//! Writes arrive through the C provisioning queue; this task applies them and
//! publishes status on the BLE status characteristic. When the station gets an
//! IP the QR view is dismissed and the panel returns to the status page.
use crate::drivers::radio::{ble_provision as ble, connectivity, wifi};
use crate::drivers::sys::{ClockSync, unix_seconds};
use crate::gateway::ble_scan::{self, ScanCollector, TerminalCommand};
use crate::gateway::{bus, command};
use embassy_time::{Duration, Instant, Timer};
use log::{info, warn};

const POLL_INTERVAL: Duration = Duration::from_millis(50);
const ZIGBEE_SETTLE_TIMEOUT: Duration = Duration::from_secs(15);
const CONNECT_TIMEOUT: Duration = Duration::from_secs(12);
const MAX_SCAN_EVENTS_PER_TICK: usize = 16;
const MAX_GATT_EVENTS_PER_TICK: usize = 16;

struct PendingConnect {
    address: String,
    deadline: Instant,
}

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
    let mut scan: Option<ScanCollector> = None;
    let mut pending_connect: Option<PendingConnect> = None;
    let mut active_links: Vec<(u16, String)> = Vec::new();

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
                ble::KIND_TERMINAL => handle_terminal(
                    &data,
                    &mut scan,
                    &mut pending_connect,
                    &active_links,
                ),
                _ => {}
            }
        }

        let mut host_reset = None;
        for _ in 0..MAX_SCAN_EVENTS_PER_TICK {
            match ble::poll_scan_event() {
                Ok(Some(ble::ScanEvent::Report {
                    address,
                    address_type,
                    rssi,
                    data,
                })) => {
                    if let Some(collector) = scan.as_mut() {
                        collector.on_report(address, address_type, rssi, &data);
                    }
                }
                Ok(Some(ble::ScanEvent::Complete(reason))) => {
                    if let Some(collector) = scan.take() {
                        let devices = collector.finish();
                        info!(
                            "BLE terminal scan complete: reason={reason}, compatible={}",
                            devices.len()
                        );
                        for device in &devices {
                            let _ = ble::prov_notify(&device.notification_json());
                        }
                        let _ = ble::prov_notify(&ble_scan::scan_complete_json(devices.len()));
                    }
                }
                Ok(Some(ble::ScanEvent::Reset(reason))) => {
                    host_reset = Some(reason);
                    break;
                }
                Ok(None) => break,
                Err(err) => {
                    warn!("BLE scan event poll: {err:#}");
                    break;
                }
            }
        }
        if let Some(reason) = host_reset {
            warn!("BLE host reset: reason={reason}");
            if scan.take().is_some() {
                let _ = ble::prov_notify(&ble_scan::scan_failed_json("reset"));
            }
            if let Some(pending) = pending_connect.take() {
                let _ = ble::prov_notify(&ble_scan::terminal_json(
                    "failed",
                    Some(&pending.address),
                    None,
                ));
            }
            for (_, address) in active_links.drain(..) {
                let _ = ble::prov_notify(&ble_scan::terminal_json(
                    "disconnected",
                    Some(&address),
                    None,
                ));
            }
        }

        for _ in 0..MAX_GATT_EVENTS_PER_TICK {
            match ble::poll_gatt_event() {
                Ok(Some(ble::GattEvent::Link { connection, status })) => {
                    if let Some(pending) = pending_connect.take() {
                        if status == 0 {
                            info!(
                                "BLE terminal connected: {} (conn {connection})",
                                pending.address
                            );
                            active_links.push((connection, pending.address.clone()));
                            let _ = ble::prov_notify(&ble_scan::terminal_json(
                                "connected",
                                Some(&pending.address),
                                Some(connection),
                            ));
                        } else {
                            warn!(
                                "BLE terminal connect failed: {} status={status}",
                                pending.address
                            );
                            let _ = ble::prov_notify(&ble_scan::terminal_json(
                                "failed",
                                Some(&pending.address),
                                None,
                            ));
                        }
                    } else if status == 0 {
                        info!("BLE central link up: conn {connection}");
                    } else {
                        warn!("BLE central link failed: conn {connection} status={status}");
                    }
                }
                Ok(Some(ble::GattEvent::Unlink { connection, reason })) => {
                    if let Some(index) = active_links
                        .iter()
                        .position(|(active, _)| *active == connection)
                    {
                        let (_, address) = active_links.remove(index);
                        info!(
                            "BLE terminal disconnected: {address} (conn {connection}, reason {reason})"
                        );
                        let _ = ble::prov_notify(&ble_scan::terminal_json(
                            "disconnected",
                            Some(&address),
                            Some(connection),
                        ));
                    }
                }
                Ok(Some(ble::GattEvent::Other)) => {}
                Ok(None) => break,
                Err(err) => {
                    warn!("BLE GATT event poll: {err:#}");
                    break;
                }
            }
        }

        if pending_connect
            .as_ref()
            .is_some_and(|pending| Instant::now() >= pending.deadline)
            && let Some(pending) = pending_connect.take()
        {
            warn!("BLE terminal connect timed out: {}", pending.address);
            let _ = ble::prov_notify(&ble_scan::terminal_json(
                "failed",
                Some(&pending.address),
                None,
            ));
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

fn handle_terminal(
    data: &str,
    scan: &mut Option<ScanCollector>,
    pending_connect: &mut Option<PendingConnect>,
    active_links: &[(u16, String)],
) {
    info!("BLE provisioning: terminal write received");
    match ble_scan::parse_control(data) {
        Some(TerminalCommand::Scan) => start_scan(scan, pending_connect),
        Some(TerminalCommand::Connect {
            role,
            address,
            address_type,
        }) => {
            let display = ble_scan::display_address(address);
            info!(
                "BLE terminal connect requested: role={} address={display} type={}",
                role.as_str(),
                ble_scan::address_type_name(address_type)
            );
            if scan.is_some() || pending_connect.is_some() {
                let _ = ble::prov_notify(&ble_scan::terminal_json(
                    "failed",
                    Some(&display),
                    None,
                ));
                return;
            }
            if let Some((connection, _)) = active_links
                .iter()
                .find(|(_, active_address)| active_address == &display)
            {
                info!("BLE terminal already connected: {display} (conn {connection})");
                let _ = ble::prov_notify(&ble_scan::terminal_json(
                    "connected",
                    Some(&display),
                    Some(*connection),
                ));
                return;
            }
            match ble::connect(address, address_type) {
                Ok(()) => {
                    *pending_connect = Some(PendingConnect {
                        address: display.clone(),
                        deadline: Instant::now() + CONNECT_TIMEOUT,
                    });
                    let _ = ble::prov_notify(&ble_scan::terminal_json(
                        "connecting",
                        Some(&display),
                        None,
                    ));
                }
                Err(err) => {
                    warn!("BLE terminal connect: {err:#}");
                    let _ = ble::prov_notify(&ble_scan::terminal_json(
                        "failed",
                        Some(&display),
                        None,
                    ));
                }
            }
        }
        None => {
            let _ = ble::prov_notify(&ble_scan::terminal_json("invalid", None, None));
        }
    }
}

fn start_scan(scan: &mut Option<ScanCollector>, pending_connect: &Option<PendingConnect>) {
    if scan.is_some() {
        let _ = ble::prov_notify(&ble_scan::scan_started_json());
        return;
    }
    if pending_connect.is_some() {
        let _ = ble::prov_notify(&ble_scan::scan_failed_json("busy"));
        return;
    }
    match ble::scan_start(ble_scan::SCAN_DURATION_MS) {
        Ok(()) => {
            *scan = Some(ScanCollector::new());
            info!(
                "BLE terminal scan started ({} ms)",
                ble_scan::SCAN_DURATION_MS
            );
            let _ = ble::prov_notify(&ble_scan::scan_started_json());
        }
        Err(err) => {
            warn!("BLE terminal scan start: {err:#}");
            let _ = ble::prov_notify(&ble_scan::scan_failed_json("start"));
        }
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
