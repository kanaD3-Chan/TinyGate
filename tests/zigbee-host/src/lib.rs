//! Host harness: the Zigbee policy runs against a fake radio and memory store.
#![allow(dead_code)]

extern crate self as esp_idf_svc;

#[path = "../../../src/gateway/bus.rs"]
pub mod bus;
#[path = "../../../src/gateway/command/mod.rs"]
pub mod command;
#[path = "../../../src/gateway/management.rs"]
pub mod management;
#[path = "../../../src/gateway/mdns.rs"]
pub mod mdns;
#[path = "../../../src/gateway/model.rs"]
pub mod model;
#[path = "../../../src/gateway/provisioning.rs"]
pub mod provisioning;
#[path = "../../../src/gateway/zigbee/service.rs"]
pub mod service;
#[path = "../../../src/drivers/radio/zigbee_event.rs"]
pub mod zigbee_event;

pub mod gateway {
    pub use crate::{bus, command, management, mdns, model, provisioning};
}

pub mod drivers {
    pub mod radio {
        pub use crate::zigbee_event;
    }
}

// Keep the std timer-queue implementation linked even though this harness
// never starts an executor.
#[allow(dead_code)]
const _: fn() -> embassy_executor::Executor = embassy_executor::Executor::new;

pub mod nvs {
    use anyhow::Result;
    use std::collections::HashMap;
    use std::sync::{Arc, Mutex};

    #[derive(Clone, Default)]
    pub struct EspDefaultNvsPartition(Arc<Mutex<HashMap<String, Vec<u8>>>>);

    impl EspDefaultNvsPartition {
        pub fn take() -> Result<Self> {
            Ok(Self::default())
        }
    }

    pub struct EspDefaultNvs(EspDefaultNvsPartition);

    impl EspDefaultNvs {
        pub fn new(partition: EspDefaultNvsPartition, _: &str, _: bool) -> Result<Self> {
            Ok(Self(partition))
        }

        pub fn blob_len(&self, key: &str) -> Result<Option<usize>> {
            Ok(self.0.0.lock().unwrap().get(key).map(Vec::len))
        }

