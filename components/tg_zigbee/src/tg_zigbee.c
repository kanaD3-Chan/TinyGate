#include "tg_zigbee.h"
#include "zigbee_state.h"
#include <string.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_coexist.h"
#include "esp_zigbee.h"
#include "ezbee/zha.h"

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static tg_zigbee_status_t s_status;
static QueueHandle_t s_events;
static const char *TAG = "TG-Zigbee";
enum {
    COORDINATOR_ENDPOINT = 1,
    SDK_LOCK_MS = 20,
    MAX_DISCOVERY_ENDPOINTS = 8,
    TX_WARNING_INTERVAL_MS = 10000,
};

/* The SDK main loop dispatches callbacks under the same Zigbee SDK lock
 * acquired by lock_ready(). A synchronous callback runs under the submitting
 * caller's lock. All accesses to s_state and the TX log timer require that
 * lock. s_lock only protects status and counters. Release it before any SDK,
 * queue or logging call. */
static zb_state_t s_state;
static uint64_t s_next_tx_warning;

_Static_assert(UINTPTR_MAX >= UINT32_MAX, "SDK contexts must hold a 32-bit token");

static uint64_t now_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000);
}

static esp_err_t state_error(zb_state_result_t result)
{
    switch (result) {
    case ZB_STATE_OK: return ESP_OK;
    case ZB_STATE_UNKNOWN: return ESP_ERR_NOT_FOUND;
    case ZB_STATE_CONFLICT: return ESP_ERR_INVALID_RESPONSE;
    case ZB_STATE_FULL: return ESP_ERR_NO_MEM;
    case ZB_STATE_DUPLICATE:
    case ZB_STATE_TOKEN_EXHAUSTED: return ESP_ERR_INVALID_STATE;
    }
    return ESP_FAIL;
}

static esp_err_t identity_at(uint16_t address, uint8_t ieee[8])
{
    if (!zb_valid_address(address)) return ESP_ERR_NOT_FOUND;
    ezb_extaddr_t sdk_ieee;
    bool found = ezb_address_extended_by_short(address, &sdk_ieee) == EZB_ERR_NONE;
    ezb_extaddr_t candidate;
    esp_err_t err = state_error(zb_route_identity(&s_state, address, found ? sdk_ieee.u8 : NULL,
                                                  now_ms(), candidate.u8));
    if (err != ESP_OK) return err;

    uint16_t current_address;
    if (ezb_address_short_by_extended(&candidate, &current_address) == EZB_ERR_NONE &&
        current_address != address) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    memcpy(ieee, candidate.u8, sizeof(candidate.u8));
    return ESP_OK;
}

static esp_err_t target_identity(uint16_t address, const uint8_t expected[8])
{
    uint8_t resolved[8];
    esp_err_t err = identity_at(address, resolved);
    if (err == ESP_OK && memcmp(resolved, expected, sizeof(resolved))) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    return err;
}

static void lookup_ieee(tg_zigbee_event_t *event)
{
    identity_at(event->short_address, event->ieee_address);
}

static bool emit(tg_zigbee_event_t event)
{
    if (xQueueSend(s_events, &event, 0) == pdTRUE) return true;
    portENTER_CRITICAL(&s_lock);
    ++s_status.dropped_events;
    portEXIT_CRITICAL(&s_lock);
    return false;
}
static void record_error(int32_t error)
{
    portENTER_CRITICAL(&s_lock);
    s_status.last_error = error;
    portEXIT_CRITICAL(&s_lock);
}
static void error_event(int error)
{
    if (!error) return;
    record_error(error);
    emit((tg_zigbee_event_t){.kind=TG_ZB_ERROR, .status=error});
}
static void peer_seen(uint16_t address)
{
    portENTER_CRITICAL(&s_lock);
    s_status.peer_address = address;
    portEXIT_CRITICAL(&s_lock);
}
static void network_ready(void)
{
    uint8_t channel=ezb_nwk_get_current_channel();
    uint16_t pan=ezb_nwk_get_panid();
    portENTER_CRITICAL(&s_lock);
    s_status.ready = true;
    s_status.channel = channel;
    s_status.pan_id = pan;
    s_status.last_error = 0;
    portEXIT_CRITICAL(&s_lock);
    emit((tg_zigbee_event_t){.kind=TG_ZB_NETWORK});
}

