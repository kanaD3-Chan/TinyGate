//! The screen gateway: every OLED update goes through this module.
//!
//! `Ui::new` probes the display and owns it for the whole firmware run. The
//! status page is fixed-layout: row 0 is the top bar, rows 2 and 4 are the
//! status pair. `ViewState` is pure text; only `Ui` touches the panel.
use crate::drivers::board::display::Display;
use crate::gateway::bus::{self, UiSnapshot};
use crate::gateway::model::Value;
use anyhow::Result;
use embassy_time::{Duration, Instant, Ticker};
use log::{info, warn};
use qrcodegen::{QrCode, QrCodeEcc};
use std::fmt;

/// Text columns of the OLED canvas: 21 glyph cells of 6 px.
const WIDTH: usize = 21;

/// An 11x7 icon rendered from two paired character cells. `Display` maps
/// U+E080..U+E0FF onto the C canvas icon code space.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Icon {
    left: u8,
    right: u8,
}

macro_rules! icons {
    ($($name:ident = ($left:literal, $right:literal)),* $(,)?) => {
        impl Icon {
            $(pub const $name: Icon = Icon { left: $left, right: $right };)*
        }
    };
}

icons! {
    WIFI = (0x80, 0x81),
    BLE = (0x82, 0x83),
    ZB = (0x84, 0x85),
    BAT = (0x86, 0x87),
    LINK = (0x88, 0x89),
    WARN = (0x8A, 0x8B),
    HEART = (0x8C, 0x8D),
    SIG = (0x8E, 0x8F),
}

impl Icon {
    fn half_byte(&self, side: u8) -> char {
        // Invariant: 0xE000 + u8 stays inside the Unicode private-use block.
        char::from_u32(0xE000 + u32::from(side)).expect("valid private-use char")
    }

    pub fn half_left(&self) -> char {
        self.half_byte(self.left)
    }

    pub fn half_right(&self) -> char {
        self.half_byte(self.right)
    }
}

impl fmt::Display for Icon {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        fmt::Write::write_char(f, self.half_left())?;
        fmt::Write::write_char(f, self.half_right())
    }
}

#[derive(Clone, Copy, Debug, Default)]
pub struct Links {
    pub wifi: bool,
    pub ble: bool,
    pub zigbee: bool,
}

pub struct Ui {
    display: Display,
}

impl Ui {
    /// Probe the OLED and take it over, or `None` when absent. This is the
    /// only place the display driver is constructed.
    pub fn new() -> Option<Ui> {
        match Display::new() {
            Ok(display) => {
                match display.address() {
                    Ok(address) => {
                        info!("SSD1306 ready: address=0x{address:02X}")
                    }
                    Err(err) => warn!("OLED address probe: {err:#}"),
                }
                Some(Ui { display })
            }
            Err(err) => {
                warn!("OLED unavailable (SDA20/SCL19): {err:#}");
                None
            }
        }
    }

    /// Top bar plus the standard status pair. `time` is right-aligned.
    pub fn draw(&mut self, links: Links, time: &str, peer: &str, metrics: &[String]) -> Result<()> {
        let wifi = if links.wifi { Icon::WIFI } else { Icon::WARN };
        let ble = if links.ble { Icon::BLE } else { Icon::WARN };
        let zigbee = if links.zigbee { Icon::ZB } else { Icon::WARN };
        let width = WIDTH - 6;
        self.row(0, &format!("{wifi}{ble}{zigbee}{time:>width$}"))?;
        self.row(2, peer)?;
        for (index, line) in metrics.iter().take(bus::LATEST_SLOTS).enumerate() {
            self.row(4 + index as u8, line)?;
        }
        Ok(())
    }

    fn row(&mut self, row: u8, text: &str) -> Result<()> {
        self.display.write_line(row, text)?;
        self.display.flush_page(row)
    }

    pub fn clear(&mut self) -> Result<()> {
        self.display.clear()
    }

    /// Set one framebuffer pixel; ignored outside the 128x64 panel.
    pub fn pixel(&mut self, x: i32, y: i32, on: bool) -> Result<()> {
        if x < 0 || y < 0 || x >= 128 || y >= 64 {
            return Ok(());
        }
        self.display.set_pixel(x as u16, y as u16, on)
    }

