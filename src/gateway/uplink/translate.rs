//! Pure translation between gateway observations and TinyGate MQTT v1 JSON.
//!
//! No I/O lives here: the bus event vocabulary is mapped to the server
//! contract (`contracts/mqtt.md`), and inbound commands are validated before
//! they reach the command journal.
use crate::gateway::command::{Failure, Outcome, ResultEvent, SetPower};
use crate::gateway::model::{GatewayEvent, Value};
use serde::Deserialize;
use serde_json::{Value as Json, json};

/// Stable gateway identity captured once at boot.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct EventIdentity {
    pub gateway_id: String,
    pub boot_id: String,
    pub boot_counter: u32,
}

impl EventIdentity {
    pub fn event_id(&self, seq: u64) -> String {
        format!("{}:{}:{}", self.gateway_id, self.boot_id, seq)
    }
}

fn value_json(value: Value) -> Option<Json> {
    match value {
        Value::Bool(on) => Some(Json::Bool(on)),
        Value::Number(number) => serde_json::Number::from_f64(f64::from(number)).map(Json::Number),
        Value::Text(text) => Some(Json::String(text.to_string())),
    }
}

/// Translate one bus observation. `None` means the event is gateway-local
/// (radio status) or carries a non-finite number that JSON cannot express.
pub fn translate_event(
    identity: &EventIdentity,
    seq: u64,
    occurred_at_ms: Option<u64>,
    uptime_ms: u64,
    event: GatewayEvent,
) -> Option<Json> {
    let (device, event_type, data) = match event {
        GatewayEvent::RadioZigbee { .. } => return None,
        GatewayEvent::PeerPresence { device, online, .. } => {
            (device, "device_presence", json!({ "online": online }))
        }
        GatewayEvent::Property {
            device,
            endpoint,
            property,
            value,
        } => (
            device,
            "property_reported",
            json!({
                "endpoint": endpoint.to_string(),
                "property": property.name(),
                "value": value_json(value)?,
            }),
        ),
    };
    Some(json!({
        "schema_version": 1,
        "event_id": identity.event_id(seq),
        "gateway_id": identity.gateway_id,
        "device_id": device.to_string(),
        "boot_id": identity.boot_id,
        "boot_counter": identity.boot_counter,
        "seq": seq,
        "type": event_type,
        "occurred_at_ms": occurred_at_ms,
        "uptime_ms": uptime_ms,
        "replayed": false,
        "data": data,
    }))
}

/// `status` payload used for both online heartbeats and the retained LWT.
pub fn status_json(
    identity: &EventIdentity,
    connection_id: &str,
    connection_seq: u64,
    online: bool,
    reported_at_ms: Option<u64>,
    firmware_version: &str,
) -> Json {
    json!({
        "schema_version": 1,
        "gateway_id": identity.gateway_id,
        "boot_id": identity.boot_id,
        "boot_counter": identity.boot_counter,
        "connection_id": connection_id,
        "connection_seq": connection_seq,
        "online": online,
        "reported_at_ms": reported_at_ms,
        "firmware_version": firmware_version,
    })
}

fn failure_code(failure: Failure) -> (&'static str, &'static str) {
    match failure {
        Failure::ClockUnsynced => ("CLOCK_UNSYNCED", "网关时间未同步"),
        Failure::DeviceOffline => ("DEVICE_OFFLINE", "设备离线"),
        Failure::UnsupportedAction => ("UNSUPPORTED_ACTION", "设备不支持该动作"),
        Failure::DeviceTimeout => ("DEVICE_TIMEOUT", "设备未响应"),
        Failure::ExecutionUncertain => ("EXECUTION_UNCERTAIN", "执行结果不确定"),
        Failure::Rejected => ("INVALID_ARGUMENT", "命令被拒绝"),
    }
}

/// Accepted is result_seq 1 and every terminal outcome is 2, so a replayed
/// result keeps the same sequence without an unbounded per-command table.
pub fn command_result_seq(outcome: Outcome) -> u64 {
    if outcome == Outcome::Accepted { 1 } else { 2 }
}

