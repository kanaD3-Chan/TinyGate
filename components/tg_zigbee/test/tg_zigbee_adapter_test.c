#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include "../src/tg_zigbee.c"

static const ezb_extaddr_t peer_a = {.u8={0xa1, 0x11}};
static const ezb_extaddr_t peer_b = {.u8={0xb2, 0x22}};
static const uint16_t short_a = 0x1234;
static const uint16_t short_b = 0x2345;

static struct {
    uint64_t now;
    bool locked;
    bool stop_while_locking;
    uint16_t forward_address;
    ezb_extaddr_t forward_ieee;
    ezb_extaddr_t reverse_ieee;
    uint16_t reverse_address;
    size_t forward_reads;
    tg_zigbee_event_t events[32];
    size_t count;
    unsigned warnings;
    char last_log[120];
    ezb_zdo_bind_req_t bind;
    unsigned bind_calls;
    bool immediate_bind_callback;
    ezb_err_t bind_submit_error;
    ezb_zdo_ieee_addr_req_t query;
    unsigned query_calls;
    ezb_err_t query_submit_error;
    ezb_zdo_active_ep_req_t active;
    ezb_zdo_simple_desc_req_t descriptors[8];
    size_t descriptor_count;
    ezb_err_t descriptor_submit_error;
} mock;

static void reset(void)
{
    memset(&mock, 0, sizeof(mock));
    s_state = (zb_state_t){0};
    s_status = (tg_zigbee_status_t){.ready=true};
    s_next_tx_warning = 0;
    s_events = mock.events;
}

static void assert_sdk_context(void)
{
    assert(mock.locked && s_lock == 0);
}

void portENTER_CRITICAL(portMUX_TYPE *lock)
{
    assert(lock == &s_lock && *lock == 0);
    *lock = 1;
}

void portEXIT_CRITICAL(portMUX_TYPE *lock)
{
    assert(lock == &s_lock && *lock == 1);
    *lock = 0;
}

int xQueueSend(QueueHandle_t queue, const void *item, unsigned ticks)
{
    assert(s_lock == 0 && queue == mock.events && ticks == 0);
    if (mock.count == sizeof(mock.events) / sizeof(mock.events[0])) return 0;
    mock.events[mock.count++] = *(const tg_zigbee_event_t *)item;
    return pdTRUE;
}

int xQueueReceive(QueueHandle_t queue, void *item, unsigned ticks)
{
    assert(s_lock == 0 && queue == mock.events && ticks == 0);
    if (!mock.count) return 0;
    *(tg_zigbee_event_t *)item = mock.events[0];
    --mock.count;
    memmove(mock.events, mock.events + 1, mock.count * sizeof(mock.events[0]));
    return pdTRUE;
}

int64_t esp_timer_get_time(void)
{
    assert(s_lock == 0);
    return (int64_t)mock.now * 1000;
}

void mock_log(const char *tag, const char *format, ...)
{
    assert(s_lock == 0 && strcmp(tag, TAG) == 0);
    ++mock.warnings;
    va_list args;
    va_start(args, format);
    vsnprintf(mock.last_log, sizeof(mock.last_log), format, args);
    va_end(args);
}

bool esp_zigbee_lock_acquire(unsigned ticks)
{
    assert(ticks == SDK_LOCK_MS && !mock.locked && s_lock == 0);
    mock.locked = true;
    if (mock.stop_while_locking) {
        portENTER_CRITICAL(&s_lock);
        s_status.ready = false;
        portEXIT_CRITICAL(&s_lock);
    }
    return true;
}

void esp_zigbee_lock_release(void)
{
    assert_sdk_context();
    mock.locked = false;
}

esp_err_t esp_zigbee_err_to_esp(ezb_err_t error)
{
    return error;
}

