//! Minimal DNS-SD/mDNS responder for `_tinygate._tcp.local`.
//!
//! The gateway advertises one management service:
//!   PTR `_tinygate._tcp.local` -> `<instance>._tinygate._tcp.local`
//!   SRV -> `<hostname>.local:<port>`
//!   TXT -> `gw=<gateway_id>` `proto=1` `path=/api/v1` `fw=<version>`
//!   A   -> station IPv4 address
//!
//! Records are built without name compression to keep the responder tiny and
//! deterministic; queries with compressed names are still parsed. The packet
//! builder is pure so it can be exercised by the host test harness.
use crate::gateway::management::{self, FIRMWARE_VERSION};
use log::{debug, info, warn};
use std::net::{Ipv4Addr, SocketAddr, UdpSocket};
use std::time::{Duration, Instant};

pub const SERVICE_TYPE: &str = "_tinygate._tcp.local";
pub const SERVICE_META: &str = "_services._dns-sd._udp.local";
const MULTICAST_ADDR: Ipv4Addr = Ipv4Addr::new(224, 0, 0, 251);
const MDNS_PORT: u16 = 5353;
const TTL_SECONDS: u32 = 120;
const ANNOUNCE_INTERVAL: Duration = Duration::from_secs(30);

const TYPE_A: u16 = 1;
const TYPE_PTR: u16 = 12;
const TYPE_TXT: u16 = 16;
const TYPE_SRV: u16 = 33;
const TYPE_ANY: u16 = 255;
const CLASS_IN: u16 = 1;
const CLASS_FLUSH: u16 = 0x8001;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct MdnsAdvert {
    pub instance_name: String,
    pub hostname: String,
    pub port: u16,
    pub txt: Vec<(String, String)>,
}

impl MdnsAdvert {
    pub fn from_state() -> Option<Self> {
        management::with_state(|state| {
            let info = state.info();
            Self {
                instance_name: info.instance_name.clone(),
                hostname: info.hostname.clone(),
                port: info.port,
                txt: vec![
                    ("gw".to_string(), info.gateway_id.clone()),
                    ("proto".to_string(), "1".to_string()),
                    ("path".to_string(), "/api/v1".to_string()),
                    ("fw".to_string(), FIRMWARE_VERSION.to_string()),
                ],
            }
        })
    }

    fn service_fqdn(&self) -> String {
        format!("{}._tinygate._tcp.local", self.instance_name)
    }

    fn host_fqdn(&self) -> String {
        format!("{}.local", self.hostname)
    }
}

/// Parse a DNS question list and build an answer packet when one of the
/// advertised names is queried. Returns `None` for responses, malformed
/// packets, or queries that do not concern this gateway.
pub fn build_response(query: &[u8], advert: &MdnsAdvert, ip: [u8; 4]) -> Option<Vec<u8>> {
    if query.len() < 12 {
        return None;
    }
    let flags = u16::from_be_bytes([query[2], query[3]]);
    if flags & 0x8000 != 0 {
        return None;
    }
    let qdcount = u16::from_be_bytes([query[4], query[5]]);
    if qdcount == 0 {
        return None;
    }

    let service = normalize(SERVICE_TYPE);
    let instance = normalize(&advert.service_fqdn());
    let host = normalize(&advert.host_fqdn());
    let meta = normalize(SERVICE_META);

    let mut want_ptr = false;
    let mut want_srv = false;
    let mut want_txt = false;
    let mut want_a = false;
    let mut want_meta = false;

    let mut offset = 12usize;
    for _ in 0..qdcount {
        let (name, next) = read_name(query, offset)?;
        offset = next;
        if offset + 4 > query.len() {
            return None;
        }
        let qtype = u16::from_be_bytes([query[offset], query[offset + 1]]);
        offset += 4;
        let name = normalize(&name);
        let any = qtype == TYPE_ANY;
        if name == service {
            if any || qtype == TYPE_PTR {
                want_ptr = true;
                want_srv = true;
                want_txt = true;
                want_a = true;
            }
        } else if name == instance {
            if any || qtype == TYPE_SRV {
                want_srv = true;
                want_a = true;
            }
            if any || qtype == TYPE_TXT {
                want_txt = true;
            }
        } else if name == host && (any || qtype == TYPE_A) {
            want_a = true;
        } else if name == meta && (any || qtype == TYPE_PTR) {
            want_meta = true;
        }
    }

    if !(want_ptr || want_srv || want_txt || want_a || want_meta) {
        return None;
    }

    let mut answers: Vec<Vec<u8>> = Vec::new();
    if want_ptr {
        answers.push(record_ptr(SERVICE_TYPE, &advert.service_fqdn()));
    }
    if want_meta {
        answers.push(record_ptr(SERVICE_META, SERVICE_TYPE));
    }
    if want_srv {
        answers.push(record_srv(
            &advert.service_fqdn(),
            advert.port,
            &advert.host_fqdn(),
        ));
    }
    if want_txt {
        answers.push(record_txt(&advert.service_fqdn(), &advert.txt));
    }
    if want_a {
        answers.push(record_a(&advert.host_fqdn(), ip));
    }
    Some(envelope(&query[..2], &answers))
}