static void discovery_error(const char *operation, const char *domain,
                            uint16_t address, uint8_t endpoint, int32_t status)
{
    ESP_LOGW(TAG, "%s %04x ep=%u %s status=%ld", operation, address, endpoint, domain,
             (long)status);
    emit((tg_zigbee_event_t){.kind=TG_ZB_ERROR, .short_address=address,
                             .endpoint=endpoint, .status=status});
}

static bool discovery_response_ok(const char *operation, uint16_t address, uint8_t endpoint,
                                  int32_t sdk_error, bool has_response, uint8_t status)
{
    if (sdk_error) {
        discovery_error(operation, "SDK", address, endpoint, sdk_error);
    } else if (!has_response) {
        discovery_error(operation, "local", address, endpoint, ESP_ERR_INVALID_RESPONSE);
    } else if (status) {
        discovery_error(operation, "ZDO", address, endpoint, status);
    } else {
        return true;
    }
    return false;
}

static void descriptor_result(const ezb_zdo_simple_desc_req_result_t *result, void *ctx)
{
    uintptr_t context = (uintptr_t)ctx;
    uint16_t address = (uint16_t)(context >> 8);
    uint8_t endpoint = (uint8_t)context;
    const char *operation = "Simple Descriptor";
    int32_t error = result ? result->error : 0;
    const ezb_zdp_simple_desc_rsp_field_t *rsp = result && !error ? result->rsp : NULL;
    if (!discovery_response_ok(operation, address, endpoint, error, rsp != NULL,
                               rsp ? rsp->status : 0)) return;

    const ezb_af_simple_desc_t *d = &rsp->desc;
    unsigned clusters = (unsigned)d->app_input_cluster_count + d->app_output_cluster_count;
    /* Eight fixed wire bytes, including both cluster counts, plus 2 per ID.
     * The SDK owns the parsed list and its backing storage. */
    if (rsp->nwk_addr_of_interest != address || !zb_valid_endpoint(d->ep_id) ||
        d->ep_id != endpoint || rsp->length < 8 + 2 * clusters ||
        (clusters && !d->app_cluster_list)) {
        discovery_error(operation, "local", address, endpoint, ESP_ERR_INVALID_RESPONSE);
        return;
    }
    tg_zigbee_event_t event = {.kind=TG_ZB_ENDPOINT, .short_address=address,
                               .endpoint=endpoint, .profile=d->app_profile_id};
    lookup_ieee(&event);
    for (unsigned i = 0; i < d->app_input_cluster_count; ++i) {
        event.cluster = d->app_cluster_list[i];
        emit(event);
    }
}

static void endpoints_result(const ezb_zdo_active_ep_req_result_t *result, void *ctx)
{
    uint16_t address = (uint16_t)(uintptr_t)ctx;
    const char *operation = "Active Endpoints";
    int32_t error = result ? result->error : 0;
    const ezb_zdp_active_ep_rsp_field_t *rsp = result && !error ? result->rsp : NULL;
    if (!discovery_response_ok(operation, address, 0, error, rsp != NULL,
                               rsp ? rsp->status : 0)) return;
    if (rsp->nwk_addr_of_interest != address || (rsp->active_ep_count && !rsp->active_ep_list)) {
        discovery_error(operation, "local", address, 0, ESP_ERR_INVALID_RESPONSE);
        return;
    }

    uint8_t endpoints[MAX_DISCOVERY_ENDPOINTS];
    size_t count = 0;
    for (unsigned i = 0; i < rsp->active_ep_count; ++i) {
        uint8_t endpoint = rsp->active_ep_list[i];
        if (!zb_valid_endpoint(endpoint) || memchr(endpoints, endpoint, count)) continue;
        if (count == MAX_DISCOVERY_ENDPOINTS) {
            ESP_LOGW(TAG, "Limiting discovery of %04x to %d endpoints", address, MAX_DISCOVERY_ENDPOINTS);
            break;
        }
        endpoints[count++] = endpoint;
        uintptr_t context = ((uintptr_t)address << 8) | endpoint;
        ezb_zdo_simple_desc_req_t req = {
            .dst_nwk_addr=address, .field={.nwk_addr_of_interest=address, .endpoint=endpoint},
            .cb=descriptor_result, .user_ctx=(void *)context,
        };
        ezb_err_t submitted = ezb_zdo_simple_desc_req(&req);
        if (submitted) {
            record_error(submitted);
            discovery_error("Simple Descriptor submit", "SDK", address, endpoint, submitted);
        }
    }
}
static ezb_err_t discover_locked(uint16_t address)
{
    ezb_zdo_active_ep_req_t req = {
        .dst_nwk_addr=address, .field={.nwk_addr_of_interest=address},
        .cb=endpoints_result, .user_ctx=(void *)(uintptr_t)address,
    };
    return ezb_zdo_active_ep_req(&req);
}

