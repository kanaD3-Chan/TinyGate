//! Chip-level services: no board wiring, no protocol stack.
pub(crate) mod clock;
pub mod system;

pub(crate) use clock::{ClockSync, unix_millis, unix_seconds};
pub use system::{SystemInfo, system_info};
