//! Minimal MQTT 3.1.1 packet codec: QoS 1 publish/subscribe + LWT + ping.
//! Kept transport-free so the same code runs on the target and host tests.
use std::fmt;
use std::io;

pub const MAX_PACKET_BYTES: usize = 8192 + 16;
const MAX_REMAINING_LEN_BYTES: usize = 4;

#[derive(Debug)]
pub enum MqttError {
    Encode(&'static str),
    Decode(&'static str),
    Io(io::Error),
    Protocol(&'static str),
    Timeout,
    Closed,
    Rejected(u8),
    QueueFull,
}

impl fmt::Display for MqttError {
    fn fmt(&self, out: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Encode(message) => write!(out, "encode MQTT packet: {message}"),
            Self::Decode(message) => write!(out, "decode MQTT packet: {message}"),
            Self::Io(error) => write!(out, "MQTT transport: {error}"),
            Self::Protocol(message) => write!(out, "MQTT protocol: {message}"),
            Self::Timeout => out.write_str("MQTT operation timed out"),
            Self::Closed => out.write_str("MQTT connection closed"),
            Self::Rejected(code) => write!(out, "MQTT CONNACK rejected (code {code})"),
            Self::QueueFull => out.write_str("MQTT inbound queue full"),
        }
    }
}

impl std::error::Error for MqttError {}

impl From<io::Error> for MqttError {
    fn from(error: io::Error) -> Self {
        Self::Io(error)
    }
}

#[derive(Clone, Copy, Debug)]
pub struct Will<'a> {
    pub topic: &'a str,
    pub payload: &'a [u8],
    pub qos: u8,
    pub retain: bool,
}

#[derive(Clone, Copy, Debug)]
pub struct ConnectConfig<'a> {
    pub client_id: &'a str,
    pub keep_alive_secs: u16,
    pub username: Option<&'a str>,
    pub password: Option<&'a str>,
    pub will: Option<Will<'a>>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Packet {
    ConnAck {
        return_code: u8,
    },
    Publish {
        topic: String,
        payload: Vec<u8>,
        qos: u8,
        retain: bool,
        packet_id: Option<u16>,
    },
    PubAck {
        packet_id: u16,
    },
    SubAck {
        packet_id: u16,
        granted: Vec<u8>,
    },
    PingResp,
    Other(u8),
}

fn remaining_length(mut length: usize, out: &mut Vec<u8>) {
    loop {
        let mut digit = (length % 128) as u8;
        length /= 128;
        if length > 0 {
            digit |= 0x80;
        }
        out.push(digit);
        if length == 0 {
            break;
        }
    }
}

fn push_u16(out: &mut Vec<u8>, value: u16) {
    out.extend_from_slice(&value.to_be_bytes());
}

fn push_str(out: &mut Vec<u8>, value: &str) -> Result<(), MqttError> {
    let length = u16::try_from(value.len()).map_err(|_| MqttError::Encode("string too long"))?;
    push_u16(out, length);
    out.extend_from_slice(value.as_bytes());
    Ok(())
}

fn push_bytes(out: &mut Vec<u8>, value: &[u8]) -> Result<(), MqttError> {
    let length = u16::try_from(value.len()).map_err(|_| MqttError::Encode("binary too long"))?;
    push_u16(out, length);
    out.extend_from_slice(value);
    Ok(())
}

pub fn encode_connect(config: &ConnectConfig<'_>) -> Result<Vec<u8>, MqttError> {
    let mut flags = 0x02u8; // Clean Session
    if let Some(will) = config.will {
        flags |= 0x04;
        flags |= (will.qos & 0x03) << 3;
        if will.retain {
            flags |= 0x20;
        }
    }
    if config.username.is_some() {
        flags |= 0x80;
    }
    if config.password.is_some() {
        if config.username.is_none() {
            return Err(MqttError::Encode("password requires username"));
        }
        flags |= 0x40;
    }
    let mut body = Vec::with_capacity(128);
    push_str(&mut body, "MQTT")?;
    body.push(4); // MQTT 3.1.1
    body.push(flags);
    push_u16(&mut body, config.keep_alive_secs);
    push_str(&mut body, config.client_id)?;
    if let Some(will) = config.will {
        push_str(&mut body, will.topic)?;
        push_bytes(&mut body, will.payload)?;
    }
    if let Some(username) = config.username {
        push_str(&mut body, username)?;
    }
    if let Some(password) = config.password {
        push_str(&mut body, password)?;
    }
    let mut packet = Vec::with_capacity(body.len() + 5);
    packet.push(0x10);
    remaining_length(body.len(), &mut packet);
    packet.extend_from_slice(&body);
    Ok(packet)
}

