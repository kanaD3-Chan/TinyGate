//! Product mainline: services assembled around the event bus.
//!
//! C components own hardware I/O. Rust accesses hardware through the
//! `drivers/` facades. Identity and command storage use the shared ESP-IDF
//! NVS service for persistent business data.
//!
//! Each service owns one C driver (single-task serialization contract),
//! runs as an `embassy_executor` task, and publishes typed observations on
//! the shared [`bus`]. The UI task is the only screen writer.
pub mod ble_scan;
pub mod bus;
pub mod command;
pub mod identity;
pub mod local_service;
pub mod management;
pub mod mdns;
pub mod model;
pub mod provisioning;
pub mod provisioning_service;
pub mod settings;
pub mod uplink;
pub mod wifi_keepalive;
pub mod zigbee;