pub fn command_result_json(gateway_id: &str, result: &ResultEvent) -> Json {
    let outcome = result.outcome;
    let (status, reported_state, error) = match outcome {
        Outcome::Accepted => ("accepted", Json::Null, Json::Null),
        Outcome::Succeeded => (
            "succeeded",
            json!({ "power": result.command.on }),
            Json::Null,
        ),
        Outcome::Expired => (
            "expired",
            Json::Null,
            json!({ "code": "COMMAND_EXPIRED", "message": "有效期内未确认执行结果" }),
        ),
        Outcome::Failed(failure) => {
            let (code, message) = failure_code(failure);
            (
                "failed",
                Json::Null,
                json!({ "code": code, "message": message }),
            )
        }
    };
    json!({
        "schema_version": 1,
        "gateway_id": gateway_id,
        "command_id": result.command.command_id,
        "device_id": result.command.device.to_string(),
        "endpoint": result.command.endpoint.to_string(),
        "result_seq": command_result_seq(outcome),
        "status": status,
        "reported_state": reported_state,
        "error": error,
    })
}

/// Result for a command rejected before it entered the journal.
#[allow(clippy::too_many_arguments)]
pub fn rejection_result_json(
    gateway_id: &str,
    command_id: &str,
    device_id: &str,
    endpoint: &str,
    status: &str,
    code: &str,
    message: &str,
    result_seq: u64,
) -> Json {
    json!({
        "schema_version": 1,
        "gateway_id": gateway_id,
        "command_id": command_id,
        "device_id": device_id,
        "endpoint": endpoint,
        "result_seq": result_seq,
        "status": status,
        "reported_state": Json::Null,
        "error": { "code": code, "message": message },
    })
}

#[derive(Deserialize)]
struct RawCommand {
    schema_version: u32,
    command_id: String,
    gateway_id: String,
    device_id: String,
    endpoint: String,
    action: String,
    params: RawPower,
    #[allow(dead_code)]
    issued_at_ms: u64,
    expires_at_ms: u64,
}

#[derive(Deserialize)]
struct RawPower {
    power: bool,
}

/// Outcome of validating an inbound `GatewayCommand`.
pub enum CommandDecision {
    Submit(SetPower),
    Reject {
        command_id: String,
        device_id: String,
        endpoint: String,
        status: &'static str,
        code: &'static str,
        message: &'static str,
    },
}

/// Validate a `GatewayCommand`. A malformed envelope without a usable
/// command_id returns `Err` (ignored); a concrete command that cannot run
/// returns `Reject` so the server receives a terminal `failed`/`expired`.
pub fn parse_gateway_command(
    payload: &[u8],
    gateway_id: &str,
    now_ms: Option<u64>,
) -> Result<CommandDecision, &'static str> {
    let raw: RawCommand = serde_json::from_slice(payload).map_err(|_| "invalid command JSON")?;
    if raw.schema_version != 1 {
        return Err("unsupported command schema_version");
    }
    if raw.command_id.is_empty() || raw.command_id.len() > 128 {
        return Err("invalid command_id");
    }
    if raw.gateway_id != gateway_id {
        return Err("gateway_id mismatch");
    }
    let reject = |status, code, message| CommandDecision::Reject {
        command_id: raw.command_id.clone(),
        device_id: raw.device_id.clone(),
        endpoint: raw.endpoint.clone(),
        status,
        code,
        message,
    };
    if raw.action != "set_power" {
        return Ok(reject(
            "failed",
            "UNSUPPORTED_ACTION",
            "only set_power is supported",
        ));
    }
    let device = match raw.device_id.parse() {
        Ok(device) => device,
        Err(_) => return Ok(reject("failed", "INVALID_ARGUMENT", "invalid device_id")),
    };
    let endpoint = match raw.endpoint.parse::<u8>() {
        Ok(endpoint) if (1..=240).contains(&endpoint) => endpoint,
        _ => return Ok(reject("failed", "INVALID_ARGUMENT", "invalid endpoint")),
    };
    let Some(now) = now_ms else {
        return Ok(reject("failed", "CLOCK_UNSYNCED", "网关时间未同步"));
    };
    if raw.expires_at_ms <= now {
        return Ok(reject(
            "expired",
            "COMMAND_EXPIRED",
            "命令在到达网关前已过期",
        ));
    }
    Ok(CommandDecision::Submit(SetPower {
        command_id: raw.command_id,
        device,
        endpoint,
        on: raw.params.power,
        expires_at_ms: Some(raw.expires_at_ms),
    }))
}
