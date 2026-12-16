//! Cloud uplink: translates bus observations into TinyGate MQTT v1 messages.
//!
//! The embassy service task calls [`record_event`] for every bus observation;
//! a dedicated std thread owns the MQTT/TLS connection, heartbeats, command
//! journal results and inbound commands. Buffers and queues are bounded so a
//! stalled network never blocks the Zigbee service or UI.
pub mod client;
pub mod mqtt;
pub mod translate;

use crate::drivers::sys;
use crate::gateway::command;
use crate::gateway::management::{self, FIRMWARE_VERSION, GatewayInfo};
use crate::gateway::model::GatewayEvent;
use crate::gateway::uplink::client::{IncomingMessage, MqttClient, PlainTcp, Transport};
use crate::gateway::uplink::mqtt::{ConnectConfig, MqttError, Will};
use crate::gateway::uplink::translate::{CommandDecision, EventIdentity};
use log::{debug, info, warn};
use std::collections::VecDeque;
use std::sync::atomic::{AtomicU32, Ordering};
use std::sync::{Mutex, MutexGuard};
use std::time::{Duration, Instant};

const EVENT_QUEUE_CAPACITY: usize = 16;
const STATUS_INTERVAL: Duration = Duration::from_secs(15);
const PING_INTERVAL: Duration = Duration::from_secs(10);
const IDLE_POLL: Duration = Duration::from_millis(30);
const RECONNECT_DELAY: Duration = Duration::from_secs(3);
const MAX_RECONNECT_DELAY: Duration = Duration::from_secs(30);
const STABLE_SESSION_THRESHOLD: Duration = Duration::from_secs(10);
const CONNECT_TIMEOUT: Duration = Duration::from_secs(6);
const TOPIC_ROOT: &str = "tinygate/v1/gateways";

// Build-time overrides let one firmware tree target a local broker for
// integration tests without changing the production defaults.
const DEFAULT_BROKER_HOST: &str = "39.107.159.76";
const DEFAULT_BROKER_PORT: &str = "8883";
const DEFAULT_MQTT_USER: &str = "tinygate-dev";
const DEFAULT_MQTT_PASS: &str = "";

fn env_or(name_value: Option<&'static str>, default: &'static str) -> &'static str {
    name_value.unwrap_or(default)
}

struct BrokerConfig {
    host: &'static str,
    port: u16,
    tls: bool,
    username: &'static str,
    password: &'static str,
}

fn broker_config() -> BrokerConfig {
    let host = env_or(option_env!("TG_MQTT_HOST"), DEFAULT_BROKER_HOST);
    let port_text = env_or(option_env!("TG_MQTT_PORT"), DEFAULT_BROKER_PORT);
    let port = port_text.parse::<u16>().unwrap_or(8883);
    let tls = !matches!(option_env!("TG_MQTT_TLS"), Some("0"));
    BrokerConfig {
        host,
        port,
        tls,
        username: env_or(option_env!("TG_MQTT_USER"), DEFAULT_MQTT_USER),
        password: env_or(option_env!("TG_MQTT_PASS"), DEFAULT_MQTT_PASS),
    }
}

struct Outbox {
    events: VecDeque<Vec<u8>>,
    dropped: u32,
}

static OUTBOX: Mutex<Outbox> = Mutex::new(Outbox {
    events: VecDeque::new(),
    dropped: 0,
});
static IDENTITY: Mutex<Option<EventIdentity>> = Mutex::new(None);
static SEQUENCE: AtomicU32 = AtomicU32::new(1);

fn lock<T>(mutex: &Mutex<T>) -> MutexGuard<'_, T> {
    mutex.lock().unwrap_or_else(|poison| poison.into_inner())
}

/// Capture the boot identity before the service task starts draining events.
pub fn init(info: &GatewayInfo) {
    *lock(&IDENTITY) = Some(EventIdentity {
        gateway_id: info.gateway_id.clone(),
        boot_id: info.boot_id.clone(),
        boot_counter: info.boot_counter,
    });
}