static bool sdk_mapping_conflicts(uint16_t address, const ezb_extaddr_t *ieee)
{
    ezb_extaddr_t sdk_ieee;
    uint16_t sdk_address;
    return (ezb_address_extended_by_short(address, &sdk_ieee) == EZB_ERR_NONE &&
            memcmp(sdk_ieee.u8, ieee->u8, sizeof(sdk_ieee.u8))) ||
           (ezb_address_short_by_extended(ieee, &sdk_address) == EZB_ERR_NONE &&
            sdk_address != address);
}

static void identity_result(const ezb_zdo_ieee_addr_req_result_t *result, void *ctx)
{
    uint64_t now = now_ms();
    zb_identity_query_t query;
    if (!zb_query_take(&s_state, (uint32_t)(uintptr_t)ctx, now, &query)) return;

    tg_zigbee_event_t event = {.kind=TG_ZB_IDENTITY, .short_address=query.address};
    if (result && result->error) {
        event.status = result->error;
    } else if (!result || !result->rsp) {
        event.status = ESP_FAIL;
    } else if (result->rsp->status) {
        event.status = result->rsp->status;
    } else {
        const ezb_extaddr_t *ieee = &result->rsp->ieee_addr_remote_dev;
        if (result->rsp->nwk_addr_remote_dev != query.address || !zb_valid_ieee(ieee->u8) ||
            sdk_mapping_conflicts(query.address, ieee) ||
            !zb_query_accept(&s_state, &query, ieee->u8, now)) {
            event.status = ESP_ERR_INVALID_RESPONSE;
        } else {
            memcpy(event.ieee_address, ieee->u8, sizeof(event.ieee_address));
        }
    }
    emit(event);
}

static bool app_signal(const ezb_app_signal_t *signal)
{
    ezb_app_signal_type_t type = ezb_app_signal_get_type(signal);
    const void *params = ezb_app_signal_get_params(signal);
    switch (type) {
    case EZB_ZDO_SIGNAL_SKIP_STARTUP:
        error_event(ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_INITIALIZATION));
        break;
    case EZB_BDB_SIGNAL_DEVICE_FIRST_START:
    case EZB_BDB_SIGNAL_DEVICE_REBOOT:
        if (params && *(ezb_bdb_comm_status_t *)params == EZB_BDB_STATUS_SUCCESS) {
            if (ezb_bdb_is_factory_new())
                error_event(ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_NETWORK_FORMATION));
            else network_ready();
        } else error_event(params ? *(ezb_bdb_comm_status_t *)params : ESP_FAIL);
        break;
    case EZB_BDB_SIGNAL_FORMATION:
        if (params && *(ezb_bdb_comm_status_t *)params == EZB_BDB_STATUS_SUCCESS) network_ready();
        else error_event(params ? *(ezb_bdb_comm_status_t *)params : ESP_FAIL);
        break;
    case EZB_NWK_SIGNAL_PERMIT_JOIN_STATUS:
        portENTER_CRITICAL(&s_lock);
        s_status.join_open = params && *(uint8_t *)params != 0;
        portEXIT_CRITICAL(&s_lock);
        ESP_LOGI(TAG, "permit join status: %u", params ? *(uint8_t *)params : 0);
        break;
    case EZB_ZDO_SIGNAL_DEVICE_ANNCE: {
        const ezb_zdo_signal_device_annce_params_t *p = params;
        if (!p) break;
        tg_zigbee_event_t event = {.kind=TG_ZB_JOIN, .short_address=p->short_addr};
        memcpy(event.ieee_address, p->device_addr.u8, 8);
        zb_route_remember(&s_state, event.short_address, event.ieee_address, now_ms());
        peer_seen(p->short_addr);
        emit(event);
        break;
    }
    case EZB_ZDO_SIGNAL_LEAVE_INDICATION: {
        const ezb_zdo_signal_leave_indication_params_t *p = params;
        if (!p) break;
        tg_zigbee_event_t event = {.kind=TG_ZB_LEAVE, .short_address=p->short_addr};
        memcpy(event.ieee_address, p->device_addr.u8, 8);
        zb_route_leave(&s_state, event.short_address, event.ieee_address);
        portENTER_CRITICAL(&s_lock);
        if (s_status.peer_address == p->short_addr) s_status.peer_address = 0xffff;
        portEXIT_CRITICAL(&s_lock);
        emit(event);
        break;
    }
    default: break;
    }
    return true;
}