/// Unsolicited announcement carrying the complete service record set.
pub fn build_announcement(advert: &MdnsAdvert, ip: [u8; 4]) -> Vec<u8> {
    let answers = vec![
        record_ptr(SERVICE_TYPE, &advert.service_fqdn()),
        record_srv(&advert.service_fqdn(), advert.port, &advert.host_fqdn()),
        record_txt(&advert.service_fqdn(), &advert.txt),
        record_a(&advert.host_fqdn(), ip),
    ];
    envelope(&[0, 0], &answers)
}

fn envelope(id: &[u8], answers: &[Vec<u8>]) -> Vec<u8> {
    let mut out = Vec::with_capacity(512);
    out.extend_from_slice(id);
    out.extend_from_slice(&[0x84, 0x00]); // response + authoritative
    out.extend_from_slice(&0u16.to_be_bytes()); // questions
    out.extend_from_slice(&(answers.len() as u16).to_be_bytes());
    out.extend_from_slice(&0u16.to_be_bytes()); // authority
    out.extend_from_slice(&0u16.to_be_bytes()); // additional
    for answer in answers {
        out.extend_from_slice(answer);
    }
    out
}

fn record_ptr(name: &str, target: &str) -> Vec<u8> {
    let mut rdata = Vec::new();
    write_name(&mut rdata, target);
    record(name, TYPE_PTR, CLASS_IN, &rdata)
}

fn record_srv(name: &str, port: u16, target: &str) -> Vec<u8> {
    let mut rdata = Vec::with_capacity(64);
    rdata.extend_from_slice(&0u16.to_be_bytes()); // priority
    rdata.extend_from_slice(&0u16.to_be_bytes()); // weight
    rdata.extend_from_slice(&port.to_be_bytes());
    write_name(&mut rdata, target);
    record(name, TYPE_SRV, CLASS_FLUSH, &rdata)
}

fn record_txt(name: &str, entries: &[(String, String)]) -> Vec<u8> {
    let mut rdata = Vec::new();
    for (key, value) in entries {
        let entry = format!("{key}={value}");
        let bytes = entry.as_bytes();
        let len = bytes.len().min(255);
        rdata.push(len as u8);
        rdata.extend_from_slice(&bytes[..len]);
    }
    if rdata.is_empty() {
        rdata.push(0);
    }
    record(name, TYPE_TXT, CLASS_FLUSH, &rdata)
}

fn record_a(name: &str, ip: [u8; 4]) -> Vec<u8> {
    record(name, TYPE_A, CLASS_FLUSH, &ip)
}

fn record(name: &str, rr_type: u16, class: u16, rdata: &[u8]) -> Vec<u8> {
    let mut out = Vec::with_capacity(name.len() + 12 + rdata.len());
    write_name(&mut out, name);
    out.extend_from_slice(&rr_type.to_be_bytes());
    out.extend_from_slice(&class.to_be_bytes());
    out.extend_from_slice(&TTL_SECONDS.to_be_bytes());
    out.extend_from_slice(&(rdata.len() as u16).to_be_bytes());
    out.extend_from_slice(rdata);
    out
}

fn write_name(out: &mut Vec<u8>, name: &str) {
    for label in name.trim_end_matches('.').split('.') {
        if label.is_empty() {
            continue;
        }
        let bytes = label.as_bytes();
        let len = bytes.len().min(63);
        out.push(len as u8);
        out.extend_from_slice(&bytes[..len]);
    }
    out.push(0);
}