/// Translate one bus observation and enqueue the JSON for the uplink thread.
pub fn record_event(event: GatewayEvent) {
    if matches!(event, GatewayEvent::RadioZigbee { .. }) {
        return;
    }
    let identity = match lock(&IDENTITY).clone() {
        Some(identity) => identity,
        None => {
            warn!("uplink: event before identity init");
            return;
        }
    };
    let occurred_at_ms = sys::unix_millis();
    let uptime_ms = sys::system_info().map(|info| info.uptime_ms).unwrap_or(0);
    let seq = u64::from(SEQUENCE.fetch_add(1, Ordering::Relaxed));
    let Some(json) = translate::translate_event(&identity, seq, occurred_at_ms, uptime_ms, event)
    else {
        debug!("uplink: skipped event that cannot be represented as JSON");
        return;
    };
    let Ok(bytes) = serde_json::to_vec(&json) else {
        warn!("uplink: event serialization failed");
        return;
    };
    let mut outbox = lock(&OUTBOX);
    if outbox.events.len() >= EVENT_QUEUE_CAPACITY {
        outbox.events.pop_front();
        outbox.dropped = outbox.dropped.wrapping_add(1);
        if outbox.dropped == 1 || outbox.dropped.is_multiple_of(16) {
            warn!(
                "uplink outbox full; dropped oldest event (total dropped {})",
                outbox.dropped
            );
        }
    }
    outbox.events.push_back(bytes);
}

fn pop_event() -> Option<Vec<u8>> {
    lock(&OUTBOX).events.pop_front()
}

fn topic(gateway_id: &str, suffix: &str) -> String {
    format!("{TOPIC_ROOT}/{gateway_id}/{suffix}")
}

enum BrokerTransport {
    Plain(PlainTcp),
    #[cfg(target_os = "espidf")]
    Tls(tls_transport::TlsTransport),
}

impl Transport for BrokerTransport {
    fn read(&mut self, buf: &mut [u8]) -> std::io::Result<usize> {
        match self {
            Self::Plain(transport) => transport.read(buf),
            #[cfg(target_os = "espidf")]
            Self::Tls(transport) => transport.read(buf),
        }
    }

    fn write_all(&mut self, data: &[u8]) -> std::io::Result<()> {
        match self {
            Self::Plain(transport) => transport.write_all(data),
            #[cfg(target_os = "espidf")]
            Self::Tls(transport) => transport.write_all(data),
        }
    }
}

fn connect_transport(config: &BrokerConfig) -> Result<BrokerTransport, String> {
    if config.tls {
        #[cfg(target_os = "espidf")]
        {
            tls_transport::TlsTransport::connect(config.host, config.port).map(BrokerTransport::Tls)
        }
        #[cfg(not(target_os = "espidf"))]
        {
            Err("TLS transport is only available on the ESP-IDF target".to_string())
        }
    } else {
        PlainTcp::connect(config.host, config.port, CONNECT_TIMEOUT)
            .map(BrokerTransport::Plain)
            .map_err(|error| format!("TCP connect: {error}"))
    }
}

/// Uplink thread entry point. Reconnects forever in bounded intervals.
pub fn run_uplink() {
    let config = broker_config();
    info!(
        "MQTT uplink task started ({}://{}:{})",
        if config.tls { "mqtts" } else { "mqtt" },
        config.host,
        config.port
    );
    let mut connection_seq: u64 = 0;
    let mut retry_delay = RECONNECT_DELAY;
    loop {
        if management::ip().is_none() {
            retry_delay = RECONNECT_DELAY;
            std::thread::sleep(Duration::from_secs(1));
            continue;
        }
        let Some(info) = management::info_snapshot() else {
            std::thread::sleep(Duration::from_secs(1));
            continue;
        };
        connection_seq = connection_seq.wrapping_add(1);
        let identity = EventIdentity {
            gateway_id: info.gateway_id.clone(),
            boot_id: info.boot_id.clone(),
            boot_counter: info.boot_counter,
        };
        let started = Instant::now();
        match run_session(&config, &identity, connection_seq) {
            Ok(()) => {
                retry_delay = RECONNECT_DELAY;
            }
            Err(error) => {
                warn!("MQTT uplink session ended: {error}");
                if started.elapsed() >= STABLE_SESSION_THRESHOLD {
                    retry_delay = RECONNECT_DELAY;
                } else {
                    retry_delay = (retry_delay * 2).min(MAX_RECONNECT_DELAY);
                }
            }
        }
        std::thread::sleep(retry_delay);
    }
}