        pub fn get_blob<'a>(&self, key: &str, out: &'a mut [u8]) -> Result<Option<&'a [u8]>> {
            let records = self.0.0.lock().unwrap();
            let Some(bytes) = records.get(key) else {
                return Ok(None);
            };
            out.copy_from_slice(bytes);
            Ok(Some(out))
        }

        pub fn set_blob(&self, key: &str, value: &[u8]) -> Result<()> {
            self.0
                .0
                .lock()
                .unwrap()
                .insert(key.to_owned(), value.to_vec());
            Ok(())
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::command::{Failure, Outcome, SetPower, Store, Work};
    use crate::model::{DeviceId, HUMIDITY, ILLUMINANCE, POWER, TEMPERATURE, Value};
    use crate::service::Service;
    use crate::service::decode::{decode, reporting, supported};
    use crate::service::peer::Phase;
    use crate::service::pending::{Op, Pending, Receipt};
    use crate::zigbee_event::{
        Attribute, Event, OnOffError, Payload, Radio, Reporting, Source, Status, Target,
        VALUE_CAPACITY,
    };
    use anyhow::Result as AnyResult;
    use embassy_time::{Duration, Instant};

    const IEEE: [u8; 8] = [8, 7, 6, 5, 4, 3, 2, 1];
    const TARGET: Target = Target {
        address: 0x1234,
        endpoint: 2,
        cluster: 0x0006,
    };
    const HEALTHY: Status = Status {
        ready: true,
        channel: 15,
        pan_id: 123,
        last_peer: 0xffff,
        dropped_events: 0,
        join_open: false,
    };

    #[derive(Default)]
    struct FakeRadio {
        writes: Vec<(Target, [u8; 8], bool, u32)>,
        reads: Vec<(Target, u16, u32)>,
        resolutions: Vec<u16>,
        onoff_error: Option<OnOffError>,
    }

    impl Radio for FakeRadio {
        fn status(&mut self) -> AnyResult<Status> {
            anyhow::bail!("fixture supplies status")
        }
        fn poll(&mut self) -> AnyResult<Option<Event>> {
            Ok(None)
        }
        fn permit_join(&mut self, _: u8) -> AnyResult<()> {
            Ok(())
        }
        fn resolve(&mut self, address: u16) -> AnyResult<()> {
            self.resolutions.push(address);
            Ok(())
        }
        fn address_for(&mut self, _: [u8; 8]) -> AnyResult<u16> {
            anyhow::bail!("unknown address")
        }
        fn discover(&mut self, _: u16) -> AnyResult<()> {
            Ok(())
        }
        fn read(&mut self, target: Target, attribute: u16, id: u32) -> AnyResult<()> {
            self.reads.push((target, attribute, id));
            Ok(())
        }
        fn onoff(
            &mut self,
            target: Target,
            ieee: [u8; 8],
            on: bool,
            id: u32,
        ) -> std::result::Result<(), OnOffError> {
            if let Some(error) = self.onoff_error.take() {
                return Err(error);
            }
            self.writes.push((target, ieee, on, id));
            Ok(())
        }
        fn bind(&mut self, _: Target, _: [u8; 8], _: u32) -> AnyResult<()> {
            Ok(())
        }
        fn reporting(&mut self, _: Target, _: Reporting, _: u32) -> AnyResult<()> {
            Ok(())
        }
    }

    #[derive(Default)]
    struct MemoryStore {
        work: Vec<Work>,
        recorded: Vec<(String, Outcome)>,
    }

    impl Store for MemoryStore {
        fn next(&mut self, recovery: bool) -> Option<Work> {
            let index = self
                .work
                .iter()
                .position(|work| work.recovery == recovery)?;
            Some(self.work.remove(index))
        }

        fn record(&mut self, command_id: &str, outcome: Outcome) -> anyhow::Result<()> {
            self.recorded.push((command_id.to_owned(), outcome));
            Ok(())
        }
    }

    fn source(target: Target, ieee: [u8; 8], tsn: u8) -> Source {
        Source {
            target,
            ieee,
            tsn,
            profile: 0x0104,
            manufacturer: 0xffff,
        }
    }

    fn raw(cluster: u16, value_type: u8, data: &[u8]) -> Attribute {
        let mut bytes = [0; VALUE_CAPACITY];
        bytes[..data.len()].copy_from_slice(data);
        Attribute {
            source: Source {
                target: Target { cluster, ..TARGET },
                ieee: IEEE,
                profile: 0x0104,
                manufacturer: 0xffff,
                tsn: 1,
            },
            id: 0,
            value_type,
            status: 0,
            is_report: true,
            payload: Payload::Complete {
                bytes,
                len: data.len() as u8,
            },
        }
    }

    fn attribute(target: Target, ieee: [u8; 8], tsn: u8, report: bool) -> Event {
        let mut bytes = [0; VALUE_CAPACITY];
        bytes[0] = 1;
        Event::Attribute(Attribute {
            source: source(target, ieee, tsn),
            id: 0,
            value_type: 0x10,
            status: 0,
            is_report: report,
            payload: Payload::Complete { bytes, len: 1 },
        })
    }

    fn sent(id: u32, tsn: u8) -> Event {
        Event::Transmitted {
            target: TARGET,
            request_id: id,
            tsn,
            status: 0,
        }
    }

    fn work(id: &str, on: bool) -> Work {
        Work {
            command: SetPower {
                command_id: id.to_owned(),
                device: DeviceId::from_ieee(IEEE).unwrap(),
                endpoint: TARGET.endpoint,
                on,
                expires_at_ms: None,
            },
            local_deadline: Some(Instant::now() + Duration::from_secs(5)),
            recovery: false,
            was_accepted: false,
        }
    }

    fn outcome(service: &Service<MemoryStore>, id: &str) -> Outcome {
        service
            .store
            .recorded
            .iter()
            .rev()
            .find(|(command, _)| command == id)
            .unwrap()
            .1
    }

    fn add_node(service: &mut Service<MemoryStore>, target: Target, ieee: [u8; 8]) {
        service.event(Event::Join {
            address: target.address,
            ieee,
        });
        service.event(Event::Endpoint(source(target, ieee, 0)));
    }

    #[test]
    fn set_power_requires_fresh_matching_readback_and_survives_faults() {
        let _lock = bus::TEST_LOCK.lock().unwrap();
        let mut radio = FakeRadio::default();
        let mut service = Service::new(MemoryStore::default());
        service.status(HEALTHY, &mut radio);
        add_node(&mut service, TARGET, IEEE);
        add_node(
            &mut service,
            Target {
                address: 0x1235,
                ..TARGET
            },
            [2; 8],
        );

        service.store.work.push(work("on", true));
        radio.onoff_error = Some(OnOffError::RouteUnknown);
        service.tick(Some(&mut radio));
        assert!(radio.writes.is_empty());
        assert_eq!(radio.resolutions, [TARGET.address]);
        assert_eq!(outcome(&service, "on"), Outcome::Accepted);

        service.event(Event::Identity {
            address: TARGET.address,
            ieee: IEEE,
            status: 0,
        });
        service.tick(Some(&mut radio));
        let (target, ieee, on, write_id) = radio.writes[0];
        assert_eq!((target, ieee, on), (TARGET, IEEE, true));
        assert_ne!(write_id, 0);

        service.event(sent(write_id, 1));
        service.tick(Some(&mut radio));
        let (_, _, read_id) = radio.reads[0];
        assert_ne!(read_id, write_id);

        // Same value from the wrong peer or an unsolicited report cannot
        // complete the command.
        service.event(attribute(
            Target {
                address: 0x1235,
                ..TARGET
            },
            [2; 8],
            2,
            false,
        ));
        service.event(attribute(TARGET, IEEE, 2, true));
        service.event(sent(read_id, 2));
        assert_eq!(outcome(&service, "on"), Outcome::Accepted);
        service.event(attribute(TARGET, IEEE, 2, false));
        service.tick(Some(&mut radio));
        assert_eq!(outcome(&service, "on"), Outcome::Succeeded);

        service.store.work.push(work("reject", false));
        service.tick(Some(&mut radio));
        let reject_id = radio.writes[1].3;
        service.event(Event::DefaultResponse {
            source: source(TARGET, IEEE, 3),
            command: 0,
            status: 1,
        });
        service.event(sent(reject_id, 3));
        service.tick(Some(&mut radio));
        assert_eq!(
            outcome(&service, "reject"),
            Outcome::Failed(Failure::Rejected)
        );

        service.store.work.push(work("late", true));
        service.tick(Some(&mut radio));
        let late_id = radio.writes[2].3;
        let too_late = Instant::now() + Duration::from_secs(6);
        service.command_event(sent(late_id, 4), too_late);
        service.tick(Some(&mut radio));
        assert_eq!(outcome(&service, "late"), Outcome::Expired);
        service.event(attribute(TARGET, IEEE, 4, false));
        assert_eq!(outcome(&service, "late"), Outcome::Expired);

        service.store.work.push(work("overflow", false));
        service.tick(Some(&mut radio));
        service.status(
            Status {
                dropped_events: 1,
                ..HEALTHY
            },
            &mut radio,
        );
        service.tick(Some(&mut radio));
        assert_eq!(
            outcome(&service, "overflow"),
            Outcome::Failed(Failure::ExecutionUncertain)
        );

        radio.onoff_error = Some(OnOffError::RouteChanged);
        service.store.work.push(work("route-conflict", true));
        service.tick(Some(&mut radio));
        service.tick(Some(&mut radio));
        assert_eq!(
            outcome(&service, "route-conflict"),
            Outcome::Failed(Failure::DeviceOffline)
        );
        assert_eq!(radio.writes.len(), 4);

        let new_target = Target {
            address: 0x1236,
            ..TARGET
        };
        add_node(&mut service, new_target, IEEE);
        service.store.work.push(work("rejoin", true));
        service.tick(Some(&mut radio));
        assert_eq!(radio.writes.last().unwrap().0, new_target);
    }

    #[test]
    fn decode_accepts_only_standard_attributes_with_valid_values() {
        let temperature = raw(0x0402, 0x29, &(-1250i16).to_le_bytes());
        let power = raw(0x0006, 0x10, &[1]);
        assert_eq!(
            decode(&temperature),
            Some((
                TEMPERATURE,
                crate::model::Value::Number(-12.5)
            ))
        );
        assert_eq!(
            decode(&power),
            Some((
                POWER,
                crate::model::Value::Bool(true)
            ))
        );
        assert_eq!(decode(&Attribute { status: 1, ..power }), None);
        assert_eq!(decode(&raw(0x0006, 0x10, &[2])), None);
        assert_eq!(decode(&raw(0x0402, 0x29, &i16::MIN.to_le_bytes())), None);
        assert_eq!(
            decode(&raw(0x0405, 0x21, &5000u16.to_le_bytes())),
            Some((HUMIDITY, Value::Number(50.0)))
        );
        assert_eq!(decode(&raw(0x0405, 0x21, &u16::MAX.to_le_bytes())), None);
    }

    #[test]
    fn pending_matches_an_early_read_by_identity_endpoint_and_tsn() {
        let mut pending = Pending::new(42, TARGET, IEEE, Op::Read(0), Instant::now());
        let source = source(TARGET, IEEE, 8);
        let attribute = Attribute {
            source,
            id: 0,
            value_type: 0x10,
            status: 0,
            is_report: false,
            payload: Payload::Unavailable,
        };
        assert_eq!(pending.feed(Event::Attribute(attribute)), None);
        assert_eq!(
            pending.feed(Event::Transmitted {
                target: TARGET,
                request_id: 42,
                tsn: 8,
                status: 0
            }),
            Some(Receipt::Attribute(attribute))
        );
    }

    #[test]
    fn pending_accepts_the_all_records_configuration_ack() {
        let mut pending = Pending::new(43, TARGET, IEEE, Op::Configure(0), Instant::now());
        let source = source(TARGET, IEEE, 9);
        assert_eq!(
            pending.feed(Event::Transmitted {
                target: TARGET,
                request_id: 43,
                tsn: 9,
                status: 0
            }),
            None
        );
        assert_eq!(
            pending.feed(Event::ReportingConfigured {
                source,
                attribute: u16::MAX,
                status: 0
            }),
            Some(Receipt::Configured)
        );
    }

    #[test]
    fn recovers_a_local_command_by_readback_without_requiring_a_deadline() {
        let _lock = bus::TEST_LOCK.lock().unwrap();
        let mut radio = FakeRadio::default();
        let mut service = Service::new(MemoryStore::default());
        service.status(HEALTHY, &mut radio);
        add_node(&mut service, TARGET, IEEE);

        let mut recovery = work("recover", true);
        recovery.local_deadline = None;
        recovery.recovery = true;
        recovery.was_accepted = true;
        service.store.work.push(recovery);
        service.tick(Some(&mut radio));

        // The old code refused to read back because a rebooted local command
        // has no deadline; it waited out the grace window instead.
        let (_, _, read_id) = radio.reads[0];
        service.event(sent(read_id, 7));
        service.event(attribute(TARGET, IEEE, 7, false));
        service.tick(Some(&mut radio));
        assert_eq!(outcome(&service, "recover"), Outcome::Succeeded);
    }

    #[test]
    fn keeps_a_single_setup_request_in_flight() {
        let _lock = bus::TEST_LOCK.lock().unwrap();
        let mut radio = FakeRadio::default();
        let mut service = Service::new(MemoryStore::default());
        service.status(HEALTHY, &mut radio);
        add_node(&mut service, TARGET, IEEE);

        let now = Instant::now();
        service.maintain(&mut radio, now); // peer discovery slot
        service.maintain(&mut radio, now); // first setup request
        let first = service.setup.as_ref().unwrap().id;
        let reads = radio.reads.len();

        // The endpoint stays "due" until the response or the setup timeout
        // arrives; that must not reissue (and replace) the pending request.
        service.maintain(&mut radio, now);
        assert_eq!(service.setup.as_ref().unwrap().id, first);
        assert_eq!(radio.reads.len(), reads);
    }

    #[test]
    fn marks_reporting_subscribed_only_after_bind_and_configuration_ack() {
        let _lock = bus::TEST_LOCK.lock().unwrap();
        let mut radio = FakeRadio::default();
        let mut service = Service::new(MemoryStore::default());
        service.status(HEALTHY, &mut radio);
        add_node(&mut service, TARGET, IEEE);

        let now = Instant::now();
        service.maintain(&mut radio, now);
        service.maintain(&mut radio, now);
        let read = service.setup.as_ref().unwrap();
        assert_eq!(read.phase, Phase::Read);
        let read_id = read.id;
        service.event(sent(read_id, 1));
        service.event(attribute(TARGET, IEEE, 1, false));

        let later = now + Duration::from_secs(1);
        service.maintain(&mut radio, later);
        let bind = service.setup.as_ref().unwrap();
        assert_eq!(bind.phase, Phase::Bind);
        let bind_id = bind.id;
        service.event(Event::Bound {
            target: TARGET,
            ieee: [2; 8],
            request_id: bind_id,
            status: 0,
        });
        assert_eq!(service.setup.as_ref().unwrap().phase, Phase::Bind);
        service.event(Event::Bound {
            target: Target {
                endpoint: TARGET.endpoint + 1,
                ..TARGET
            },
            ieee: IEEE,
            request_id: bind_id,
            status: 0,
        });
        assert_eq!(service.setup.as_ref().unwrap().phase, Phase::Bind);
        service.event(Event::Bound {
            target: TARGET,
            ieee: IEEE,
            request_id: bind_id,
            status: 0,
        });

        service.maintain(&mut radio, later);
        let config = service.setup.as_ref().unwrap();
        assert_eq!(config.phase, Phase::Configure);
        let config_id = config.id;
        service.event(sent(config_id, 2));
        let device = DeviceId::from_ieee(IEEE).unwrap();
        assert_eq!(service.peers[&device].endpoints[0].phase, Phase::Configure);
        service.event(Event::ReportingConfigured {
            source: source(TARGET, IEEE, 2),
            attribute: u16::MAX,
            status: 0,
        });
        assert_eq!(service.peers[&device].endpoints[0].phase, Phase::Subscribed);
    }

    #[test]
    fn illuminance_attribute_decodes_to_lux_and_sets_up_the_ep() {
        let _lock = bus::TEST_LOCK.lock().unwrap();

        // 0x0400 MeasuredValue: lux = 10^((measured - 1) / 10000).
        assert_eq!(
            decode(&raw(0x0400, 0x21, &1u16.to_le_bytes())),
            Some((ILLUMINANCE, Value::Number(1.0)))
        );
        assert_eq!(
            decode(&raw(0x0400, 0x21, &10001u16.to_le_bytes())),
            Some((ILLUMINANCE, Value::Number(10.0)))
        );
        // 0x0000 and 0xFFFF are reserved as "invalid".
        assert!(decode(&raw(0x0400, 0x21, &0u16.to_le_bytes())).is_none());
        assert!(decode(&raw(0x0400, 0x21, &u16::MAX.to_le_bytes())).is_none());
        // An int16 payload on the illuminance cluster is not a measurement.
        assert!(decode(&raw(0x0400, 0x29, &1u16.to_le_bytes())).is_none());

        assert!(supported(0x0400));
        let reporting = reporting(0x0400);
        assert_eq!(reporting.value_type, 0x21);
        assert_eq!(reporting.change, 8u16.to_le_bytes());

        // A reporting endpoint on 0x0400 must enter the setup pipeline, unlike
        // clusters the gateway has no semantics for.
        let mut radio = FakeRadio::default();
        let mut service = Service::new(MemoryStore::default());
        service.status(HEALTHY, &mut radio);
        let light = Target {
            cluster: 0x0400,
            ..TARGET
        };
        add_node(&mut service, light, IEEE);
        let unknown = Target {
            cluster: 0x0b05,
            ..TARGET
        };
        add_node(&mut service, unknown, IEEE);
        let device = DeviceId::from_ieee(IEEE).unwrap();
        let endpoints = &service.peers[&device].endpoints;
        assert_eq!(endpoints.len(), 1);
        assert_eq!(endpoints[0].target.cluster, 0x0400);
    }

    #[test]
    fn humidity_attribute_decodes_to_percent_rh_and_registers_reporting() {
        // Relative Humidity Measurement 0x0405: uint16 in 0.01 %RH.
        assert_eq!(
            decode(&raw(0x0405, 0x21, &4800u16.to_le_bytes())),
            Some((HUMIDITY, Value::Number(48.0)))
        );
        // 0xFFFF is the ZCL "invalid" value and 0x29 is the wrong type.
        assert!(decode(&raw(0x0405, 0x21, &u16::MAX.to_le_bytes())).is_none());
        assert!(decode(&raw(0x0405, 0x29, &4800u16.to_le_bytes())).is_none());

        assert!(supported(0x0405));
        let reporting = reporting(0x0405);
        assert_eq!(reporting.value_type, 0x21);
        assert_eq!(reporting.change, 100u16.to_le_bytes());
    }
}

