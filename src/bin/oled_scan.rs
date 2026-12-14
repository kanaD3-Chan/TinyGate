//! Hardware diagnostic: probe both documented OLED pin pairs and every 7-bit
//! address, then show a test screen on the first display that answers.
//!
//! Wiring references:
//! - `docs/oled-driver.md`: Board3 = SDA/SCL GPIO4/5, legacy sheet = 20/19
//! - `materials/pinout-and-usage.md`: this SuperMini sheet = SCL19 / SDA20

use esp_idf_svc::hal::delay::FreeRtos;
use esp_idf_svc::sys::esp_err_t;
use log::{info, warn};

#[repr(C)]
struct TgDisplayConfig {
    sda_gpio: i32,
    scl_gpio: i32,
    clock_hz: u32,
    address: u8,
}

unsafe extern "C" {
    fn tg_display_init_with_config(config: *const TgDisplayConfig) -> esp_err_t;
    fn tg_display_get_address(address: *mut u8) -> esp_err_t;
    fn tg_display_show_status(
        title: *const core::ffi::c_char,
        line1: *const core::ffi::c_char,
        line2: *const core::ffi::c_char,
    ) -> esp_err_t;
    fn tg_display_deinit() -> esp_err_t;
}

fn probe(sda: i32, scl: i32, address: u8) -> Result<u8, esp_err_t> {
    let config = TgDisplayConfig {
        sda_gpio: sda,
        scl_gpio: scl,
        clock_hz: 100_000,
        address,
    };
    let err = unsafe { tg_display_init_with_config(&config) };
    if err != 0 {
        unsafe { tg_display_deinit() };
        return Err(err);
    }
    let mut found = 0u8;
    let err = unsafe { tg_display_get_address(&mut found) };
    if err != 0 {
        unsafe { tg_display_deinit() };
        return Err(err);
    }
    Ok(found)
}

fn main() {
    esp_idf_svc::sys::link_patches();
    esp_idf_svc::log::EspLogger::initialize_default();

    let pairs = [(20, 19, "legacy/this sheet"), (4, 5, "Board3")];

    for (sda, scl, name) in pairs {
        match probe(sda, scl, 0) {
            Ok(addr) => {
                info!("OLED ACK on {name}: SDA={sda} SCL={scl} addr=0x{addr:02X}");
                let (line1, line2): (&core::ffi::CStr, &core::ffi::CStr) = if sda == 20 {
                    (c"SDA20 SCL19 LEGACY", c"BOARD: SUPERMINI")
                } else {
                    (c"SDA4 SCL5 BOARD3", c"BOARD: CARRIER")
                };
                unsafe {
                    tg_display_show_status(
                        c"TINYGATE OLED OK".as_ptr(),
                        line1.as_ptr(),
                        line2.as_ptr(),
                    );
                }
                loop {
                    FreeRtos::delay_ms(1000);
                }
            }
            Err(err) => warn!("No OLED on {name} SDA={sda} SCL={scl}: err={err}"),
        }
    }

    // Nothing at 0x3C/0x3D: sweep every 7-bit address on both pairs.
    for (sda, scl, name) in pairs {
        for address in 0x08u8..=0x77 {
            if let Ok(found) = probe(sda, scl, address) {
                info!("I2C ACK on {name}: SDA={sda} SCL={scl} addr=0x{found:02X}");
            }
        }
    }

    info!("scan done: no I2C device answered on either pin pair");
    loop {
        FreeRtos::delay_ms(1000);
    }
}