fn run_session(
    config: &BrokerConfig,
    identity: &EventIdentity,
    connection_seq: u64,
) -> Result<(), MqttError> {
    let transport = connect_transport(config).map_err(|error| {
        warn!("MQTT connect transport failed: {error}");
        MqttError::Protocol("transport connect failed")
    })?;
    let connection_id = format!("conn_{}_{}", identity.boot_counter, connection_seq);
    let client_id = format!("tinygate-{}-{}", identity.gateway_id, identity.boot_counter);
    let status_topic = topic(&identity.gateway_id, "status");
    let events_topic = topic(&identity.gateway_id, "events");
    let commands_topic = topic(&identity.gateway_id, "commands");
    let results_topic = topic(&identity.gateway_id, "command_results");

    let offline = translate::status_json(
        identity,
        &connection_id,
        connection_seq,
        false,
        None,
        FIRMWARE_VERSION,
    );
    let offline_bytes =
        serde_json::to_vec(&offline).map_err(|_| MqttError::Encode("offline status encoding"))?;
    let username = (!config.username.is_empty()).then_some(config.username);
    let password = (!config.password.is_empty()).then_some(config.password);
    let connect_config = ConnectConfig {
        client_id: &client_id,
        keep_alive_secs: 30,
        username,
        password,
        will: Some(Will {
            topic: &status_topic,
            payload: &offline_bytes,
            qos: 1,
            retain: true,
        }),
    };
    let mut client = MqttClient::connect(transport, &connect_config)?;

    let online = translate::status_json(
        identity,
        &connection_id,
        connection_seq,
        true,
        sys::unix_millis(),
        FIRMWARE_VERSION,
    );
    publish_json(&mut client, &status_topic, &online, true)?;
    client.subscribe(&commands_topic, 1)?;
    info!(
        "MQTT connected: gateway={} connection={} subscribed={}",
        identity.gateway_id, connection_id, commands_topic
    );

    let mut last_status = Instant::now();
    let mut last_ping = Instant::now();
    loop {
        if crate::gateway::management::ip().is_none() {
            return Err(MqttError::Closed);
        }
        publish_pending_results(&mut client, identity, &results_topic)?;

        for _ in 0..4 {
            let Some(payload) = pop_event() else {
                break;
            };
            client.publish(&events_topic, &payload, 1, false)?;
        }

        for _ in 0..4 {
            match client.poll(Duration::from_millis(0))? {
                Some(message) => handle_incoming(
                    &mut client,
                    identity,
                    &commands_topic,
                    &results_topic,
                    message,
                )?,
                None => break,
            }
        }

        if last_status.elapsed() >= STATUS_INTERVAL {
            let online = translate::status_json(
                identity,
                &connection_id,
                connection_seq,
                true,
                sys::unix_millis(),
                FIRMWARE_VERSION,
            );
            publish_json(&mut client, &status_topic, &online, true)?;
            last_status = Instant::now();
        }

        if last_ping.elapsed() >= PING_INTERVAL {
            client.ping()?;
            last_ping = Instant::now();
        }

        if let Some(message) = client.poll(IDLE_POLL)? {
            handle_incoming(
                &mut client,
                identity,
                &commands_topic,
                &results_topic,
                message,
            )?;
        }
    }
}

fn publish_json<T: Transport>(
    client: &mut MqttClient<T>,
    topic: &str,
    value: &serde_json::Value,
    retain: bool,
) -> Result<(), MqttError> {
    let bytes = serde_json::to_vec(value).map_err(|_| MqttError::Encode("JSON encoding"))?;
    client.publish(topic, &bytes, 1, retain)
}

fn publish_pending_results<T: Transport>(
    client: &mut MqttClient<T>,
    identity: &EventIdentity,
    results_topic: &str,
) -> Result<(), MqttError> {
    for result in command::pending_results() {
        let value = translate::command_result_json(&identity.gateway_id, &result);
        publish_json(client, results_topic, &value, false)?;
        if let Err(error) = command::acknowledge(&result) {
            warn!("MQTT result delivered but journal acknowledge failed (will retry): {error:#}");
        }
    }
    Ok(())
}