#[cfg(test)]
mod local_net_tests {
    use super::management::{GatewayInfo, ManagementState, SnapshotValue};
    use super::mdns::{MdnsAdvert, build_announcement, build_response};
    use super::model::{DeviceId, GatewayEvent, HUMIDITY, ILLUMINANCE, TEMPERATURE, Value};

    fn info() -> GatewayInfo {
        GatewayInfo {
            gateway_id: "tinygate-dev".to_string(),
            hostname: "tinygate-fe0b".to_string(),
            instance_name: "TinyGate-fe0b".to_string(),
            boot_id: "boot_7".to_string(),
            boot_counter: 7,
            port: 8080,
        }
    }

    fn advert() -> MdnsAdvert {
        MdnsAdvert {
            instance_name: "TinyGate-fe0b".to_string(),
            hostname: "tinygate-fe0b".to_string(),
            port: 8080,
            txt: vec![
                ("gw".to_string(), "tinygate-dev".to_string()),
                ("proto".to_string(), "1".to_string()),
                ("path".to_string(), "/api/v1".to_string()),
            ],
        }
    }

    fn query(name: &str, qtype: u16) -> Vec<u8> {
        let mut packet = vec![0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0];
        for label in name.trim_end_matches('.').split('.') {
            packet.push(label.len() as u8);
            packet.extend_from_slice(label.as_bytes());
        }
        packet.push(0);
        packet.extend_from_slice(&qtype.to_be_bytes());
        packet.extend_from_slice(&1u16.to_be_bytes());
        packet
    }

