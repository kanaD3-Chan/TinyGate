//! Persistent BLE terminal binding in the default NVS partition.
//!
//! Only one terminal binding is stored because the C6 runs one central link
//! while the phone occupies the second NimBLE connection slot. A versioned
//! compact blob keeps writes tiny and preserves forward compatibility.
use crate::gateway::ble_scan::TerminalRole;
use anyhow::{Result, bail, ensure};
use esp_idf_svc::nvs::{EspDefaultNvs, EspDefaultNvsPartition};
use log::{info, warn};

const NAMESPACE: &str = "tg_ble";
const KEY: &str = "binding";
const VERSION: u8 = 1;
const HEADER_BYTES: usize = 10;
const MAX_NAME_BYTES: usize = 32;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct BleBinding {
    pub name: String,
    /// NimBLE little-endian address bytes (same layout as `tg_ble_connect`).
    pub address: [u8; 6],
    pub address_type: u8,
    pub role: TerminalRole,
}

impl BleBinding {
    fn encode(&self) -> Result<Vec<u8>> {
        let name = self.name.as_bytes();
        ensure!(
            name.len() <= MAX_NAME_BYTES && self.address_type <= 3,
            "invalid BLE binding record"
        );
        let mut bytes = Vec::with_capacity(HEADER_BYTES + name.len());
        bytes.push(VERSION);
        bytes.push(match self.role {
            TerminalRole::Sensor => 0,
            TerminalRole::Controller => 1,
        });
        bytes.push(self.address_type);
        bytes.push(name.len() as u8);
        bytes.extend_from_slice(&self.address);
        bytes.extend_from_slice(name);
        Ok(bytes)
    }

    fn decode(bytes: &[u8]) -> Result<Self> {
        ensure!(
            bytes.len() >= HEADER_BYTES && bytes.len() <= HEADER_BYTES + MAX_NAME_BYTES,
            "invalid BLE binding length"
        );
        ensure!(bytes[0] == VERSION, "unsupported BLE binding version");
        let role = match bytes[1] {
            0 => TerminalRole::Sensor,
            1 => TerminalRole::Controller,
            _ => bail!("invalid BLE binding role"),
        };
        let address_type = bytes[2];
        ensure!(address_type <= 3, "invalid BLE binding address type");
        let name_len = usize::from(bytes[3]);
        ensure!(
            name_len > 0
                && name_len <= MAX_NAME_BYTES
                && bytes.len() == HEADER_BYTES + name_len,
            "invalid BLE binding name length"
        );
        let mut address = [0u8; 6];
        address.copy_from_slice(&bytes[4..10]);
        let name = std::str::from_utf8(&bytes[HEADER_BYTES..])?.to_owned();
        Ok(Self {
            name,
            address,
            address_type,
            role,
        })
    }
}

pub struct BleStore {
    nvs: Option<EspDefaultNvs>,
}

impl BleStore {
    pub fn open(partition: Option<EspDefaultNvsPartition>) -> Self {
        let nvs = partition.and_then(|partition| {
            match EspDefaultNvs::new(partition, NAMESPACE, true) {
                Ok(nvs) => Some(nvs),
                Err(err) => {
                    warn!("BLE binding NVS unavailable: {err:#}");
                    None
                }
            }
        });
        Self { nvs }
    }

    pub fn load(&self) -> Option<BleBinding> {
        let nvs = self.nvs.as_ref()?;
        let len = nvs.blob_len(KEY).ok()??;
        if len > HEADER_BYTES + MAX_NAME_BYTES {
            warn!("BLE binding record too large: {len}");
            return None;
        }
        let mut bytes = vec![0u8; len];
        let value = nvs.get_blob(KEY, &mut bytes).ok()??;
        match BleBinding::decode(value) {
            Ok(binding) => {
                info!(
                    "Loaded BLE binding: {} {} ({:?})",
                    binding.name, binding.address_type, binding.role
                );
                Some(binding)
            }
            Err(err) => {
                warn!("BLE binding record invalid: {err:#}");
                None
            }
        }
    }

    pub fn save(&self, binding: &BleBinding) -> bool {
        let Some(nvs) = self.nvs.as_ref() else {
            return false;
        };
        let result = binding.encode().and_then(|bytes| {
            write_blob(nvs, KEY, &bytes)?;
            Ok(())
        });
        match result {
            Ok(()) => {
                info!(
                    "Saved BLE binding: {} {} ({:?})",
                    binding.name, binding.address_type, binding.role
                );
                true
            }
            Err(err) => {
                warn!("BLE binding save failed: {err:#}");
                false
            }
        }
    }
}

// Same-key update writes a new NVS blob version before retiring the old one.
#[cfg(target_os = "espidf")]
fn write_blob(nvs: &EspDefaultNvs, key: &str, bytes: &[u8]) -> Result<()> {
    use esp_idf_svc::handle::RawHandle;
    use esp_idf_svc::sys::{self, EspError};

    let key = std::ffi::CString::new(key)?;
    // SAFETY: handle, key and byte slice remain valid through both calls.
    unsafe {
        EspError::convert(sys::nvs_set_blob(
            nvs.handle(),
            key.as_ptr(),
            bytes.as_ptr().cast(),
            bytes.len(),
        ))?;
        EspError::convert(sys::nvs_commit(nvs.handle()))?;
    }
    Ok(())
}

#[cfg(not(target_os = "espidf"))]
fn write_blob(nvs: &EspDefaultNvs, key: &str, bytes: &[u8]) -> Result<()> {
    nvs.set_blob(key, bytes)?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn binding_round_trip_and_validation() {
        let binding = BleBinding {
            name: "TinyGate-LED-3ee4".to_string(),
            address: [0xe6, 0x3e, 0x72, 0x75, 0xdc, 0x3c],
            address_type: 0,
            role: TerminalRole::Controller,
        };
        let bytes = binding.encode().unwrap();
        assert_eq!(BleBinding::decode(&bytes).unwrap(), binding);
        assert!(BleBinding::decode(&[0; HEADER_BYTES]).is_err());
        assert!(BleBinding::decode(&bytes[..bytes.len() - 1]).is_err());
    }
}