static tg_zigbee_event_t from_header(uint8_t kind, const ezb_zcl_cmd_hdr_t *h)
{
    tg_zigbee_event_t event = {.kind=kind, .short_address=0xffff};
    if (h) {
        if (h->src_addr.addr_mode == EZB_ADDR_MODE_SHORT) {
            event.short_address=h->src_addr.u.short_addr;
            lookup_ieee(&event);
        } else if (h->src_addr.addr_mode == EZB_ADDR_MODE_EXT) {
            const ezb_extaddr_t *ieee = &h->src_addr.u.extended_addr;
            memcpy(event.ieee_address, ieee->u8, sizeof(event.ieee_address));
            uint16_t address;
            if (ezb_address_short_by_extended(ieee, &address) == EZB_ERR_NONE &&
                zb_valid_address(address) && target_identity(address, ieee->u8) == ESP_OK) {
                event.short_address = address;
            }
        }
        event.endpoint=h->src_ep;
        event.cluster=h->cluster_id;
        event.profile=h->profile_id;
        event.manufacturer=h->manuf_code;
        event.tsn=h->tsn;
    }
    return event;
}
static void attribute_event(const ezb_zcl_cmd_hdr_t *h, uint16_t attribute,
                            uint8_t type, const void *value, uint8_t status, bool report)
{
    if (!h) return;
    tg_zigbee_event_t event=from_header(TG_ZB_ATTRIBUTE, h);
    event.attribute=attribute;
    event.status=status;
    event.is_report=report;
    event.value_type=type;
    if (!status && value) {
        uint16_t size = ezb_zcl_get_attr_value_size(type, value);
        if (size > 0) {
            bool truncated = size > sizeof(event.value);
            event.value_len = truncated ? sizeof(event.value) : size;
            event.value_status = truncated ? TG_ZB_VALUE_TRUNCATED : TG_ZB_VALUE_COMPLETE;
            memcpy(event.value, value, event.value_len);
        }
    }
    if (zb_valid_address(event.short_address)) peer_seen(event.short_address);
    emit(event);
}
static void zcl_action(ezb_zcl_core_action_callback_id_t id, void *message)
{
    if (!message) return;
    if (id == EZB_ZCL_CORE_REPORT_ATTR_CB_ID) {
        ezb_zcl_cmd_report_attr_message_t *m=message;
        for (ezb_zcl_report_attr_variable_t *v=m->in.variables; v; v=v->next)
            attribute_event(m->in.header,v->attr_id,v->attr_type,v->attr_value,0,true);
    } else if (id == EZB_ZCL_CORE_READ_ATTR_RSP_CB_ID) {
        ezb_zcl_cmd_read_attr_rsp_message_t *m=message;
        for (ezb_zcl_read_attr_rsp_variable_t *v=m->in.variables; v; v=v->next)
            attribute_event(m->in.header,v->attr_id,v->attr_type,v->attr_value,v->status,false);
    } else if (id == EZB_ZCL_CORE_DEFAULT_RSP_CB_ID) {
        ezb_zcl_cmd_default_rsp_message_t *m=message;
        tg_zigbee_event_t event=from_header(TG_ZB_DEFAULT_RESPONSE,m->in.header);
        event.status=m->in.status_code;
        event.command=m->in.rsp_to_cmd;
        emit(event);
    } else if (id == EZB_ZCL_CORE_CONFIG_REPORT_RSP_CB_ID) {
        ezb_zcl_cmd_config_report_rsp_message_t *m=message;
        for (ezb_zcl_config_report_rsp_variable_t *v=m->in.variables; v; v=v->next) {
            tg_zigbee_event_t event=from_header(TG_ZB_REPORT_CONFIG,m->in.header);
            event.attribute=v->attr_id; event.status=v->status;
            emit(event);
        }
    }
}
static void tx_confirm(ezb_af_user_cnf_t *cnf, void *ctx)
{
    uint32_t id = (uint32_t)(uintptr_t)ctx;
    bool has_short = cnf && cnf->dst_addr.addr_mode == EZB_ADDR_MODE_SHORT;
    uint16_t address = has_short ? cnf->dst_addr.u.short_addr : 0xffff;
    if (!has_short || !zb_valid_address(address) || !zb_valid_endpoint(cnf->dst_ep)) {
        uint64_t now = now_ms();
        if (now >= s_next_tx_warning) {
            s_next_tx_warning = now + TX_WARNING_INTERVAL_MS;
            if (cnf) {
                ESP_LOGW(TAG, "TX confirm req=%lu mode=%u dst=%04x ep=%u cluster=%04x tsn=%u status=%u",
                         (unsigned long)id, cnf->dst_addr.addr_mode, address, cnf->dst_ep,
                         cnf->cluster_id, cnf->tsn, cnf->status);
            } else {
                ESP_LOGW(TAG, "Missing TX confirm req=%lu", (unsigned long)id);
            }
        }
    }
    if (!cnf) return;

    tg_zigbee_event_t event = {.kind=TG_ZB_TX_CONFIRM, .request_id=id,
        .short_address=address, .endpoint=cnf->dst_ep, .profile=cnf->profile_id,
        .cluster=cnf->cluster_id, .tsn=cnf->tsn, .status=cnf->status};
    if (cnf->dst_addr.addr_mode == EZB_ADDR_MODE_EXT) {
        memcpy(event.ieee_address, cnf->dst_addr.u.extended_addr.u8, sizeof(event.ieee_address));
    }
    emit(event);
}