    /// Send the complete framebuffer (used by the QR view).
    pub fn flush(&mut self) -> Result<()> {
        self.display.flush()
    }
}

#[derive(Default)]
struct ViewState {
    zigbee_ready: bool,
    ble_ready: bool,
    wifi_ready: bool,
    time_synced: bool,
    peer: Option<(u16, bool)>,
    latest: [Option<String>; bus::LATEST_SLOTS],
}

impl ViewState {
    fn apply(&mut self, snapshot: UiSnapshot) {
        self.zigbee_ready = snapshot.zigbee_ready;
        self.wifi_ready = snapshot.wifi_ready;
        self.ble_ready = snapshot.ble_ready;
        self.time_synced = snapshot.time_synced;
        self.peer = snapshot.peer;
        self.latest = snapshot.latest.map(|entry| {
            entry.map(|(property, value)| {
                format!(
                    "{} {}{}",
                    property.label,
                    render_value(&value),
                    property.display_unit
                )
            })
        });
    }

    /// Pure status-page text. `Ui` only applies it to the panel.
    fn lines(&self) -> (Links, String, [String; bus::LATEST_SLOTS]) {
        let links = Links {
            wifi: self.wifi_ready,
            ble: self.ble_ready,
            zigbee: self.zigbee_ready,
        };
        let line1 = match self.peer {
            Some((address, true)) => format!("PEER {address:#06X} UP"),
            Some((address, false)) => format!("PEER {address:#06X} DOWN"),
            None if self.zigbee_ready => "ZB READY NO DEV".to_string(),
            None => "ZB OFFLINE".to_string(),
        };
        let metrics = std::array::from_fn(|index| self.latest[index].clone().unwrap_or_default());
        (links, line1, metrics)
    }
}

/// Short rendering for the status page (5x7 font: ASCII, no unit glyph).
fn render_value(value: &Value) -> String {
    match value {
        Value::Bool(on) => if *on { "ON" } else { "OFF" }.to_string(),
        Value::Number(value) => format!("{value:.2}"),
        Value::Text(text) => (*text).to_string(),
    }
}

/// Before SNTP completes there is no wall clock, so show uptime, not fake
/// time. `boot_uptime_ms` comes from the composition root.
fn uptime_clock(boot_uptime_ms: u64, started: Instant) -> String {
    let uptime_ms = boot_uptime_ms.saturating_add(started.elapsed().as_millis());
    let total_seconds = uptime_ms / 1000;
    format!(
        "{:02}:{:02}",
        total_seconds / 3600,
        (total_seconds % 3600) / 60
    )
}

/// Local time (UTC+8) from Unix epoch seconds, formatted as HH:MM.
fn wall_clock(epoch_seconds: u64) -> String {
    const CST_OFFSET_SECONDS: u64 = 8 * 3600;
    let local = epoch_seconds + CST_OFFSET_SECONDS;
    format!("{:02}:{:02}", (local / 3600) % 24, (local % 3600) / 60)
}

fn current_wall_clock() -> Option<String> {
    let seconds = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .ok()?
        .as_secs();
    Some(wall_clock(seconds))
}

/// Sole screen writer, on its own low-priority executor thread.
#[embassy_executor::task]
pub async fn ui_task(mut ui: Ui, boot_uptime_ms: u64, provisioning: Option<String>) {
    lower_own_priority();
    let started = Instant::now();
    let mut state = ViewState::default();
    let mut ticker = Ticker::every(Duration::from_secs(1));
    let mut qr_drawn = false;
    let mut qr_failed = false;
    let mut status_key: Option<(bool, bool, bool)> = None;

    loop {
        let snapshot = bus::ui_snapshot();
        let want_qr = snapshot.provisioning_active && provisioning.is_some();
        if want_qr {
            if !qr_drawn
                && !qr_failed
                && let Some(payload) = provisioning.as_deref()
            {
                match draw_qr(&mut ui, payload) {
                    Ok(()) => {
                        info!("Provisioning QR shown: {payload}");
                        qr_drawn = true;
                    }
                    Err(err) => {
                        warn!("Provisioning QR: {err:#}");
                        qr_failed = true;
                    }
                }
            }
        } else {
            if qr_drawn {
                if let Err(err) = ui.clear() {
                    warn!("OLED clear: {err:#}");
                }
                qr_drawn = false;
            }
            state.apply(snapshot);
            let (links, line1, line2) = state.lines();
            let clock = if state.time_synced {
                current_wall_clock().unwrap_or_else(|| uptime_clock(boot_uptime_ms, started))
            } else {
                uptime_clock(boot_uptime_ms, started)
            };
            let key = (links.wifi, links.ble, state.time_synced);
            if status_key != Some(key) {
                status_key = Some(key);
                info!(
                    "Status page: wifi={} ble={} zigbee={} time_synced={} clock={clock}",
                    links.wifi, links.ble, links.zigbee, state.time_synced
                );
            }
            if let Err(err) = ui.draw(links, &clock, &line1, &line2) {
                warn!("OLED: {err:#}");
            }
        }
        ticker.next().await;
    }
}

