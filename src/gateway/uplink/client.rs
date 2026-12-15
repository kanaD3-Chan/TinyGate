//! Blocking-with-poll MQTT 3.1.1 client session over a byte transport.
//!
//! The uplink thread uses this on the target (TLS or plain TCP) and host tests
//! drive it against a mock broker over loopback TCP.
use super::mqtt::{
    ConnectConfig, FrameDecoder, MAX_PACKET_BYTES, MqttError, Packet, encode_connect,
    encode_disconnect, encode_pingreq, encode_puback, encode_publish, encode_subscribe,
};
use std::collections::VecDeque;
use std::io::{self, Read, Write};
use std::net::{TcpStream, ToSocketAddrs};
use std::time::{Duration, Instant};

const INBOX_CAPACITY: usize = 8;
const CONNECT_TIMEOUT: Duration = Duration::from_secs(8);
const PUBLISH_TIMEOUT: Duration = Duration::from_secs(5);
const PING_TIMEOUT: Duration = Duration::from_secs(5);

pub trait Transport {
    /// Return `Ok(0)` on EOF; `WouldBlock`/`TimedOut` when no bytes are ready.
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize>;
    fn write_all(&mut self, data: &[u8]) -> io::Result<()>;
}

/// Plain TCP transport (local broker / tests). Reads time out after 20 ms.
pub struct PlainTcp {
    stream: TcpStream,
}

impl PlainTcp {
    pub fn connect(host: &str, port: u16, timeout: Duration) -> io::Result<Self> {
        let address = (host, port)
            .to_socket_addrs()?
            .next()
            .ok_or_else(|| io::Error::new(io::ErrorKind::NotFound, "broker address not found"))?;
        let stream = TcpStream::connect_timeout(&address, timeout)?;
        stream.set_nodelay(true)?;
        // ESP-IDF std does not honor SO_RCVTIMEO for blocking lwIP sockets;
        // non-blocking I/O plus the poll loop keeps heartbeats responsive.
        stream.set_nonblocking(true)?;
        Ok(Self { stream })
    }
}