pub fn encode_publish(
    topic: &str,
    payload: &[u8],
    qos: u8,
    retain: bool,
    packet_id: Option<u16>,
) -> Result<Vec<u8>, MqttError> {
    if qos > 2 {
        return Err(MqttError::Encode("invalid QoS"));
    }
    if payload.len() > MAX_PACKET_BYTES {
        return Err(MqttError::Encode("payload too large"));
    }
    if qos > 0 && packet_id.is_none() {
        return Err(MqttError::Encode("QoS publish requires packet id"));
    }
    let mut body = Vec::with_capacity(topic.len() + payload.len() + 8);
    push_str(&mut body, topic)?;
    if let Some(id) = packet_id
        && qos > 0
    {
        push_u16(&mut body, id);
    }
    body.extend_from_slice(payload);
    let mut packet = Vec::with_capacity(body.len() + 5);
    packet.push(0x30 | ((qos & 0x03) << 1) | u8::from(retain));
    remaining_length(body.len(), &mut packet);
    packet.extend_from_slice(&body);
    Ok(packet)
}

pub fn encode_subscribe(packet_id: u16, filter: &str, qos: u8) -> Result<Vec<u8>, MqttError> {
    if qos > 2 {
        return Err(MqttError::Encode("invalid subscription QoS"));
    }
    let mut body = Vec::with_capacity(filter.len() + 8);
    push_u16(&mut body, packet_id);
    push_str(&mut body, filter)?;
    body.push(qos);
    let mut packet = Vec::with_capacity(body.len() + 5);
    packet.push(0x82);
    remaining_length(body.len(), &mut packet);
    packet.extend_from_slice(&body);
    Ok(packet)
}

pub fn encode_puback(packet_id: u16) -> [u8; 4] {
    let bytes = packet_id.to_be_bytes();
    [0x40, 0x02, bytes[0], bytes[1]]
}

pub fn encode_pingreq() -> [u8; 2] {
    [0xC0, 0x00]
}

pub fn encode_disconnect() -> [u8; 2] {
    [0xE0, 0x00]
}

fn read_str<'a>(body: &'a [u8], offset: &mut usize) -> Result<&'a str, MqttError> {
    if body.len().saturating_sub(*offset) < 2 {
        return Err(MqttError::Decode("truncated string length"));
    }
    let length = usize::from(u16::from_be_bytes([body[*offset], body[*offset + 1]]));
    *offset += 2;
    let end = offset
        .checked_add(length)
        .ok_or(MqttError::Decode("length overflow"))?;
    let slice = body
        .get(*offset..end)
        .ok_or(MqttError::Decode("truncated string"))?;
    let text = std::str::from_utf8(slice).map_err(|_| MqttError::Decode("invalid UTF-8"))?;
    *offset = end;
    Ok(text)
}

fn read_u16(body: &[u8], offset: &mut usize) -> Result<u16, MqttError> {
    let bytes = body
        .get(*offset..*offset + 2)
        .ok_or(MqttError::Decode("truncated u16"))?;
    *offset += 2;
    Ok(u16::from_be_bytes([bytes[0], bytes[1]]))
}

/// Decode a complete packet body (remaining length already stripped).
pub fn decode_packet(header: u8, body: &[u8]) -> Result<Packet, MqttError> {
    let packet_type = header >> 4;
    let flags = header & 0x0F;
    match packet_type {
        2 => {
            if body.len() != 2 {
                return Err(MqttError::Decode("invalid CONNACK length"));
            }
            Ok(Packet::ConnAck {
                return_code: body[1],
            })
        }
        3 => {
            let qos = (flags >> 1) & 0x03;
            if qos == 3 {
                return Err(MqttError::Decode("invalid PUBLISH QoS"));
            }
            let mut offset = 0usize;
            let topic = read_str(body, &mut offset)?.to_string();
            if topic.is_empty() {
                return Err(MqttError::Decode("empty PUBLISH topic"));
            }
            let packet_id = if qos > 0 {
                Some(read_u16(body, &mut offset)?)
            } else {
                None
            };
            let payload = body[offset..].to_vec();
            Ok(Packet::Publish {
                topic,
                payload,
                qos,
                retain: flags & 0x01 != 0,
                packet_id,
            })
        }
        4 => {
            if body.len() != 2 {
                return Err(MqttError::Decode("invalid PUBACK length"));
            }
            Ok(Packet::PubAck {
                packet_id: u16::from_be_bytes([body[0], body[1]]),
            })
        }
        9 => {
            if body.len() < 2 {
                return Err(MqttError::Decode("invalid SUBACK length"));
            }
            let packet_id = u16::from_be_bytes([body[0], body[1]]);
            Ok(Packet::SubAck {
                packet_id,
                granted: body[2..].to_vec(),
            })
        }
        13 => {
            if !body.is_empty() {
                return Err(MqttError::Decode("invalid PINGRESP length"));
            }
            Ok(Packet::PingResp)
        }
        other => Ok(Packet::Other(other)),
    }
}