/// Render a version-3-class QR (one-module quiet zone) centred on the panel.
fn draw_qr(ui: &mut Ui, payload: &str) -> Result<()> {
    let code = QrCode::encode_text(payload, QrCodeEcc::Low)?;
    let modules = code.size();
    let (scale, origin_x, origin_y) = crate::gateway::provisioning::qr_layout(modules)
        .ok_or_else(|| anyhow::anyhow!("QR is too large for the 128x64 panel"))?;
    info!(
        "Provisioning QR: {modules} modules, scale {scale}, {}x{} px at ({origin_x},{origin_y})",
        modules * scale,
        modules * scale
    );
    ui.clear()?;
    for y in 0..modules {
        for x in 0..modules {
            if !code.get_module(x, y) {
                continue;
            }
            for dy in 0..scale {
                for dx in 0..scale {
                    ui.pixel(origin_x + x * scale + dx, origin_y + y * scale + dy, true)?;
                }
            }
        }
    }
    ui.flush()
}

fn lower_own_priority() {
    use esp_idf_svc::sys;
    // SAFETY: both calls run on the UI thread itself; the task handle stays
    // valid for the duration of the call and is not retained afterwards.
    unsafe {
        let handle = sys::xTaskGetCurrentTaskHandle();
        sys::vTaskPrioritySet(handle, 1);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn icon_formats_as_two_private_use_chars() {
        let text = format!("{} UP", Icon::WIFI);
        let chars: Vec<u32> = text.chars().map(|c| c as u32).collect();
        assert_eq!(
            chars,
            vec![0xE080, 0xE081, b' ' as u32, 'U' as u32, 'P' as u32]
        );
        assert_eq!(Icon::SIG.half_right() as u32, 0xE08F);
    }

    #[test]
    fn values_render_for_the_status_page() {
        assert_eq!(render_value(&Value::Bool(true)), "ON");
        assert_eq!(render_value(&Value::Number(25.5)), "25.50");
        assert_eq!(render_value(&Value::Text("BOOT")), "BOOT");
    }

    #[test]
    fn view_state_maps_peer_and_latest_value() {
        let mut state = ViewState::default();
        state.apply(UiSnapshot {
            zigbee_ready: true,
            wifi_ready: true,
            ble_ready: true,
            time_synced: true,
            peer: Some((0x1234, true)),
            latest: [
                Some((crate::gateway::model::TEMPERATURE, Value::Number(25.5))),
                Some((crate::gateway::model::HUMIDITY, Value::Number(48.0))),
                None,
                None,
            ],
            provisioning_active: false,
        });
        let (links, line1, line2) = state.lines();
        assert!(links.wifi);
        assert!(links.ble);
        assert!(links.zigbee);
        assert_eq!(line1, "PEER 0X1234 UP");
        assert_eq!(line2[0], "TEMP 25.50 C");
        assert_eq!(line2[1], "RH 48.00 %RH");
        assert_eq!(line2[2], "");
    }

    #[test]
    fn wall_clock_uses_utc_plus_eight() {
        assert_eq!(wall_clock(0), "08:00");
        assert_eq!(wall_clock(16 * 3600 + 5 * 60), "00:05");
        assert_eq!(wall_clock(1_765_000_000), "13:46");
    }
}