    fn contains_bytes(haystack: &[u8], needle: &[u8]) -> bool {
        haystack.windows(needle.len()).any(|window| window == needle)
    }

    #[test]
    fn management_state_collects_dynamic_properties_and_presence() {
        let device = DeviceId::from_ieee([1, 2, 3, 4, 5, 6, 7, 8]).unwrap();
        let mut state = ManagementState::new(info());
        state.set_network(true, [192, 168, 5, 227]);
        state.apply_event(GatewayEvent::RadioZigbee { ready: true });
        state.apply_event(GatewayEvent::PeerPresence {
            device,
            address: 0x1234,
            online: true,
        });
        state.apply_event(GatewayEvent::Property {
            device,
            endpoint: 1,
            property: TEMPERATURE,
            value: Value::Number(23.5),
        });
        state.apply_event(GatewayEvent::Property {
            device,
            endpoint: 1,
            property: HUMIDITY,
            value: Value::Number(48.0),
        });
        state.apply_event(GatewayEvent::Property {
            device,
            endpoint: 1,
            property: ILLUMINANCE,
            value: Value::Number(912.5),
        });

        let info = state.info_json();
        assert_eq!(info["gateway_id"], "tinygate-dev");
        assert_eq!(info["ip"], "192.168.5.227");
        assert_eq!(info["port"], 8080);
        assert_eq!(info["zigbee_ready"], true);
        assert_eq!(info["device_count"], 1);

        let devices = state.devices_json();
        let list = devices["devices"].as_array().unwrap();
        assert_eq!(list.len(), 1);
        assert_eq!(list[0]["device_id"], device.to_string());
        assert_eq!(list[0]["online"], true);
        let props = &list[0]["endpoints"]["1"]["properties"];
        assert_eq!(props["temperature"]["value"], 23.5);
        assert_eq!(props["temperature"]["unit"], "degC");
        assert_eq!(props["humidity"]["unit"], "%RH");
        assert_eq!(props["illuminance"]["value"], 912.5);
        assert_eq!(
            state.devices_json()["devices"][0]["endpoints"]["1"]["properties"]["temperature"]
                ["value"],
            serde_json::json!(23.5)
        );
        let _ = SnapshotValue::Bool(true);

        state.apply_event(GatewayEvent::PeerPresence {
            device,
            address: 0x1234,
            online: false,
        });
        let devices = state.devices_json();
        assert_eq!(devices["devices"][0]["online"], false);
    }