fn handle_incoming<T: Transport>(
    client: &mut MqttClient<T>,
    identity: &EventIdentity,
    commands_topic: &str,
    results_topic: &str,
    message: IncomingMessage,
) -> Result<(), MqttError> {
    if message.topic != commands_topic {
        debug!("MQTT ignored message on {}", message.topic);
        return Ok(());
    }
    let now_ms = sys::unix_millis();
    match translate::parse_gateway_command(&message.payload, &identity.gateway_id, now_ms) {
        Ok(CommandDecision::Submit(command)) => {
            let command_id = command.command_id.clone();
            let device_id = command.device.to_string();
            let endpoint = command.endpoint.to_string();
            if let Err(error) = command::submit(command) {
                let (status, code, text) = match error {
                    command::SubmitError::Invalid => {
                        ("failed", "INVALID_ARGUMENT", "invalid command")
                    }
                    command::SubmitError::Conflict => {
                        ("failed", "IDEMPOTENCY_CONFLICT", "command id conflict")
                    }
                    command::SubmitError::Full => {
                        ("failed", "UNAVAILABLE", "command journal is full")
                    }
                    command::SubmitError::StorageUnavailable => {
                        ("failed", "UNAVAILABLE", "command storage unavailable")
                    }
                };
                let value = translate::rejection_result_json(
                    &identity.gateway_id,
                    &command_id,
                    &device_id,
                    &endpoint,
                    status,
                    code,
                    text,
                    1,
                );
                publish_json(client, results_topic, &value, false)?;
                warn!("MQTT command {command_id} rejected: {code}");
            } else {
                info!("MQTT command {command_id} queued for {device_id} endpoint {endpoint}");
            }
        }
        Ok(CommandDecision::Reject {
            command_id,
            device_id,
            endpoint,
            status,
            code,
            message,
        }) => {
            let value = translate::rejection_result_json(
                &identity.gateway_id,
                &command_id,
                &device_id,
                &endpoint,
                status,
                code,
                message,
                1,
            );
            publish_json(client, results_topic, &value, false)?;
            warn!("MQTT command {command_id} rejected: {code}");
        }
        Err(reason) => warn!("MQTT command ignored: {reason}"),
    }
    Ok(())
}

#[cfg(target_os = "espidf")]
mod tls_transport {
    use super::client::Transport;
    use esp_idf_svc::sys::{ESP_TLS_ERR_SSL_WANT_READ, ESP_TLS_ERR_SSL_WANT_WRITE, EWOULDBLOCK};
    use esp_idf_svc::tls::{Config, EspTls, InternalSocket, X509};
    use std::io;
    use std::time::{Duration, Instant};

    const SERVER_CA_PEM: &[u8] = concat!(include_str!("server_ca.pem"), "\0").as_bytes();

    pub struct TlsTransport {
        tls: EspTls<InternalSocket>,
    }

    fn is_want(code: i32) -> bool {
        // Non-blocking esp-tls reports an in-progress handshake either as
        // WANT_READ/WANT_WRITE or as EWOULDBLOCK from its async state machine.
        code == ESP_TLS_ERR_SSL_WANT_READ
            || code == ESP_TLS_ERR_SSL_WANT_WRITE
            || code == EWOULDBLOCK as i32
    }

    fn tls_error(operation: &'static str, error: esp_idf_svc::sys::EspError) -> io::Error {
        io::Error::other(format!("{operation}: {error:?}"))
    }

    impl TlsTransport {
        pub fn connect(host: &str, port: u16) -> Result<Self, String> {
            let mut tls = EspTls::new().map_err(|error| format!("TLS init: {error:?}"))?;
            let config = Config {
                ca_cert: Some(X509::pem_until_nul(SERVER_CA_PEM)),
                non_block: true,
                timeout_ms: 4000,
                use_crt_bundle_attach: false,
                ..Config::new()
            };
            let deadline = Instant::now() + Duration::from_secs(12);
            loop {
                if crate::gateway::management::ip().is_none() {
                    return Err("Wi-Fi uplink lost during TLS handshake".to_string());
                }
                match tls.connect(host, port, &config) {
                    Ok(_) => return Ok(Self { tls }),
                    Err(error) if is_want(error.code()) => {
                        if Instant::now() >= deadline {
                            return Err("TLS handshake timed out".to_string());
                        }
                        std::thread::sleep(Duration::from_millis(20));
                    }
                    Err(error) => return Err(format!("TLS connect: {error:?}")),
                }
            }
        }
    }

    impl Transport for TlsTransport {
        fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
            match self.tls.read(buf) {
                Ok(read) => Ok(read),
                Err(error) if is_want(error.code()) => {
                    Err(io::Error::from(io::ErrorKind::WouldBlock))
                }
                Err(error) => Err(tls_error("TLS read", error)),
            }
        }

        fn write_all(&mut self, data: &[u8]) -> io::Result<()> {
            let mut remaining = data;
            let deadline = Instant::now() + Duration::from_secs(5);
            while !remaining.is_empty() {
                match self.tls.write(remaining) {
                    Ok(0) => {
                        return Err(io::Error::new(io::ErrorKind::WriteZero, "TLS write zero"));
                    }
                    Ok(written) => remaining = &remaining[written..],
                    Err(error) if is_want(error.code()) => {
                        if Instant::now() >= deadline {
                            return Err(io::Error::new(
                                io::ErrorKind::TimedOut,
                                "TLS write timeout",
                            ));
                        }
                        std::thread::sleep(Duration::from_millis(5));
                    }
                    Err(error) => return Err(tls_error("TLS write", error)),
                }
            }
            Ok(())
        }
    }
}