static void stack_task(void *arg)
{
    (void)arg;
    esp_zigbee_config_t config = {
        .device_config={.device_type=EZB_NWK_DEVICE_TYPE_COORDINATOR, .zczr_config={.max_children=10}},
        .platform_config={.storage_partition_name="zb_nvs", .radio_config={.radio_mode=ESP_ZIGBEE_RADIO_MODE_NATIVE}},
    };
    esp_err_t err=esp_zigbee_init(&config);
    if (err) goto fail;
#if CONFIG_ESP_COEX_SW_COEXIST_ENABLE && CONFIG_SOC_WIFI_SUPPORTED && CONFIG_SOC_IEEE802154_SUPPORTED
    /* The config switch alone does not enable Wi-Fi/802.15.4 arbitration.
     * Match the IDF Zigbee gateway's runtime opt-in before Wi-Fi can start. */
    err=esp_coex_wifi_i154_enable();
    if (err) goto fail;
    ESP_LOGI(TAG,"Wi-Fi/802.15.4 coexistence enabled");
#endif
    ezb_aps_secur_enable_distributed_security(false);
    if ((err=esp_zigbee_err_to_esp(ezb_bdb_set_primary_channel_set(1UL << CONFIG_TG_ZIGBEE_CHANNEL)))) goto fail;
    if ((err=esp_zigbee_err_to_esp(ezb_bdb_set_secondary_channel_set(0)))) goto fail;
    if ((err=esp_zigbee_err_to_esp(ezb_app_signal_add_handler(app_signal)))) goto fail;
    ezb_af_device_desc_t device=ezb_af_create_device_desc();
    ezb_zha_on_off_switch_config_t switch_config=EZB_ZHA_ON_OFF_SWITCH_CONFIG();
    ezb_af_ep_desc_t endpoint=ezb_zha_create_on_off_switch(COORDINATOR_ENDPOINT,&switch_config);
    if (!device || !endpoint) { err=ESP_ERR_NO_MEM; goto fail; }
    ezb_zcl_cluster_desc_t temperature=ezb_zcl_temperature_measurement_create_cluster_desc(NULL,EZB_ZCL_CLUSTER_CLIENT);
    if (!temperature) { err=ESP_ERR_NO_MEM; goto fail; }
    if ((err=esp_zigbee_err_to_esp(ezb_af_endpoint_add_cluster_desc(endpoint,temperature)))) goto fail;
    /* Illuminance client role so the coordinator can bind, configure reporting
     * and receive 0x0400 reports from the TG-LIGHT-01 node. */
    ezb_zcl_cluster_desc_t illuminance=ezb_zcl_illuminance_measurement_create_cluster_desc(NULL,EZB_ZCL_CLUSTER_CLIENT);
    if (!illuminance) { err=ESP_ERR_NO_MEM; goto fail; }
    if ((err=esp_zigbee_err_to_esp(ezb_af_endpoint_add_cluster_desc(endpoint,illuminance)))) goto fail;
    ezb_zcl_cluster_desc_t humidity=ezb_zcl_rel_humidity_measurement_create_cluster_desc(NULL,EZB_ZCL_CLUSTER_CLIENT);
    if (!humidity) { err=ESP_ERR_NO_MEM; goto fail; }
    if ((err=esp_zigbee_err_to_esp(ezb_af_endpoint_add_cluster_desc(endpoint,humidity)))) goto fail;
    if ((err=esp_zigbee_err_to_esp(ezb_af_device_add_endpoint_desc(device,endpoint)))) goto fail;
    if ((err=esp_zigbee_err_to_esp(ezb_af_device_desc_register(device)))) goto fail;
    ezb_zcl_core_action_handler_register(zcl_action);
    if ((err=esp_zigbee_start(false))) goto fail;
    err=esp_zigbee_launch_mainloop();
fail:
    portENTER_CRITICAL(&s_lock);
    s_status.ready=false;
    portEXIT_CRITICAL(&s_lock);
    error_event(err ? err : ESP_FAIL);
    ESP_LOGE(TAG,"Stack stopped/error: %d; reboot required",err);
    vTaskDelete(NULL);
}