ezb_err_t ezb_address_extended_by_short(uint16_t address, ezb_extaddr_t *ieee)
{
    assert_sdk_context();
    ++mock.forward_reads;
    *ieee = mock.forward_ieee; /* A failed lookup may also change its output. */
    return mock.forward_address && address == mock.forward_address ? EZB_ERR_NONE : ESP_ERR_NOT_FOUND;
}

ezb_err_t ezb_address_short_by_extended(const ezb_extaddr_t *ieee, uint16_t *address)
{
    assert_sdk_context();
    *address = mock.reverse_address;
    return memcmp(ieee->u8, mock.reverse_ieee.u8, sizeof(ieee->u8)) == 0
        ? EZB_ERR_NONE : ESP_ERR_NOT_FOUND;
}

static void map(uint16_t address, ezb_extaddr_t ieee)
{
    mock.forward_address = address;
    mock.forward_ieee = ieee;
    mock.reverse_address = address;
    mock.reverse_ieee = ieee;
}

void ezb_nwk_get_extended_address(ezb_extaddr_t *ieee)
{
    assert_sdk_context();
    *ieee = (ezb_extaddr_t){.u8={0xcc}};
}

uint8_t ezb_nwk_get_current_channel(void)
{
    assert_sdk_context();
    return 15;
}

uint16_t ezb_nwk_get_panid(void)
{
    assert_sdk_context();
    return 0x4321;
}

ezb_app_signal_type_t ezb_app_signal_get_type(const ezb_app_signal_t *signal)
{
    assert_sdk_context();
    return signal->type;
}

const void *ezb_app_signal_get_params(const ezb_app_signal_t *signal)
{
    assert_sdk_context();
    return signal->params;
}

ezb_err_t ezb_bdb_start_top_level_commissioning(int mode)
{
    assert_sdk_context();
    assert(mode == EZB_BDB_MODE_INITIALIZATION || mode == EZB_BDB_MODE_NETWORK_FORMATION);
    return EZB_ERR_NONE;
}

bool ezb_bdb_is_factory_new(void)
{
    assert_sdk_context();
    return false;
}

ezb_err_t ezb_zdo_bind_req(const ezb_zdo_bind_req_t *request)
{
    assert_sdk_context();
    assert(request->user_ctx != NULL);
    mock.bind = *request;
    ++mock.bind_calls;
    if (mock.immediate_bind_callback) {
        ezb_zdp_bind_rsp_field_t response = {0};
        request->cb(&(ezb_zdp_bind_req_result_t){.rsp=&response}, request->user_ctx);
    }
    return mock.bind_submit_error;
}

ezb_err_t ezb_zdo_ieee_addr_req(const ezb_zdo_ieee_addr_req_t *request)
{
    assert_sdk_context();
    assert(request->user_ctx && request->dst_nwk_addr == request->field.nwk_addr_of_interest);
    mock.query = *request;
    ++mock.query_calls;
    return mock.query_submit_error;
}

ezb_err_t ezb_zdo_active_ep_req(const ezb_zdo_active_ep_req_t *request)
{
    assert_sdk_context();
    assert(request->dst_nwk_addr == request->field.nwk_addr_of_interest);
    mock.active = *request;
    return EZB_ERR_NONE;
}

ezb_err_t ezb_zdo_simple_desc_req(const ezb_zdo_simple_desc_req_t *request)
{
    assert_sdk_context();
    assert(request->dst_nwk_addr == request->field.nwk_addr_of_interest);
    if (mock.descriptor_submit_error) return mock.descriptor_submit_error;
    assert(mock.descriptor_count < sizeof(mock.descriptors) / sizeof(mock.descriptors[0]));
    mock.descriptors[mock.descriptor_count++] = *request;
    return EZB_ERR_NONE;
}

static tg_zigbee_event_t take_event(uint8_t kind, int32_t status)
{
    tg_zigbee_event_t event;
    assert(tg_zigbee_poll_event(&event) == ESP_OK);
    assert(event.kind == kind && event.status == status);
    return event;
}

static void assert_empty(void)
{
    tg_zigbee_event_t event;
    assert(tg_zigbee_poll_event(&event) == ESP_ERR_NOT_FOUND);
}