impl Transport for PlainTcp {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        self.stream.read(buf)
    }

    fn write_all(&mut self, data: &[u8]) -> io::Result<()> {
        let mut remaining = data;
        let deadline = Instant::now() + PUBLISH_TIMEOUT;
        while !remaining.is_empty() {
            match self.stream.write(remaining) {
                Ok(0) => {
                    return Err(io::Error::new(io::ErrorKind::WriteZero, "TCP write zero"));
                }
                Ok(written) => remaining = &remaining[written..],
                Err(error)
                    if matches!(
                        error.kind(),
                        io::ErrorKind::WouldBlock | io::ErrorKind::Interrupted
                    ) =>
                {
                    if Instant::now() >= deadline {
                        return Err(io::Error::new(io::ErrorKind::TimedOut, "TCP write timeout"));
                    }
                    std::thread::sleep(Duration::from_millis(5));
                }
                Err(error) => return Err(error),
            }
        }
        Ok(())
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct IncomingMessage {
    pub topic: String,
    pub payload: Vec<u8>,
}

pub struct MqttClient<T: Transport> {
    transport: T,
    decoder: FrameDecoder,
    next_packet_id: u16,
    inbox: VecDeque<IncomingMessage>,
}

impl<T: Transport> MqttClient<T> {
    pub fn connect(transport: T, config: &ConnectConfig<'_>) -> Result<Self, MqttError> {
        let mut client = Self {
            transport,
            decoder: FrameDecoder::new(MAX_PACKET_BYTES),
            next_packet_id: 1,
            inbox: VecDeque::with_capacity(INBOX_CAPACITY),
        };
        client.transport.write_all(&encode_connect(config)?)?;
        let deadline = Instant::now() + CONNECT_TIMEOUT;
        loop {
            match client.read_packet(deadline)? {
                Some(Packet::ConnAck { return_code }) => {
                    if return_code == 0 {
                        return Ok(client);
                    }
                    return Err(MqttError::Rejected(return_code));
                }
                Some(packet) => client.accept_packet(packet)?,
                None => return Err(MqttError::Timeout),
            }
        }
    }

    pub fn subscribe(&mut self, filter: &str, qos: u8) -> Result<(), MqttError> {
        let packet_id = self.take_packet_id();
        let packet = encode_subscribe(packet_id, filter, qos)?;
        self.transport.write_all(&packet)?;
        let deadline = Instant::now() + PUBLISH_TIMEOUT;
        loop {
            match self.read_packet(deadline)? {
                Some(Packet::SubAck {
                    packet_id: id,
                    granted,
                }) if id == packet_id => {
                    if granted.first().copied().unwrap_or(0x80) == 0x80 {
                        return Err(MqttError::Protocol("subscription rejected"));
                    }
                    return Ok(());
                }
                Some(packet) => self.accept_packet(packet)?,
                None => return Err(MqttError::Timeout),
            }
        }
    }

    pub fn publish(
        &mut self,
        topic: &str,
        payload: &[u8],
        qos: u8,
        retain: bool,
    ) -> Result<(), MqttError> {
        let packet_id = (qos > 0).then(|| self.take_packet_id());
        let packet = encode_publish(topic, payload, qos, retain, packet_id)?;
        self.transport.write_all(&packet)?;
        let Some(expected) = packet_id else {
            return Ok(());
        };
        let deadline = Instant::now() + PUBLISH_TIMEOUT;
        loop {
            match self.read_packet(deadline)? {
                Some(Packet::PubAck { packet_id: id }) if id == expected => return Ok(()),
                Some(packet) => self.accept_packet(packet)?,
                None => return Err(MqttError::Timeout),
            }
        }
    }

    pub fn ping(&mut self) -> Result<(), MqttError> {
        self.transport.write_all(&encode_pingreq())?;
        let deadline = Instant::now() + PING_TIMEOUT;
        loop {
            match self.read_packet(deadline)? {
                Some(Packet::PingResp) => return Ok(()),
                Some(packet) => self.accept_packet(packet)?,
                None => return Err(MqttError::Timeout),
            }
        }
    }

    /// Drain one already-buffered message, or wait up to `wait` for one.
    pub fn poll(&mut self, wait: Duration) -> Result<Option<IncomingMessage>, MqttError> {
        if let Some(message) = self.inbox.pop_front() {
            return Ok(Some(message));
        }
        let deadline = Instant::now() + wait;
        loop {
            match self.read_packet(deadline)? {
                Some(packet) => {
                    self.accept_packet(packet)?;
                    if let Some(message) = self.inbox.pop_front() {
                        return Ok(Some(message));
                    }
                    if Instant::now() >= deadline {
                        return Ok(None);
                    }
                }
                None => return Ok(None),
            }
        }
    }

    pub fn disconnect(&mut self) {
        let _ = self.transport.write_all(&encode_disconnect());
    }

    fn take_packet_id(&mut self) -> u16 {
        let id = self.next_packet_id;
        self.next_packet_id = self.next_packet_id.wrapping_add(1).max(1);
        id
    }

    fn read_packet(&mut self, deadline: Instant) -> Result<Option<Packet>, MqttError> {
        loop {
            if let Some(packet) = self.decoder.next_packet()? {
                return Ok(Some(packet));
            }
            let mut buffer = [0u8; 512];
            match self.transport.read(&mut buffer) {
                Ok(0) => return Err(MqttError::Closed),
                Ok(read) => self.decoder.push(&buffer[..read])?,
                Err(error)
                    if matches!(
                        error.kind(),
                        io::ErrorKind::WouldBlock
                            | io::ErrorKind::TimedOut
                            | io::ErrorKind::Interrupted
                    ) =>
                {
                    if Instant::now() >= deadline {
                        return Ok(None);
                    }
                    std::thread::sleep(Duration::from_millis(5));
                }
                Err(error) => return Err(MqttError::Io(error)),
            }
        }
    }

    fn accept_packet(&mut self, packet: Packet) -> Result<(), MqttError> {
        match packet {
            Packet::Publish {
                topic,
                payload,
                qos,
                packet_id,
                ..
            } => {
                if qos > 0 {
                    let Some(id) = packet_id else {
                        return Err(MqttError::Protocol("missing PUBLISH packet id"));
                    };
                    self.transport.write_all(&encode_puback(id))?;
                }
                if self.inbox.len() >= INBOX_CAPACITY {
                    return Err(MqttError::QueueFull);
                }
                self.inbox.push_back(IncomingMessage { topic, payload });
                Ok(())
            }
            _ => Ok(()),
        }
    }
}