    #[test]
    fn mdns_responds_to_ptr_query_with_srv_txt_and_a() {
        let packet = build_response(
            &query("_tinygate._tcp.local", 12),
            &advert(),
            [192, 168, 5, 227],
        )
        .expect("PTR query should be answered");
        assert_eq!(u16::from_be_bytes([packet[6], packet[7]]), 4);
        assert!(contains_bytes(&packet, b"TinyGate-fe0b"));
        assert!(contains_bytes(&packet, b"_tinygate"));
        assert!(contains_bytes(&packet, b"gw=tinygate-dev"));
        assert!(contains_bytes(&packet, &[192, 168, 5, 227]));
    }

    #[test]
    fn mdns_answers_host_lookup_and_ignores_other_names() {
        let packet = build_response(
            &query("TINYGATE-FE0B.local", 1),
            &advert(),
            [10, 0, 0, 9],
        )
        .expect("case-insensitive A lookup");
        assert_eq!(u16::from_be_bytes([packet[6], packet[7]]), 1);
        assert!(contains_bytes(&packet, &[10, 0, 0, 9]));

        assert!(build_response(&query("_http._tcp.local", 12), &advert(), [10, 0, 0, 9]).is_none());
        // A response packet must never be answered again.
        let mut response = build_announcement(&advert(), [10, 0, 0, 9]);
        response[2] |= 0x80;
        assert!(build_response(&response, &advert(), [10, 0, 0, 9]).is_none());
    }
}
