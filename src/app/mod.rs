//! Firmware composition root: board probes, identity, UI thread, main executor.
use crate::drivers::board::{button, rgb};
use crate::drivers::radio::connectivity;
use crate::drivers::sys;
use crate::gateway::management::{DEFAULT_HTTP_PORT, GatewayInfo};
use crate::gateway::{
    self, bus, command, identity, local_service, provisioning, provisioning_service,
};
use crate::ui::{self, Ui};
use anyhow::Result;
use embassy_executor::{Executor, SpawnError, SpawnToken, Spawner};
use esp_idf_svc::nvs::EspDefaultNvsPartition;
use log::{info, warn};
use static_cell::StaticCell;

mod runtime;

static UI_EXECUTOR: StaticCell<Executor> = StaticCell::new();
static MAIN_EXECUTOR: StaticCell<Executor> = StaticCell::new();

/// Assemble the gateway and run the dual-executor loop. Never returns while
/// the firmware is healthy.
pub fn run() -> Result<()> {
    let _hardware = Hardware::probe();
    let boot_uptime_ms = log_system()?;

    let (identity, nvs_partition) = boot_identity();
    info!(
        "Identity: gateway_id={} boot_id={} boot_counter={}",
        identity.gateway_id(),
        identity.boot_id,
        identity.boot_counter
    );

    let (provisioning, ble_name) = provisioning_plan(&identity);
    if provisioning.is_some() {
        bus::set_provisioning_active(true);
    }
    let local_info = local_gateway_info(&identity, &ble_name);
    let ble_store = gateway::settings::BleStore::open(nvs_partition);
    spawn_ui(Ui::new(), boot_uptime_ms, provisioning.clone())?;
    MAIN_EXECUTOR.init(Executor::new()).run(move |spawner| {
        spawn(spawner, gateway::zigbee::coordinator_service());
        spawn(spawner, local_service::local_service_task(local_info));
        spawn(
            spawner,
            provisioning_service::provisioning_task(ble_name, ble_store),
        );
    })
}

// Board probes: every peripheral degrades individually, so a missing part
// never blocks the firmware. The OLED is owned by `ui::Ui` instead.
// The handles are pure ownership guards: dropping one shuts its C component
// down. No task consumes them until the button/power milestones land, so the
// `_` prefix marks them as held for their lifetime side effect.
struct Hardware {
    _rgb: Option<rgb::Rgb>,
    _button: Option<button::Button>,
}

impl Hardware {
    /// Probe all board peripherals, degrading each one on failure.
    fn probe() -> Self {
        Self {
            _rgb: probe_rgb(),
            _button: probe_button(),
        }
    }
}

/// Log chip, reset and heap state once at boot. Returns the driver-measured
/// boot uptime so the UI can render a clock without touching `drivers::sys`.
fn log_system() -> Result<u64> {
    let system = sys::system_info()?;
    info!(
        "Chip model={} revision={} cores={} reset={} heap={} min_heap={} largest={}",
        system.chip_model,
        system.revision,
        system.cores,
        system.reset_reason,
        system.free_heap_bytes,
        system.minimum_free_heap_bytes,
        system.largest_free_block_bytes
    );
    Ok(system.uptime_ms)
}

fn probe_rgb() -> Option<rgb::Rgb> {
    match rgb::Rgb::new() {
        Ok(mut led) => {
            if let Err(err) = led.set(0, 0, 255, 24) {
                warn!("RGB init color: {err:#}");
            }
            Some(led)
        }
        Err(err) => {
            warn!("RGB unavailable: {err:#}");
            None
        }
    }
}

fn probe_button() -> Option<button::Button> {
    match button::Button::new() {
        Ok(button) => {
            info!("Button ready: GPIO9 -> GND, pull-up, debounce=30ms long=1000ms");
            Some(button)
        }
        Err(err) => {
            warn!("Button unavailable: {err:#}");
            None
        }
    }
}

fn boot_identity() -> (identity::Identity, Option<EspDefaultNvsPartition>) {
    match EspDefaultNvsPartition::take() {
        Ok(partition) => {
            let identity = identity::Identity::from_partition(partition.clone());
            if let Err(err) = command::init(partition.clone()) {
                log::warn!("Command journal unavailable: {err:#}");
            }
            (identity, Some(partition))
        }
        Err(_) => (identity::Identity::load(), None),
    }
}

/// Decide whether the panel must show the provisioning QR: no Wi-Fi uplink and
/// no BLE terminal attached yet. Returns the QR payload (when needed) and the
/// BLE advertising name for the provisioning service.
fn provisioning_plan(identity: &identity::Identity) -> (Option<String>, String) {
    let mac = connectivity::mac();
    let ble_name = provisioning::ble_name(&mac);
    let wifi_has_ip = connectivity::wifi_has_ip();
    let ble_links = connectivity::ble_links();
    if !provisioning::needs_provisioning(wifi_has_ip, ble_links) {
        return (None, ble_name);
    }
    let token = provisioning::token(&mac, identity.boot_counter);
    let payload = provisioning::qr_payload(identity.gateway_id(), &token);
    info!(
        "Provisioning required (wifi_has_ip={wifi_has_ip}, ble_links={ble_links}, ble_name={ble_name}): QR={payload}"
    );
    (Some(payload), ble_name)
}

/// Identity and names used by the local mDNS/HTTP management service.
fn local_gateway_info(identity: &identity::Identity, instance_name: &str) -> GatewayInfo {
    let mac = connectivity::mac();
    GatewayInfo {
        gateway_id: identity.gateway_id().to_string(),
        hostname: format!("tinygate-{:02x}{:02x}", mac[4], mac[5]),
        instance_name: instance_name.to_string(),
        boot_id: identity.boot_id.clone(),
        boot_counter: identity.boot_counter,
        port: DEFAULT_HTTP_PORT,
    }
}

/// The screen gets its own low-priority executor thread. Without a panel the
/// firmware keeps running degraded and the thread is never created.
fn spawn_ui(screen: Option<Ui>, boot_uptime_ms: u64, provisioning: Option<String>) -> Result<()> {
    let Some(screen) = screen else {
        return Ok(());
    };
    std::thread::Builder::new()
        .name("ui".into())
        .stack_size(12 * 1024)
        .spawn(move || {
            UI_EXECUTOR
                .init(Executor::new())
                .run(|spawner| spawn(spawner, ui::ui_task(screen, boot_uptime_ms, provisioning)))
        })?;
    Ok(())
}

fn spawn(spawner: Spawner, task: Result<SpawnToken<impl Sized>, SpawnError>) {
    match task {
        Ok(token) => spawner.spawn(token),
        Err(err) => log::error!("Could not spawn task: {err:?}"),
    }
}