esp_err_t tg_zigbee_init(void)
{
    if (s_events) return ESP_ERR_INVALID_STATE;
    esp_err_t err=nvs_flash_init_partition("zb_nvs");
    if (err) return err; /* Never erase settings implicitly. */
    s_events=xQueueCreate(32,sizeof(tg_zigbee_event_t));
    if (!s_events) return ESP_ERR_NO_MEM;
    portENTER_CRITICAL(&s_lock);
    s_status=(tg_zigbee_status_t){.started=true,.peer_address=0xffff};
    portEXIT_CRITICAL(&s_lock);
    if (xTaskCreate(stack_task,"tg_zigbee",6144,NULL,5,NULL) != pdPASS) {
        vQueueDelete(s_events);
        s_events=NULL;
        portENTER_CRITICAL(&s_lock);
        s_status.started=false;
        portEXIT_CRITICAL(&s_lock);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
esp_err_t tg_zigbee_get_status(tg_zigbee_status_t *status)
{
    if (!status) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&s_lock); *status=s_status; portEXIT_CRITICAL(&s_lock);
    return ESP_OK;
}
esp_err_t tg_zigbee_poll_event(tg_zigbee_event_t *event)
{
    if (!event) return ESP_ERR_INVALID_ARG;
    if (!s_events) return ESP_ERR_INVALID_STATE;
    return xQueueReceive(s_events,event,0) == pdTRUE ? ESP_OK : ESP_ERR_NOT_FOUND;
}
static bool is_ready(void)
{
    portENTER_CRITICAL(&s_lock);
    bool ready = s_status.ready;
    portEXIT_CRITICAL(&s_lock);
    return ready;
}

static esp_err_t lock_ready(void)
{
    if (!is_ready()) return ESP_ERR_INVALID_STATE;
    if (!esp_zigbee_lock_acquire(pdMS_TO_TICKS(SDK_LOCK_MS))) return ESP_ERR_TIMEOUT;
    if (!is_ready()) {
        esp_zigbee_lock_release();
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}
esp_err_t tg_zigbee_permit_join(uint8_t seconds)
{
    if (seconds == 255) return ESP_ERR_INVALID_ARG;
    esp_err_t err=lock_ready(); if (err) return err;
    err=esp_zigbee_err_to_esp(ezb_bdb_open_network(seconds));
    esp_zigbee_lock_release(); return err;
}
esp_err_t tg_zigbee_discover(uint16_t address)
{
    if (!zb_valid_address(address)) return ESP_ERR_INVALID_ARG;
    esp_err_t err=lock_ready(); if (err) return err;
    err=esp_zigbee_err_to_esp(discover_locked(address));
    esp_zigbee_lock_release(); return err;
}

esp_err_t tg_zigbee_resolve(uint16_t address)
{
    if (!zb_valid_address(address)) return ESP_ERR_INVALID_ARG;
    esp_err_t err = lock_ready();
    if (err) return err;
    tg_zigbee_event_t event = {.kind=TG_ZB_IDENTITY, .short_address=address};
    if (identity_at(address, event.ieee_address) == ESP_OK) {
        err = emit(event) ? ESP_OK : ESP_ERR_NO_MEM;
    } else {
        uint32_t token;
        err = state_error(zb_query_begin(&s_state, address, now_ms(), &token));
        if (err == ESP_OK) {
            ezb_zdo_ieee_addr_req_t req = {
                .dst_nwk_addr=address,
                .field={.nwk_addr_of_interest=address, .request_type=ZDO_ADDR_REQUEST_TYPE_SINGLE_DEVICE},
                .cb=identity_result, .user_ctx=(void *)(uintptr_t)token,
            };
            err = esp_zigbee_err_to_esp(ezb_zdo_ieee_addr_req(&req));
            if (err != ESP_OK) zb_query_take(&s_state, token, now_ms(), NULL);
        }
    }
    esp_zigbee_lock_release();
    return err;
}

static bool valid_target(uint16_t address,uint8_t ep,uint32_t id)
{
    return zb_valid_address(address) && zb_valid_endpoint(ep) && id;
}

esp_err_t tg_zigbee_address_for(const uint8_t ieee_address[8], uint16_t *address)
{
    if (!ieee_address || !address || !zb_valid_ieee(ieee_address)) return ESP_ERR_INVALID_ARG;
    esp_err_t err = lock_ready();
    if (err) return err;

    ezb_extaddr_t ieee;
    memcpy(ieee.u8, ieee_address, sizeof(ieee.u8));
    uint16_t candidate;
    err = esp_zigbee_err_to_esp(ezb_address_short_by_extended(&ieee, &candidate));
    if (err == ESP_OK) {
        ezb_extaddr_t reverse;
        if (!zb_valid_address(candidate) ||
            ezb_address_extended_by_short(candidate, &reverse) != EZB_ERR_NONE ||
            memcmp(reverse.u8, ieee.u8, sizeof(ieee.u8))) {
            err = ESP_ERR_INVALID_RESPONSE;
        } else {
            err = state_error(zb_route_identity(&s_state, candidate, reverse.u8, now_ms(), ieee.u8));
        }
        if (err == ESP_OK) *address = candidate;
    }
    esp_zigbee_lock_release();
    return err;
}
static ezb_zcl_cmd_ctrl_t control(uint16_t address,uint8_t ep,uint16_t cluster,uint32_t id)
{
    return (ezb_zcl_cmd_ctrl_t){.dst_addr={.addr_mode=EZB_ADDR_MODE_SHORT,.u.short_addr=address},
        .dst_ep=ep,.src_ep=COORDINATOR_ENDPOINT,.cluster_id=cluster,.manuf_code=EZB_ZCL_STD_MANUF_CODE,
        .cnf_ctx={.cb=tx_confirm,.user_ctx=(void *)(uintptr_t)id}};
}
esp_err_t tg_zigbee_read_attribute(uint16_t address,uint8_t ep,uint16_t cluster,uint16_t attribute,uint32_t id)
{
    if (!valid_target(address,ep,id)) return ESP_ERR_INVALID_ARG;
    esp_err_t err=lock_ready(); if (err) return err;
    ezb_zcl_read_attr_cmd_t req={.cmd_ctrl=control(address,ep,cluster,id),
        .payload={.attr_number=1,.attr_field=&attribute}};
    err=esp_zigbee_err_to_esp(ezb_zcl_read_attr_cmd_req(&req));
    esp_zigbee_lock_release(); return err;
}
esp_err_t tg_zigbee_send_onoff(uint16_t address,const uint8_t ieee_address[8],
                              uint8_t ep,uint8_t command,uint32_t id)
{
    if (!valid_target(address,ep,id) || !ieee_address || command > 2) return ESP_ERR_INVALID_ARG;
    esp_err_t err=lock_ready(); if (err) return err;
    err = target_identity(address, ieee_address);
    if (err != ESP_OK) {
        esp_zigbee_lock_release();
        return err;
    }
    ezb_zcl_on_off_cmd_t req={.cmd_ctrl={
        .dst_addr={.addr_mode=EZB_ADDR_MODE_SHORT,.u.short_addr=address},
        .src_ep=COORDINATOR_ENDPOINT,.dst_ep=ep,
        .cnf_ctx={.cb=tx_confirm,.user_ctx=(void *)(uintptr_t)id}}};
    ezb_err_t result=command == 0 ? ezb_zcl_on_off_off_cmd_req(&req) :
        command == 1 ? ezb_zcl_on_off_on_cmd_req(&req) : ezb_zcl_on_off_toggle_cmd_req(&req);
    esp_zigbee_lock_release(); return esp_zigbee_err_to_esp(result);
}

static void bind_result(const ezb_zdp_bind_req_result_t *result, void *ctx)
{
    zb_bind_target_t target;
    if (!zb_bind_take(&s_state, (uint32_t)(uintptr_t)ctx, now_ms(), &target)) return;

    tg_zigbee_event_t event = {.kind=TG_ZB_BIND, .request_id=target.request_id,
        .short_address=target.address, .endpoint=target.endpoint, .cluster=target.cluster,
        .status=ESP_FAIL};
    memcpy(event.ieee_address, target.ieee, sizeof(event.ieee_address));
    if (result && result->error) {
        event.status = result->error;
    } else if (result && result->rsp) {
        event.status = result->rsp->status;
    }
    emit(event);
}

esp_err_t tg_zigbee_bind(uint16_t address,const uint8_t ieee_address[8],uint8_t ep,uint16_t cluster,uint32_t id)
{
    if (!valid_target(address,ep,id) || !ieee_address) return ESP_ERR_INVALID_ARG;
    esp_err_t err = lock_ready();
    if (err) return err;

    err = target_identity(address, ieee_address);
    uint32_t token;
    if (err == ESP_OK) {
        zb_bind_target_t target = {.request_id=id, .address=address, .endpoint=ep, .cluster=cluster};
        memcpy(target.ieee, ieee_address, sizeof(target.ieee));
        err = state_error(zb_bind_begin(&s_state, &target, now_ms(), &token));
    }
    if (err != ESP_OK) {
        esp_zigbee_lock_release();
        return err;
    }

    ezb_zdo_bind_req_t req = {
        .dst_nwk_addr=address,
        .field={.src_ep=ep, .cluster_id=cluster,
            .dst_addr_mode=EZB_ADDR_MODE_EXT, .dst_ep=COORDINATOR_ENDPOINT},
        .cb=bind_result, .user_ctx=(void *)(uintptr_t)token,
    };
    memcpy(req.field.src_addr.u8, ieee_address, sizeof(req.field.src_addr.u8));
    ezb_nwk_get_extended_address(&req.field.dst_addr.extended_addr);
    err = esp_zigbee_err_to_esp(ezb_zdo_bind_req(&req));
    if (err != ESP_OK) zb_bind_take(&s_state, token, now_ms(), NULL);
    esp_zigbee_lock_release();
    return err;
}

esp_err_t tg_zigbee_configure_reporting(uint16_t address,uint8_t ep,uint16_t cluster,
                                       const tg_zigbee_reporting_t *config,uint32_t id)
{
    if (!valid_target(address,ep,id) || !config) return ESP_ERR_INVALID_ARG;
    ezb_zcl_config_report_record_t record = {
        .direction=EZB_ZCL_REPORTING_SEND, .attr_id=config->attribute,
        .client={.attr_type=config->value_type, .min_interval=config->min_interval_s,
                 .max_interval=config->max_interval_s},
    };
    if (ezb_zcl_attr_type_is_analog(config->value_type)) {
        uint16_t size = ezb_zcl_get_attr_value_size(config->value_type, config->change);
        if (!size || size != config->change_len || size > sizeof(config->change) ||
            size > sizeof(record.client.reportable_change)) return ESP_ERR_INVALID_ARG;
        memcpy(&record.client.reportable_change, config->change, size);
    } else if (config->change_len) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err=lock_ready(); if (err) return err;
    ezb_zcl_config_report_cmd_t req={.cmd_ctrl=control(address,ep,cluster,id),
        .payload={.record_number=1,.record_field=&record}};
    err=esp_zigbee_err_to_esp(ezb_zcl_config_report_cmd_req(&req));
    esp_zigbee_lock_release(); return err;
}