/// Incremental reader for MQTT frames on a byte stream.
pub struct FrameDecoder {
    buffer: Vec<u8>,
    max_packet: usize,
}

impl FrameDecoder {
    pub fn new(max_packet: usize) -> Self {
        Self {
            buffer: Vec::with_capacity(512),
            max_packet,
        }
    }

    pub fn push(&mut self, bytes: &[u8]) -> Result<(), MqttError> {
        if self.buffer.len().saturating_add(bytes.len()) > self.max_packet * 2 {
            return Err(MqttError::Decode("frame buffer overflow"));
        }
        self.buffer.extend_from_slice(bytes);
        Ok(())
    }

    pub fn next_packet(&mut self) -> Result<Option<Packet>, MqttError> {
        if self.buffer.len() < 2 {
            return Ok(None);
        }
        let header = self.buffer[0];
        let mut length = 0usize;
        let mut multiplier = 1usize;
        let mut index = 1usize;
        loop {
            if index >= self.buffer.len() {
                return Ok(None);
            }
            let digit = self.buffer[index];
            index += 1;
            length = length
                .checked_add(usize::from(digit & 0x7F).saturating_mul(multiplier))
                .ok_or(MqttError::Decode("remaining length overflow"))?;
            if digit & 0x80 == 0 {
                break;
            }
            multiplier = multiplier
                .checked_mul(128)
                .ok_or(MqttError::Decode("remaining length overflow"))?;
            if index > MAX_REMAINING_LEN_BYTES {
                return Err(MqttError::Decode("malformed remaining length"));
            }
        }
        if length > self.max_packet {
            return Err(MqttError::Decode("packet exceeds limit"));
        }
        let total = index
            .checked_add(length)
            .ok_or(MqttError::Decode("packet length overflow"))?;
        if self.buffer.len() < total {
            return Ok(None);
        }
        let packet = decode_packet(header, &self.buffer[index..total])?;
        self.buffer.drain(..total);
        Ok(Some(packet))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn connect_encodes_lwt_and_credentials() {
        let will_payload = br#"{"online":false}"#;
        let config = ConnectConfig {
            client_id: "tinygate-dev",
            keep_alive_secs: 30,
            username: Some("gw"),
            password: Some("secret"),
            will: Some(Will {
                topic: "tinygate/v1/gateways/tinygate-dev/status",
                payload: will_payload,
                qos: 1,
                retain: true,
            }),
        };
        let packet = encode_connect(&config).unwrap();
        assert_eq!(packet[0], 0x10);
        assert_eq!(&packet[packet.len() - 12..], b"\x00\x02gw\x00\x06secret");
        // [0]=header, [1]=remaining length, [2..8]="MQTT", [8]=level, [9]=flags
        assert_eq!(packet[8], 4);
        assert_eq!(packet[9], 0x02 | 0x04 | 0x08 | 0x20 | 0x80 | 0x40);
    }

    #[test]
    fn publish_and_decode_round_trip_with_two_byte_length() {
        let payload = vec![b'x'; 300];
        let packet = encode_publish("tinygate/v1/a/events", &payload, 1, false, Some(7)).unwrap();
        let mut decoder = FrameDecoder::new(4096);
        decoder.push(&packet).unwrap();
        match decoder.next_packet().unwrap() {
            Some(Packet::Publish {
                topic,
                payload: got,
                qos,
                retain,
                packet_id,
            }) => {
                assert_eq!(topic, "tinygate/v1/a/events");
                assert_eq!(got, payload);
                assert_eq!(qos, 1);
                assert!(!retain);
                assert_eq!(packet_id, Some(7));
            }
            other => panic!("unexpected packet: {other:?}"),
        }
    }

    #[test]
    fn decoder_handles_partial_frames_and_control_packets() {
        let mut decoder = FrameDecoder::new(256);
        let suback = [0x90, 0x03, 0x00, 0x05, 0x01];
        decoder.push(&suback[..2]).unwrap();
        assert!(decoder.next_packet().unwrap().is_none());
        decoder.push(&suback[2..]).unwrap();
        assert_eq!(
            decoder.next_packet().unwrap(),
            Some(Packet::SubAck {
                packet_id: 5,
                granted: vec![1]
            })
        );
        assert_eq!(
            decode_packet(0x20, &[0, 5]).unwrap(),
            Packet::ConnAck { return_code: 5 }
        );
        assert!(matches!(
            decode_packet(0x30, &[0, 50, b'x']),
            Err(MqttError::Decode(_))
        ));
    }

    #[test]
    fn encoding_rejects_missing_packet_id_for_qos1() {
        assert!(matches!(
            encode_publish("t", b"p", 1, false, None),
            Err(MqttError::Encode(_))
        ));
        assert!(encode_subscribe(3, "tinygate/v1/gateways/tinygate-dev/commands", 1).is_ok());
    }
}