static void deliver_bind(ezb_zdo_bind_req_t request, ezb_err_t error, uint8_t status)
{
    ezb_zdp_bind_rsp_field_t response = {.status=status};
    mock.locked = true;
    request.cb(&(ezb_zdp_bind_req_result_t){.error=error, .rsp=&response}, request.user_ctx);
    mock.locked = false;
}

static void test_bind_identity_and_callbacks(void)
{
    reset();
    mock.now = UINT32_MAX - 1;
    assert(tg_zigbee_bind(short_a, peer_a.u8, 1, 6, 7) == ESP_ERR_NOT_FOUND);
    map(short_a, peer_b);
    assert(tg_zigbee_bind(short_a, peer_a.u8, 1, 6, 7) == ESP_ERR_INVALID_RESPONSE);
    map(short_a, peer_a);
    mock.reverse_address = short_b;
    assert(tg_zigbee_bind(short_a, peer_a.u8, 1, 6, 7) == ESP_ERR_INVALID_RESPONSE);
    assert(mock.bind_calls == 0 && s_state.last_token == 0 && !mock.locked);

    map(short_a, peer_a);
    mock.immediate_bind_callback = true;
    assert(tg_zigbee_bind(short_a, peer_a.u8, 3, 6, 7) == ESP_OK);
    assert(mock.bind.dst_nwk_addr == short_a && mock.bind.field.src_ep == 3);
    assert(mock.bind.field.dst_addr_mode == EZB_ADDR_MODE_EXT && mock.bind.field.dst_ep == 1);
    assert(mock.bind.field.dst_addr.extended_addr.u8[0] == 0xcc);
    assert(memcmp(mock.bind.field.src_addr.u8, peer_a.u8, 8) == 0);
    assert((uintptr_t)mock.bind.user_ctx != 7);
    tg_zigbee_event_t event = take_event(TG_ZB_BIND, 0);
    assert(event.short_address == short_a && event.endpoint == 3 && event.cluster == 6);
    assert(event.request_id == 7 && memcmp(event.ieee_address, peer_a.u8, 8) == 0);
    deliver_bind(mock.bind, 0, 0);
    assert_empty();

    mock.bind_submit_error = ESP_ERR_TIMEOUT;
    assert(tg_zigbee_bind(short_a, peer_a.u8, 3, 6, 7) == ESP_ERR_TIMEOUT);
    take_event(TG_ZB_BIND, 0); /* SDK called back during the submission. */
    deliver_bind(mock.bind, 0, 0);
    assert_empty();

    mock.immediate_bind_callback = false;
    assert(tg_zigbee_bind(short_a, peer_a.u8, 3, 6, 7) == ESP_ERR_TIMEOUT);
    deliver_bind(mock.bind, 0, 0);
    assert_empty();
    mock.bind_submit_error = 0;
    assert(tg_zigbee_bind(short_a, peer_a.u8, 3, 6, 7) == ESP_OK);
    ezb_zdo_bind_req_t expired = mock.bind;
    unsigned submitted = mock.bind_calls;
    assert(tg_zigbee_bind(short_a, peer_a.u8, 3, 6, 7) == ESP_ERR_INVALID_STATE);
    assert(mock.bind_calls == submitted);
    mock.now += ZB_REQUEST_MS;
    assert(tg_zigbee_bind(short_a, peer_a.u8, 4, 6, 7) == ESP_OK);
    assert(expired.user_ctx != mock.bind.user_ctx);
    deliver_bind(expired, 0, 0);
    assert_empty();
    deliver_bind(mock.bind, 0, 0x84);
    event = take_event(TG_ZB_BIND, 0x84);
    assert(event.request_id == 7 && event.endpoint == 4);

    assert(tg_zigbee_bind(short_a, peer_a.u8, 3, 6, 7) == ESP_OK);
    deliver_bind(mock.bind, ESP_ERR_TIMEOUT, 0);
    take_event(TG_ZB_BIND, ESP_ERR_TIMEOUT);
    assert_empty();
}