fn read_name(packet: &[u8], start: usize) -> Option<(String, usize)> {
    let mut labels = Vec::new();
    let mut offset = start;
    let mut consumed_end = None;
    let mut jumps = 0u8;
    loop {
        if offset >= packet.len() {
            return None;
        }
        let len = packet[offset];
        if len == 0 {
            let end = consumed_end.unwrap_or(offset + 1);
            return Some((labels.join("."), end));
        }
        if len & 0xc0 == 0xc0 {
            if offset + 1 >= packet.len() {
                return None;
            }
            let pointer = (((len & 0x3f) as usize) << 8) | packet[offset + 1] as usize;
            if consumed_end.is_none() {
                consumed_end = Some(offset + 2);
            }
            jumps += 1;
            if jumps > 8 || pointer >= packet.len() {
                return None;
            }
            offset = pointer;
            continue;
        }
        if len & 0xc0 != 0 {
            return None;
        }
        let len = len as usize;
        let next = offset + 1 + len;
        if next > packet.len() {
            return None;
        }
        labels.push(String::from_utf8_lossy(&packet[offset + 1..next]).into_owned());
        offset = next;
    }
}

fn normalize(name: &str) -> String {
    name.trim_end_matches('.').to_ascii_lowercase()
}

fn open_multicast_socket(local_ip: [u8; 4]) -> Option<UdpSocket> {
    let socket = match UdpSocket::bind((Ipv4Addr::UNSPECIFIED, MDNS_PORT)) {
        Ok(socket) => socket,
        Err(err) => {
            warn!("mDNS bind :{MDNS_PORT} failed: {err}");
            return None;
        }
    };
    if let Err(err) = socket.join_multicast_v4(&MULTICAST_ADDR, &Ipv4Addr::from(local_ip)) {
        warn!("mDNS join multicast failed: {err}");
        return None;
    }
    let _ = socket.set_multicast_ttl_v4(255);
    let _ = socket.set_multicast_loop_v4(false);
    let _ = socket.set_read_timeout(Some(Duration::from_millis(500)));
    Some(socket)
}

/// Blocking mDNS responder loop; runs on a dedicated thread once Wi-Fi has an
/// IPv4 address and re-joins multicast whenever the station IP returns/changes.
pub fn run_responder() {
    let mut socket: Option<UdpSocket> = None;
    let mut active_ip: Option<[u8; 4]> = None;
    let mut buffer = [0u8; 1500];
    let mut last_announce: Option<Instant> = None;
    loop {
        let current_ip = management::ip();
        let Some(ip) = current_ip else {
            socket = None;
            active_ip = None;
            last_announce = None;
            std::thread::sleep(Duration::from_millis(500));
            continue;
        };

        if active_ip != Some(ip) || socket.is_none() {
            // Drop any old :5353 socket first, then re-bind and re-join 224.0.0.251.
            drop(socket.take());
            socket = open_multicast_socket(ip);
            if socket.is_none() {
                std::thread::sleep(Duration::from_secs(1));
                continue;
            }
            active_ip = Some(ip);
            last_announce = None;
            info!(
                "mDNS responder ready: {} as {}.local on :{MDNS_PORT}",
                SERVICE_TYPE,
                MdnsAdvert::from_state()
                    .map(|advert| advert.hostname)
                    .unwrap_or_else(|| "tinygate".to_string())
            );
        }

        let Some(sock) = socket.as_ref() else {
            continue;
        };

        let now = Instant::now();
        let should_announce =
            last_announce.is_none_or(|last| now.duration_since(last) >= ANNOUNCE_INTERVAL);
        if should_announce && let Some(advert) = MdnsAdvert::from_state() {
            let packet = build_announcement(&advert, ip);
            let _ = sock.send_to(&packet, SocketAddr::from((MULTICAST_ADDR, MDNS_PORT)));
            last_announce = Some(now);
        }

        let (len, source) = match sock.recv_from(&mut buffer) {
            Ok(value) => value,
            Err(err)
                if err.kind() == std::io::ErrorKind::WouldBlock
                    || err.kind() == std::io::ErrorKind::TimedOut =>
            {
                continue;
            }
            Err(err) => {
                warn!("mDNS recv failed: {err}");
                socket = None;
                active_ip = None;
                continue;
            }
        };
        debug!("mDNS query {len} bytes from {source}");
        let Some(advert) = MdnsAdvert::from_state() else {
            continue;
        };
        let Some(live_ip) = management::ip() else {
            continue;
        };
        if let Some(response) = build_response(&buffer[..len], &advert, live_ip) {
            let target = if source.port() == MDNS_PORT {
                SocketAddr::from((MULTICAST_ADDR, MDNS_PORT))
            } else {
                source
            };
            if let Err(err) = sock.send_to(&response, target) {
                warn!("mDNS reply to {target} failed: {err}");
            } else {
                debug!("mDNS replied {} bytes to {target}", response.len());
            }
        } else {
            debug!("mDNS query ignored (no matching question)");
        }
    }
}