static void deliver_identity(ezb_zdo_ieee_addr_req_t request, uint16_t echoed, ezb_extaddr_t ieee,
                             ezb_err_t error, uint8_t status)
{
    ezb_zdp_ieee_addr_rsp_field_t response = {
        .status=status, .ieee_addr_remote_dev=ieee, .nwk_addr_remote_dev=echoed
    };
    mock.locked = true;
    request.cb(&(ezb_zdo_ieee_addr_req_result_t){.error=error, .rsp=&response}, request.user_ctx);
    mock.locked = false;
}

static void deliver_signal(ezb_app_signal_type_t type, const void *params)
{
    mock.locked = true;
    assert(app_signal(&(ezb_app_signal_t){.type=type, .params=params}));
    mock.locked = false;
}

static void test_identity_move_conflicts_and_rollback(void)
{
    reset();
    const ezb_zdo_signal_device_annce_params_t join = {.short_addr=short_a, .device_addr=peer_a};
    deliver_signal(EZB_ZDO_SIGNAL_DEVICE_ANNCE, &join);
    take_event(TG_ZB_JOIN, 0);
    map(short_b, peer_a);
    assert(tg_zigbee_resolve(short_b) == ESP_OK && mock.query_calls == 1);
    deliver_identity(mock.query, short_b, peer_a, 0, 0);
    tg_zigbee_event_t event = take_event(TG_ZB_IDENTITY, 0);
    assert(event.short_address == short_b && memcmp(event.ieee_address, peer_a.u8, 8) == 0);
    deliver_identity(mock.query, short_b, peer_a, 0, 0);
    assert_empty();
    assert(tg_zigbee_resolve(short_b) == ESP_OK && mock.query_calls == 1);
    take_event(TG_ZB_IDENTITY, 0);

    assert(tg_zigbee_resolve(short_a) == ESP_OK && mock.query_calls == 2);
    deliver_identity(mock.query, short_a, peer_a, 0, 0); /* Reverse SDK entry still points at B. */
    take_event(TG_ZB_IDENTITY, ESP_ERR_INVALID_RESPONSE);
    assert(tg_zigbee_resolve(short_a) == ESP_OK);
    map(short_a, peer_b);
    deliver_identity(mock.query, short_a, peer_a, 0, 0); /* Forward SDK entry conflicts. */
    take_event(TG_ZB_IDENTITY, ESP_ERR_INVALID_RESPONSE);

    map(0, peer_b);
    assert(tg_zigbee_resolve(short_a) == ESP_OK);
    deliver_identity(mock.query, short_b, peer_a, 0, 0);
    take_event(TG_ZB_IDENTITY, ESP_ERR_INVALID_RESPONSE);
    assert(tg_zigbee_resolve(short_a) == ESP_OK);
    deliver_identity(mock.query, short_a, (ezb_extaddr_t){0}, 0, 0);
    take_event(TG_ZB_IDENTITY, ESP_ERR_INVALID_RESPONSE);
    assert(tg_zigbee_resolve(short_a) == ESP_OK);
    deliver_identity(mock.query, 0, (ezb_extaddr_t){0}, 0, 0x81);
    assert(take_event(TG_ZB_IDENTITY, 0x81).short_address == short_a);

    mock.query_submit_error = ESP_ERR_TIMEOUT;
    assert(tg_zigbee_resolve(short_a) == ESP_ERR_TIMEOUT);
    deliver_identity(mock.query, short_a, peer_a, 0, 0);
    assert_empty();
    mock.query_submit_error = 0;
    assert(tg_zigbee_resolve(short_a) == ESP_OK);
    const ezb_zdo_signal_leave_indication_params_t leave = {.short_addr=short_b, .device_addr=peer_a};
    deliver_signal(EZB_ZDO_SIGNAL_LEAVE_INDICATION, &leave);
    take_event(TG_ZB_LEAVE, 0);
    deliver_identity(mock.query, short_a, peer_a, 0, 0);
    take_event(TG_ZB_IDENTITY, ESP_ERR_INVALID_RESPONSE);
}

static void test_cached_queue_full_and_ready_recheck(void)
{
    reset();
    map(short_a, peer_a);
    for (size_t i = 0; i < sizeof(mock.events) / sizeof(mock.events[0]); ++i) {
        assert(tg_zigbee_resolve(short_a) == ESP_OK);
    }
    assert(tg_zigbee_resolve(short_a) == ESP_ERR_NO_MEM && mock.query_calls == 0);
    tg_zigbee_status_t status;
    assert(tg_zigbee_get_status(&status) == ESP_OK && status.dropped_events == 1);
    take_event(TG_ZB_IDENTITY, 0);
    assert(tg_zigbee_resolve(short_a) == ESP_OK);

    mock.stop_while_locking = true;
    unsigned lookups = mock.forward_reads;
    assert(tg_zigbee_resolve(short_a) == ESP_ERR_INVALID_STATE);
    assert(!mock.locked && mock.forward_reads == lookups && mock.query_calls == 0);
}

static void deliver_endpoints(ezb_zdp_active_ep_rsp_field_t *response, ezb_err_t error)
{
    assert(mock.active.cb);
    mock.locked = true;
    mock.active.cb(&(ezb_zdo_active_ep_req_result_t){.error=error, .rsp=response},
                   mock.active.user_ctx);
    mock.locked = false;
}

static void deliver_descriptor(ezb_zdp_simple_desc_rsp_field_t *response, ezb_err_t error)
{
    ezb_zdo_simple_desc_req_t request = mock.descriptors[0];
    assert(request.cb);
    mock.locked = true;
    request.cb(&(ezb_zdo_simple_desc_req_result_t){.error=error, .rsp=response}, request.user_ctx);
    mock.locked = false;
}

static void test_discovery_status_and_validation(void)
{
    reset();
    map(short_a, peer_a);
    assert(tg_zigbee_discover(short_a) == ESP_OK);
    ezb_zdp_active_ep_rsp_field_t active = {.status=0x82};
    deliver_endpoints(&active, 0);
    assert(take_event(TG_ZB_ERROR, 0x82).short_address == short_a);
    assert(strstr(mock.last_log, "Active Endpoints") && strstr(mock.last_log, "ZDO"));
    deliver_endpoints(NULL, ESP_ERR_TIMEOUT);
    take_event(TG_ZB_ERROR, ESP_ERR_TIMEOUT);
    assert(strstr(mock.last_log, "SDK"));
    deliver_endpoints(NULL, 0);
    take_event(TG_ZB_ERROR, ESP_ERR_INVALID_RESPONSE);
    active = (ezb_zdp_active_ep_rsp_field_t){.nwk_addr_of_interest=short_b};
    deliver_endpoints(&active, 0);
    take_event(TG_ZB_ERROR, ESP_ERR_INVALID_RESPONSE);
    active.nwk_addr_of_interest = short_a;
    active.active_ep_count = 2;
    deliver_endpoints(&active, 0);
    take_event(TG_ZB_ERROR, ESP_ERR_INVALID_RESPONSE);
    assert(mock.descriptor_count == 0);

    uint8_t endpoints[] = {0, 241, 2, 2, 240, 1, 3, 4, 5, 6, 6, 7, 8};
    const uint8_t expected[] = {2, 240, 1, 3, 4, 5, 6, 7};
    active.active_ep_count = 3;
    active.active_ep_list = endpoints;
    mock.descriptor_submit_error = ESP_ERR_TIMEOUT;
    deliver_endpoints(&active, 0);
    assert(take_event(TG_ZB_ERROR, ESP_ERR_TIMEOUT).endpoint == 2);
    assert(strstr(mock.last_log, "Simple Descriptor submit") && strstr(mock.last_log, "SDK"));
    tg_zigbee_status_t status;
    assert(tg_zigbee_get_status(&status) == ESP_OK && status.last_error == ESP_ERR_TIMEOUT);

    mock.descriptor_submit_error = 0;
    active.active_ep_count = sizeof(endpoints);
    deliver_endpoints(&active, 0);
    assert(mock.descriptor_count == sizeof(expected));
    for (size_t i = 0; i < sizeof(expected); ++i) {
        assert(mock.descriptors[i].field.endpoint == expected[i]);
    }

    ezb_zdp_simple_desc_rsp_field_t desc = {.status=0x89};
    deliver_descriptor(&desc, 0);
    tg_zigbee_event_t event = take_event(TG_ZB_ERROR, 0x89);
    assert(event.short_address == short_a && event.endpoint == 2);
    assert(strstr(mock.last_log, "Simple Descriptor") && strstr(mock.last_log, "ZDO"));

    const ezb_zdp_simple_desc_rsp_field_t valid = {
        .nwk_addr_of_interest=short_a, .length=8, .desc={.ep_id=2, .app_profile_id=0x0104}
    };
    deliver_descriptor(NULL, ESP_ERR_TIMEOUT);
    take_event(TG_ZB_ERROR, ESP_ERR_TIMEOUT);
    assert(strstr(mock.last_log, "SDK"));
    deliver_descriptor(NULL, 0);
    take_event(TG_ZB_ERROR, ESP_ERR_INVALID_RESPONSE);
    desc = valid;
    desc.nwk_addr_of_interest = short_b;
    deliver_descriptor(&desc, 0);
    take_event(TG_ZB_ERROR, ESP_ERR_INVALID_RESPONSE);
    desc = valid;
    desc.desc.ep_id = 3;
    deliver_descriptor(&desc, 0);
    take_event(TG_ZB_ERROR, ESP_ERR_INVALID_RESPONSE);
    desc = valid;
    desc.desc.ep_id = 0;
    deliver_descriptor(&desc, 0);
    take_event(TG_ZB_ERROR, ESP_ERR_INVALID_RESPONSE);
    desc = valid;
    desc.length = 7;
    deliver_descriptor(&desc, 0);
    take_event(TG_ZB_ERROR, ESP_ERR_INVALID_RESPONSE);

    uint16_t clusters[] = {0x0006, 0x0402, 0x0003};
    desc = valid;
    desc.desc.app_input_cluster_count = 2;
    desc.desc.app_output_cluster_count = 1;
    desc.length = 14;
    deliver_descriptor(&desc, 0); /* List missing despite valid length. */
    take_event(TG_ZB_ERROR, ESP_ERR_INVALID_RESPONSE);
    desc.desc.app_cluster_list = clusters;
    desc.length = 12; /* Input IDs fit, but the output ID does not. */
    deliver_descriptor(&desc, 0);
    take_event(TG_ZB_ERROR, ESP_ERR_INVALID_RESPONSE);

    size_t lookups = mock.forward_reads;
    desc.length = 14;
    deliver_descriptor(&desc, 0);
    assert(mock.forward_reads == lookups + 1);
    for (size_t i = 0; i < 2; ++i) {
        event = take_event(TG_ZB_ENDPOINT, 0);
        assert(event.short_address == short_a && event.endpoint == 2 && event.profile == 0x0104);
        assert(event.cluster == clusters[i] && memcmp(event.ieee_address, peer_a.u8, 8) == 0);
    }
    desc = valid;
    deliver_descriptor(&desc, 0);
    assert_empty(); /* Output clusters and empty descriptors do not emit endpoint events. */
}

static tg_zigbee_event_t extended_header(ezb_extaddr_t ieee)
{
    const ezb_zcl_cmd_hdr_t header = {.src_addr={.addr_mode=EZB_ADDR_MODE_EXT, .u.extended_addr=ieee}};
    mock.locked = true;
    tg_zigbee_event_t event = from_header(TG_ZB_ATTRIBUTE, &header);
    mock.locked = false;
    assert(memcmp(event.ieee_address, ieee.u8, 8) == 0);
    return event;
}

static void test_address_consistency(void)
{
    reset();
    map(short_a, peer_b);
    assert(extended_header(peer_a).short_address == 0xffff); /* Failed lookup writes short_a. */
    map(0xfff8, peer_a);
    assert(extended_header(peer_a).short_address == 0xffff);
    uint16_t address = 0x55;
    assert(tg_zigbee_address_for(peer_a.u8, &address) == ESP_ERR_INVALID_RESPONSE && address == 0x55);

    map(short_a, peer_a);
    mock.forward_address = 0;
    assert(tg_zigbee_address_for(peer_a.u8, &address) == ESP_ERR_INVALID_RESPONSE && address == 0x55);
    mock.forward_address = short_a;
    mock.forward_ieee = peer_b;
    assert(extended_header(peer_a).short_address == 0xffff);
    assert(tg_zigbee_address_for(peer_a.u8, &address) == ESP_ERR_INVALID_RESPONSE && address == 0x55);

    map(short_a, peer_a);
    assert(extended_header(peer_a).short_address == short_a);
    assert(tg_zigbee_address_for(peer_a.u8, &address) == ESP_OK && address == short_a);
    zb_route_remember(&s_state, short_b, peer_a.u8, mock.now);
    assert(extended_header(peer_a).short_address == 0xffff);
    assert(tg_zigbee_address_for(peer_a.u8, &address) == ESP_ERR_INVALID_RESPONSE);
}

static void test_tx_confirm_fields_and_warning_rate(void)
{
    reset();
    mock.now = UINT32_MAX - 1;
    mock.locked = true;
    ezb_af_user_cnf_t confirm = {
        .dst_addr={.addr_mode=EZB_ADDR_MODE_GROUP, .u.short_addr=short_a},
        .status=0xab, .tsn=0x34, .dst_ep=17, .cluster_id=0x4321, .profile_id=0x0104,
    };
    tx_confirm(&confirm, (void *)(uintptr_t)123);
    tg_zigbee_event_t event = take_event(TG_ZB_TX_CONFIRM, 0xab);
    assert(event.short_address == 0xffff && event.endpoint == 17 && event.cluster == 0x4321);
    assert(event.profile == 0x0104 && event.tsn == 0x34 && event.request_id == 123);
    assert(mock.warnings == 1);

    confirm.dst_addr = (ezb_address_t){.addr_mode=EZB_ADDR_MODE_EXT, .u.extended_addr=peer_a};
    ++mock.now;
    tx_confirm(&confirm, (void *)(uintptr_t)124);
    event = take_event(TG_ZB_TX_CONFIRM, 0xab);
    assert(event.short_address == 0xffff && memcmp(event.ieee_address, peer_a.u8, 8) == 0);
    assert(mock.warnings == 1);

    mock.now += TX_WARNING_INTERVAL_MS;
    tx_confirm(NULL, (void *)(uintptr_t)125);
    assert(mock.warnings == 2);
    assert_empty();

    confirm.dst_addr = (ezb_address_t){.addr_mode=EZB_ADDR_MODE_SHORT, .u.short_addr=short_b};
    confirm.status = 0;
    tx_confirm(&confirm, (void *)(uintptr_t)126);
    event = take_event(TG_ZB_TX_CONFIRM, 0);
    assert(event.short_address == short_b && event.request_id == 126);
    mock.locked = false;
}

int main(void)
{
    test_bind_identity_and_callbacks();
    test_identity_move_conflicts_and_rollback();
    test_cached_queue_full_and_ready_recheck();
    test_discovery_status_and_validation();
    test_address_consistency();
    test_tx_confirm_fields_and_warning_rate();
    puts("tg_zigbee_adapter_test: PASS");
    return 0;
}
