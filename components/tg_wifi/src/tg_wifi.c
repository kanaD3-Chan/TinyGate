#include "tg_wifi.h"
#include "wifi_internal.h"

#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#define SCAN_TIMEOUT_MS 10000
#define DISCONNECT_TIMEOUT_MS 2000
#define EVENT_DRAIN_TIMEOUT_MS 250

static const char *TAG = "tg_wifi";
static ESP_EVENT_DEFINE_BASE(TG_WIFI_DRAIN_EVENT);

typedef struct {
    esp_netif_t *netif;
    bool needs_detach;
} wifi_netif_t;

typedef enum { RADIO_STOPPED, RADIO_START_UNCERTAIN, RADIO_STARTED } radio_state_t;
typedef enum {
    SCAN_IDLE, SCAN_PREPARING, SCAN_PENDING, SCAN_COMPLETE, SCAN_READING, SCAN_DRAINING,
} scan_state_t;
typedef enum { DISCONNECT_IDLE, DISCONNECT_SUBMITTING, DISCONNECT_PENDING } disconnect_state_t;

/* The application task owns these resources. Only the default event loop calls on_event. */
static wifi_netif_t s_sta, s_ap;
static esp_event_handler_instance_t s_wifi_handler, s_ip_handler, s_drain_handler;
static bool s_wifi_inited, s_blocked, s_stop_needs_drain;
static radio_state_t s_radio;
static wifi_mode_t s_mode;
static uint32_t s_drain_request;

/* Shared snapshot and event state. No SDK calls while holding this lock. */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static tg_wifi_status_t s_status;
static uint32_t s_drain_completed, s_sta_attempt;
static uint8_t s_sta_ssid[32], s_sta_ssid_length, s_sta_bssid[6];
static bool s_ap_expected;
static bool s_station_end_pending;
static uint16_t s_station_end_reason;
static scan_state_t s_scan;
static bool s_scan_id_valid;
static uint8_t s_last_scan_id;
static uint32_t s_scan_result;
static TickType_t s_scan_started_at, s_disconnect_started_at;
static disconnect_state_t s_disconnect;

/* The owner harvests the RSSI-sorted list outside the event task and converts
 * individual records at the ABI boundary. There is only one result buffer. */
static wifi_ap_record_t s_scan_records[TG_WIFI_MAX_APS];

static bool expired(TickType_t now, TickType_t since, uint32_t milliseconds)
{
    return (TickType_t)(now - since) >= pdMS_TO_TICKS(milliseconds);
}

static void clear_ip(void)
{
    s_status.has_ip = false;
    memset(s_status.ipv4, 0, sizeof(s_status.ipv4));
}

static void clear_link(void)
{
    s_status.connecting = false;
    s_status.associated = false;
    s_status.rssi = 0;
    clear_ip();
}

static void end_station(uint16_t reason)
{
    clear_link();
    s_station_end_pending = false;
    s_disconnect = DISCONNECT_IDLE;
    s_status.disconnecting = false;
    s_status.disconnect_reason = reason;
    ++s_sta_attempt;
}

static void end_ap(void)
{
    s_ap_expected = false;
    s_status.ap_active = false;
    s_status.ap_clients = 0;
}

static void finish_scan(esp_err_t err, uint16_t total, uint16_t stored)
{
    s_scan = SCAN_IDLE;
    s_status.scanning = false;
    s_status.scan_ready = true;
    s_status.total_aps = total;
    s_status.stored_aps = stored;
    s_status.last_error = err;
    ++s_status.generation;
}

static esp_err_t record_error(esp_err_t err)
{
    portENTER_CRITICAL(&s_lock);
    s_status.last_error = err;
    ++s_status.generation;
    portEXIT_CRITICAL(&s_lock);
    return err;
}

static void block_operations(esp_err_t err)
{
    s_blocked = true;
    portENTER_CRITICAL(&s_lock);
    s_status.initialized = false;
    end_station(0);
    end_ap();
    if (s_scan != SCAN_IDLE) finish_scan(err, 0, 0);
    else {
        s_status.last_error = err;
        ++s_status.generation;
    }
    portEXIT_CRITICAL(&s_lock);
}

bool tg_wifi_credentials_writable(void)
{
    return !s_blocked;
}

static void on_drain(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)id;
    portENTER_CRITICAL(&s_lock);
    s_drain_completed = *(const uint32_t *)data;
    portEXIT_CRITICAL(&s_lock);
}

/* Called only by the application owner. Stop/cancel first, then drain the queued
 * SDK events before reusing the untagged event stream or detaching a netif. */
static esp_err_t drain_events(void)
{
    uint32_t request = ++s_drain_request;
    esp_err_t err = esp_event_post(TG_WIFI_DRAIN_EVENT, 0, &request, sizeof(request), 0);
    if (err != ESP_OK) return err;

    TickType_t start = xTaskGetTickCount();
    for (;;) {
        portENTER_CRITICAL(&s_lock);
        bool done = s_drain_completed == request;
        portEXIT_CRITICAL(&s_lock);
        if (done) return ESP_OK;
        if (expired(xTaskGetTickCount(), start, EVENT_DRAIN_TIMEOUT_MS)) return ESP_ERR_TIMEOUT;
        vTaskDelay(1);
    }
}

static void on_scan_done(const wifi_event_sta_scan_done_t *done)
{
    portENTER_CRITICAL(&s_lock);
    bool read = s_status.initialized && s_scan == SCAN_PENDING &&
                (!s_scan_id_valid || s_last_scan_id != done->scan_id);
    if (read || s_scan == SCAN_DRAINING) {
        s_scan_id_valid = true;
        s_last_scan_id = done->scan_id;
    }
    if (read) {
        s_scan_result = done->status;
        s_scan = SCAN_COMPLETE;
    }
    portEXIT_CRITICAL(&s_lock);
}

static void read_scan(uint32_t result)
{
    uint16_t total = 0, stored = TG_WIFI_MAX_APS;
    esp_err_t err = result == 0 ? esp_wifi_scan_get_ap_num(&total) : ESP_FAIL;
    if (err == ESP_OK && total != 0) {
        err = esp_wifi_scan_get_ap_records(&stored, s_scan_records);
    } else stored = 0;

    if (err != ESP_OK || total == 0) {
        // A successful bulk read consumes the entire list. Free it on all other paths.
        esp_err_t cleanup = esp_wifi_clear_ap_list();
        if (err == ESP_OK) err = cleanup;
    }

    portENTER_CRITICAL(&s_lock);
    if (s_status.initialized && s_scan == SCAN_READING) {
        finish_scan(err, total, err == ESP_OK ? stored : 0);
    }
    portEXIT_CRITICAL(&s_lock);
}

static void on_station_link(int32_t id, const void *data)
{
    portENTER_CRITICAL(&s_lock);
    bool active = s_status.initialized &&
                  (s_status.connecting || s_status.associated || s_status.disconnecting);
    if (!active) {
        portEXIT_CRITICAL(&s_lock);
        return;
    }
    if (id == WIFI_EVENT_STA_CONNECTED) {
        const wifi_event_sta_connected_t *event = data;
        if (s_status.connecting && s_disconnect != DISCONNECT_PENDING &&
            event->ssid_len == s_sta_ssid_length &&
            memcmp(event->ssid, s_sta_ssid, s_sta_ssid_length) == 0) {
            memcpy(s_sta_bssid, event->bssid, sizeof(s_sta_bssid));
            s_status.connecting = false;
            s_status.associated = true;
            s_station_end_pending = false;
            s_status.disconnect_reason = 0;
            ++s_status.generation;
        }
    } else {
        const wifi_event_sta_disconnected_t *event = data;
        bool ssid_matches = event->ssid_len == 0 ||
                            (event->ssid_len == s_sta_ssid_length &&
                             memcmp(event->ssid, s_sta_ssid, s_sta_ssid_length) == 0);
        static const uint8_t unknown_bssid[6];
        bool bssid_matches = !s_status.associated ||
                             memcmp(event->bssid, unknown_bssid, sizeof(s_sta_bssid)) == 0 ||
                             memcmp(event->bssid, s_sta_bssid, sizeof(s_sta_bssid)) == 0;
        // A local leave queued by the previous attempt cannot terminate a new connect.
        bool previous_leave = s_status.connecting && s_disconnect == DISCONNECT_IDLE &&
                              event->reason == WIFI_REASON_ASSOC_LEAVE;
        if (ssid_matches && bssid_matches && !previous_leave) {
            s_station_end_pending = true;
            s_station_end_reason = event->reason;
        }
    }
    portEXIT_CRITICAL(&s_lock);
}

static void service_station(void)
{
    portENTER_CRITICAL(&s_lock);
    bool pending = s_station_end_pending;
    uint16_t reason = s_station_end_reason;
    uint32_t attempt = s_sta_attempt;
    bool associated = s_status.associated;
    s_station_end_pending = false;
    portEXIT_CRITICAL(&s_lock);
    if (!pending) return;

    // Wi-Fi IOCTLs can wait for the driver task, which also posts to the event loop.
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_ERR_WIFI_NOT_CONNECT) return;
    portENTER_CRITICAL(&s_lock);
    if (attempt == s_sta_attempt && associated == s_status.associated) {
        end_station(reason);
        ++s_status.generation;
    }
    portEXIT_CRITICAL(&s_lock);
}

static void on_station_ip(int32_t id, const ip_event_got_ip_t *event)
{
    if (event->esp_netif != s_sta.netif) return;
    portENTER_CRITICAL(&s_lock);
    bool eligible = s_status.initialized && s_status.associated &&
                    s_disconnect != DISCONNECT_PENDING;
    uint32_t attempt = s_sta_attempt;
    portEXIT_CRITICAL(&s_lock);
    if (!eligible) return;

    esp_netif_ip_info_t live_ip = {0};
    if (esp_netif_is_netif_up(s_sta.netif) &&
        esp_netif_get_ip_info(s_sta.netif, &live_ip) != ESP_OK) return;

    portENTER_CRITICAL(&s_lock);
    if (s_status.initialized && s_status.associated && attempt == s_sta_attempt &&
        s_disconnect != DISCONNECT_PENDING) {
        if (id == IP_EVENT_STA_GOT_IP && live_ip.ip.addr != 0 &&
            live_ip.ip.addr == event->ip_info.ip.addr &&
            (!s_status.has_ip || memcmp(s_status.ipv4, &live_ip.ip.addr, 4) != 0)) {
            // addr is in network byte order.
            memcpy(s_status.ipv4, &live_ip.ip.addr, sizeof(s_status.ipv4));
            s_status.has_ip = true;
            ++s_status.generation;
        } else if (id == IP_EVENT_STA_LOST_IP && live_ip.ip.addr == 0 && s_status.has_ip) {
            clear_ip();
            ++s_status.generation;
        }
    }
    portEXIT_CRITICAL(&s_lock);
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == IP_EVENT) {
        // IDF v6.1 posts ip_event_got_ip_t for both of these IPv4 events.
        if (data && (id == IP_EVENT_STA_GOT_IP || id == IP_EVENT_STA_LOST_IP)) {
            on_station_ip(id, data);
        }
        return;
    }
    if (id == WIFI_EVENT_SCAN_DONE) {
        if (data) on_scan_done(data);
        return;
    }
    if (id == WIFI_EVENT_STA_CONNECTED || id == WIFI_EVENT_STA_DISCONNECTED) {
        if (data) on_station_link(id, data);
        return;
    }

    portENTER_CRITICAL(&s_lock);
    if (s_status.initialized) {
        if (id == WIFI_EVENT_STA_STOP) {
            end_station(0);
            if (s_scan != SCAN_IDLE && s_scan != SCAN_DRAINING) {
                finish_scan(ESP_ERR_WIFI_NOT_STARTED, 0, 0);
            }
            else ++s_status.generation;
        } else if (id == WIFI_EVENT_AP_START && s_ap_expected && !s_status.ap_active) {
            s_status.ap_active = true;
            ++s_status.generation;
        } else if (id == WIFI_EVENT_AP_STOP && s_ap_expected) {
            end_ap();
            ++s_status.generation;
        } else if (s_status.ap_active && id == WIFI_EVENT_AP_STACONNECTED &&
                   s_status.ap_clients != UINT16_MAX) {
            ++s_status.ap_clients;
            ++s_status.generation;
        } else if (s_status.ap_active && id == WIFI_EVENT_AP_STADISCONNECTED &&
                   s_status.ap_clients != 0) {
            --s_status.ap_clients;
            ++s_status.generation;
        }
    }
    portEXIT_CRITICAL(&s_lock);
}

static void service_pending(void)
{
    if (s_blocked || s_radio != RADIO_STARTED) return;
    service_station();
    TickType_t now = xTaskGetTickCount();
    portENTER_CRITICAL(&s_lock);
    bool scan_complete = s_scan == SCAN_COMPLETE;
    uint32_t scan_result = s_scan_result;
    bool scan_timeout = s_scan == SCAN_PENDING && expired(now, s_scan_started_at, SCAN_TIMEOUT_MS);
    bool disconnect_timeout = s_disconnect == DISCONNECT_PENDING &&
                              expired(now, s_disconnect_started_at, DISCONNECT_TIMEOUT_MS);
    if (scan_complete) s_scan = SCAN_READING;
    else if (scan_timeout) {
        s_scan = SCAN_DRAINING;
        // If a completion is queued, the callback will refresh the ID before the fence.
        // If it was lost, do not keep an old ID across the SDK's sequence wrap.
        s_scan_id_valid = false;
    }
    portEXIT_CRITICAL(&s_lock);

    if (scan_complete) read_scan(scan_result);
    if (scan_timeout) {
        esp_err_t err = esp_wifi_scan_stop();
        if (err == ESP_OK) err = esp_wifi_clear_ap_list();
        if (err == ESP_OK) err = drain_events();
        if (err != ESP_OK) {
            block_operations(err);
            return;
        }
        portENTER_CRITICAL(&s_lock);
        finish_scan(ESP_ERR_TIMEOUT, 0, 0);
        portEXIT_CRITICAL(&s_lock);
    }
    if (disconnect_timeout) {
        wifi_ap_record_t ap;
        esp_err_t link = esp_wifi_sta_get_ap_info(&ap);
        esp_err_t err = link == ESP_ERR_WIFI_NOT_CONNECT ? drain_events() : ESP_ERR_TIMEOUT;
        service_station();
        portENTER_CRITICAL(&s_lock);
        bool pending = s_disconnect == DISCONNECT_PENDING;
        if (pending && err == ESP_OK) {
            end_station(0);
            s_status.last_error = ESP_ERR_TIMEOUT;
            ++s_status.generation;
        }
        portEXIT_CRITICAL(&s_lock);
        if (pending && err != ESP_OK) block_operations(err);
    }
}

static esp_err_t acquire_netif(wifi_netif_t *resource, bool ap)
{
    const esp_netif_config_t sta_config = ESP_NETIF_DEFAULT_WIFI_STA();
    const esp_netif_config_t ap_config = ESP_NETIF_DEFAULT_WIFI_AP();
    resource->netif = esp_netif_new(ap ? &ap_config : &sta_config);
    if (!resource->netif) return ESP_ERR_NO_MEM;

    // The attach API sets the SDK's default netif pointer even if attach fails.
    resource->needs_detach = true;
    esp_err_t err = ap ? esp_netif_attach_wifi_ap(resource->netif)
                       : esp_netif_attach_wifi_station(resource->netif);
    if (err != ESP_OK) return err;
    return ap ? esp_wifi_set_default_wifi_ap_handlers() : esp_wifi_set_default_wifi_sta_handlers();
}

static esp_err_t release_netif(wifi_netif_t *resource)
{
    if (!resource->netif) return ESP_OK;
    if (resource->needs_detach) {
        esp_err_t err = esp_wifi_clear_default_wifi_driver_and_handlers(resource->netif);
        // v6.1 clears its default pointer and destroys the IO driver even on error.
        resource->needs_detach = false;
        if (err != ESP_OK) return err;
    }
    esp_netif_destroy(resource->netif);
    resource->netif = NULL;
    return ESP_OK;
}

static esp_err_t set_mode(wifi_mode_t mode)
{
    esp_err_t err = esp_wifi_set_mode(mode);
    if (err == ESP_OK) s_mode = mode;
    return err;
}

static esp_err_t start_radio(void)
{
    // A failed start can have reached the hardware. Stop before reconfiguring or releasing it.
    s_radio = RADIO_START_UNCERTAIN;
    esp_err_t err = esp_wifi_start();
    if (err == ESP_OK) s_radio = RADIO_STARTED;
    return err;
}

static esp_err_t stop_radio(void)
{
    if (s_radio != RADIO_STOPPED) {
        esp_err_t err = esp_wifi_stop();
        if (err != ESP_OK) return err;
        s_radio = RADIO_STOPPED;
        s_stop_needs_drain = true;
    }
    if (s_stop_needs_drain) {
        esp_err_t err = drain_events();
        if (err != ESP_OK) return err;
        s_stop_needs_drain = false;
    }
    return ESP_OK;
}

static bool has_resources(void)
{
    return s_wifi_inited || s_sta.netif || s_ap.netif || s_radio != RADIO_STOPPED ||
           s_wifi_handler || s_ip_handler || s_drain_handler;
}

esp_err_t tg_wifi_init(void)
{
    if (has_resources()) return ESP_ERR_INVALID_STATE;
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) return err;

    wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&config);
    if (err != ESP_OK) return err;
    s_wifi_inited = true;

    const char *step = "initialize shared netif runtime";
    err = esp_netif_init();
    if (err != ESP_OK) goto fail;
    step = "initialize shared loop";
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) goto fail;
    step = "create and attach STA netif";
    err = acquire_netif(&s_sta, false);
    if (err != ESP_OK) goto fail;
    step = "register Wi-Fi handler";
    err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event,
                                              NULL, &s_wifi_handler);
    if (err != ESP_OK) goto fail;
    step = "register IP handler";
    err = esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID, on_event,
                                              NULL, &s_ip_handler);
    if (err != ESP_OK) goto fail;
    step = "register drain handler";
    err = esp_event_handler_instance_register(TG_WIFI_DRAIN_EVENT, 0, on_drain,
                                              NULL, &s_drain_handler);
    if (err != ESP_OK) goto fail;
    step = "set RAM storage";
    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err != ESP_OK) goto fail;
    step = "configure STA mode";
    err = set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) goto fail;
    step = "start STA radio";
    err = start_radio();
    if (err != ESP_OK) goto fail;

    portENTER_CRITICAL(&s_lock);
    s_status.initialized = true;
    ++s_status.generation;
    portEXIT_CRITICAL(&s_lock);
    return ESP_OK;

fail:
    ESP_LOGE(TAG, "%s: %s", step, esp_err_to_name(err));
    esp_err_t cleanup = tg_wifi_deinit();
    if (cleanup != ESP_OK) {
        ESP_LOGE(TAG, "init rollback: %s", esp_err_to_name(cleanup));
        if (err == ESP_ERR_INVALID_STATE) return ESP_FAIL;
    }
    return err;
}

esp_err_t tg_wifi_scan_start(void)
{
    service_pending();
    portENTER_CRITICAL(&s_lock);
    bool allowed = s_status.initialized && !s_status.scanning &&
                   !s_status.connecting && !s_status.disconnecting;
    if (allowed) {
        s_scan = SCAN_PREPARING;
        s_status.scanning = true;
        s_status.scan_ready = false;
        s_status.last_error = ESP_OK;
        s_status.stored_aps = s_status.total_aps = 0;
        ++s_status.generation;
    }
    portEXIT_CRITICAL(&s_lock);
    if (!allowed) return ESP_ERR_INVALID_STATE;

    // A failed read may have left its list in the SDK. Discard it before submitting.
    esp_err_t err = esp_wifi_clear_ap_list();
    TickType_t now = xTaskGetTickCount();
    portENTER_CRITICAL(&s_lock);
    bool preparing = s_scan == SCAN_PREPARING;
    if (preparing && err == ESP_OK) {
        s_scan = SCAN_PENDING;
        s_scan_started_at = now;
    } else if (preparing) {
        s_scan = SCAN_IDLE;
        s_status.scanning = false;
        s_status.last_error = err;
        ++s_status.generation;
    }
    portEXIT_CRITICAL(&s_lock);
    if (err != ESP_OK) return err;
    if (!preparing) return ESP_ERR_WIFI_NOT_STARTED;

    wifi_scan_config_t config = { .show_hidden = true };
    err = esp_wifi_scan_start(&config, false);
    if (err != ESP_OK) {
        portENTER_CRITICAL(&s_lock);
        bool rejected = s_scan == SCAN_PENDING || s_scan == SCAN_COMPLETE;
        if (rejected) s_scan = SCAN_DRAINING;
        portEXIT_CRITICAL(&s_lock);
        if (!rejected) return err;

        esp_err_t cleanup = drain_events();
        if (cleanup != ESP_OK) {
            block_operations(cleanup);
            return err;
        }
        portENTER_CRITICAL(&s_lock);
        s_scan = SCAN_IDLE;
        s_status.scanning = false;
        s_status.last_error = err;
        ++s_status.generation;
        portEXIT_CRITICAL(&s_lock);
    }
    return err;
}

esp_err_t tg_wifi_scan_get_ap(uint16_t index, tg_wifi_ap_t *ap)
{
    if (!ap) return ESP_ERR_INVALID_ARG;
    service_pending();
    portENTER_CRITICAL(&s_lock);
    esp_err_t err = ESP_OK;
    if (!s_status.scan_ready) err = ESP_ERR_INVALID_STATE;
    else if (index >= s_status.stored_aps) err = ESP_ERR_NOT_FOUND;
    else {
        const wifi_ap_record_t *record = &s_scan_records[index];
        memset(ap, 0, sizeof(*ap));
        ap->ssid_len = wifi_string_length((const char *)record->ssid, sizeof(ap->ssid));
        memcpy(ap->ssid, record->ssid, ap->ssid_len);
        memcpy(ap->bssid, record->bssid, sizeof(ap->bssid));
        ap->rssi = record->rssi;
        ap->channel = record->primary;
        ap->auth_mode = record->authmode;
    }
    portEXIT_CRITICAL(&s_lock);
    return err;
}

esp_err_t tg_wifi_connect(const char *ssid, const char *password)
{
    if (!ssid || !password) return ESP_ERR_INVALID_ARG;
    size_t slen = wifi_string_length(ssid, 33), plen = wifi_string_length(password, 64);
    if (!slen || slen > 32 || plen > 63 || (plen && plen < 8)) return ESP_ERR_INVALID_ARG;
    service_pending();

    portENTER_CRITICAL(&s_lock);
    bool allowed = s_status.initialized && !s_status.scanning &&
                   !s_status.connecting && !s_status.disconnecting && !s_status.associated;
    uint32_t attempt = s_sta_attempt;
    if (allowed) {
        attempt = ++s_sta_attempt;
        memcpy(s_sta_ssid, ssid, slen);
        s_sta_ssid_length = slen;
        s_status.connecting = true;
        s_status.disconnect_reason = 0;
        s_status.last_error = ESP_OK;
        ++s_status.generation;
    }
    portEXIT_CRITICAL(&s_lock);
    if (!allowed) return ESP_ERR_INVALID_STATE;

    wifi_config_t config = {0};
    memcpy(config.sta.ssid, ssid, slen);
    memcpy(config.sta.password, password, plen);
    config.sta.threshold.authmode = plen ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    config.sta.pmf_cfg.capable = true;
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &config);
    wifi_clear_secret(&config, sizeof(config));
    if (err == ESP_OK) err = esp_wifi_connect();
    if (err != ESP_OK) {
        service_station();
        portENTER_CRITICAL(&s_lock);
        if (attempt == s_sta_attempt && s_status.connecting) {
            end_station(0);
            s_status.last_error = err;
            ++s_status.generation;
        }
        portEXIT_CRITICAL(&s_lock);
    }
    return err;
}

esp_err_t tg_wifi_disconnect(void)
{
    service_pending();
    portENTER_CRITICAL(&s_lock);
    bool allowed = s_status.initialized;
    bool submit = allowed && s_disconnect == DISCONNECT_IDLE &&
                  (s_status.connecting || s_status.associated);
    uint32_t attempt = s_sta_attempt;
    if (submit) {
        s_disconnect = DISCONNECT_SUBMITTING;
        s_status.disconnecting = true;
        ++s_status.generation;
    }
    portEXIT_CRITICAL(&s_lock);
    if (!allowed) return ESP_ERR_INVALID_STATE;
    if (!submit) return ESP_OK;

    esp_err_t err = esp_wifi_disconnect();
    service_station();
    TickType_t now = xTaskGetTickCount();
    portENTER_CRITICAL(&s_lock);
    if (attempt == s_sta_attempt && s_disconnect == DISCONNECT_SUBMITTING) {
        if (err == ESP_OK) {
            clear_link();
            s_disconnect = DISCONNECT_PENDING;
            s_disconnect_started_at = now;
        } else {
            // Preserve association and any IP updates made while the SDK call ran.
            s_disconnect = DISCONNECT_IDLE;
            s_status.disconnecting = false;
        }
        s_status.last_error = err;
        ++s_status.generation;
    }
    portEXIT_CRITICAL(&s_lock);
    return err;
}

esp_err_t tg_wifi_get_status(tg_wifi_status_t *status)
{
    if (!status) return ESP_ERR_INVALID_ARG;
    service_pending();
    portENTER_CRITICAL(&s_lock);
    bool associated = s_status.associated;
    uint32_t attempt = s_sta_attempt;
    portEXIT_CRITICAL(&s_lock);

    wifi_ap_record_t ap;
    bool sampled = associated && esp_wifi_sta_get_ap_info(&ap) == ESP_OK;

    portENTER_CRITICAL(&s_lock);
    *status = s_status;
    if (sampled && status->associated && attempt == s_sta_attempt &&
        memcmp(ap.bssid, s_sta_bssid, sizeof(s_sta_bssid)) == 0) status->rssi = ap.rssi;
    portEXIT_CRITICAL(&s_lock);
    return ESP_OK;
}

esp_err_t tg_wifi_set_power_save(uint8_t mode)
{
    if (mode > 2) return ESP_ERR_INVALID_ARG;
    if (s_blocked || s_radio != RADIO_STARTED) return ESP_ERR_INVALID_STATE;
    wifi_ps_type_t policy = mode == 0 ? WIFI_PS_NONE :
                            mode == 1 ? WIFI_PS_MIN_MODEM : WIFI_PS_MAX_MODEM;
    return record_error(esp_wifi_set_ps(policy));
}

esp_err_t tg_wifi_get_power_save(uint8_t *mode)
{
    if (!mode) return ESP_ERR_INVALID_ARG;
    if (s_radio != RADIO_STARTED) return ESP_ERR_INVALID_STATE;
    wifi_ps_type_t policy;
    esp_err_t err = esp_wifi_get_ps(&policy);
    if (err == ESP_OK) *mode = (uint8_t)policy;
    return err;
}

esp_err_t tg_wifi_set_tx_power(uint8_t quarter_dbm)
{
    if (quarter_dbm < 8 || quarter_dbm > 84) return ESP_ERR_INVALID_ARG;
    if (s_blocked || s_radio != RADIO_STARTED) return ESP_ERR_INVALID_STATE;
    return record_error(esp_wifi_set_max_tx_power((int8_t)quarter_dbm));
}

esp_err_t tg_wifi_get_tx_power(uint8_t *quarter_dbm)
{
    if (!quarter_dbm) return ESP_ERR_INVALID_ARG;
    if (s_radio != RADIO_STARTED) return ESP_ERR_INVALID_STATE;
    int8_t value;
    esp_err_t err = esp_wifi_get_max_tx_power(&value);
    if (err == ESP_OK) *quarter_dbm = (uint8_t)value;
    return err;
}

static esp_err_t unregister_handler(esp_event_base_t base, int32_t event_id,
                                    esp_event_handler_instance_t *handler)
{
    if (!*handler) return ESP_OK;
    esp_err_t err = esp_event_handler_instance_unregister(base, event_id, *handler);
    if (err == ESP_OK) *handler = NULL;
    return err;
}

esp_err_t tg_wifi_deinit(void)
{
    if (!has_resources()) return ESP_ERR_INVALID_STATE;
    s_blocked = true;
    portENTER_CRITICAL(&s_lock);
    s_status.initialized = false;
    end_station(0);
    end_ap();
    portEXIT_CRITICAL(&s_lock);

    const char *step = "unregister Wi-Fi handler";
    esp_err_t err = unregister_handler(WIFI_EVENT, ESP_EVENT_ANY_ID, &s_wifi_handler);
    if (err != ESP_OK) goto fail;
    step = "unregister IP handler";
    err = unregister_handler(IP_EVENT, ESP_EVENT_ANY_ID, &s_ip_handler);
    if (err != ESP_OK) goto fail;
    step = "stop radio and drain events";
    err = stop_radio();
    if (err != ESP_OK) goto fail;
    step = "unregister drain handler";
    err = unregister_handler(TG_WIFI_DRAIN_EVENT, 0, &s_drain_handler);
    if (err != ESP_OK) goto fail;
    step = "release AP netif";
    err = release_netif(&s_ap);
    if (err != ESP_OK) goto fail;
    step = "release STA netif";
    err = release_netif(&s_sta);
    if (err != ESP_OK) goto fail;
    if (s_wifi_inited) {
        step = "release Wi-Fi driver";
        err = esp_wifi_deinit();
        if (err != ESP_OK) goto fail;
        s_wifi_inited = false;
    }

    portENTER_CRITICAL(&s_lock);
    memset(&s_status, 0, sizeof(s_status));
    s_scan = SCAN_IDLE;
    s_scan_id_valid = false;
    portEXIT_CRITICAL(&s_lock);
    s_blocked = false;
    return ESP_OK;

fail:
    ESP_LOGE(TAG, "%s: %s", step, esp_err_to_name(err));
    esp_err_t mapped = err == ESP_ERR_INVALID_STATE ? ESP_FAIL : err;
    block_operations(mapped);
    return mapped;
}

esp_err_t tg_wifi_ap_start(const char *ssid, const char *password, uint8_t channel)
{
    if (!ssid || !password) return ESP_ERR_INVALID_ARG;
    size_t slen = wifi_string_length(ssid, 33), plen = wifi_string_length(password, 64);
    if (!slen || slen > 32 || plen < 8 || plen > 63 || channel < 1 || channel > 11) {
        return ESP_ERR_INVALID_ARG;
    }
    service_pending();
    portENTER_CRITICAL(&s_lock);
    bool allowed = s_status.initialized && !s_status.ap_active && !s_status.scanning &&
                   !s_status.connecting && !s_status.disconnecting && !s_status.associated;
    portEXIT_CRITICAL(&s_lock);
    if (!allowed || s_mode != WIFI_MODE_STA) return ESP_ERR_INVALID_STATE;

    if (!s_ap.netif) {
        esp_err_t err = acquire_netif(&s_ap, true);
        if (err != ESP_OK) {
            esp_err_t cleanup = release_netif(&s_ap);
            if (cleanup != ESP_OK) {
                ESP_LOGE(TAG, "AP netif rollback: %s", esp_err_to_name(cleanup));
                block_operations(cleanup);
                return err;
            }
            return record_error(err);
        }
    }

    esp_err_t err = stop_radio();
    if (err != ESP_OK) {
        // The stop command can fail before changing the radio. A completed stop
        // without a successful drain cannot safely start a new event cycle.
        if (s_stop_needs_drain) block_operations(err);
        else record_error(err);
        return err;
    }

    const char *step = "configure APSTA mode";
    err = set_mode(WIFI_MODE_APSTA);
    if (err == ESP_OK) {
        step = "configure WPA2 AP";
        wifi_config_t config = {0};
        config.ap.ssid_len = slen;
        memcpy(config.ap.ssid, ssid, slen);
        memcpy(config.ap.password, password, plen);
        config.ap.channel = channel;
        config.ap.authmode = WIFI_AUTH_WPA2_PSK;
        config.ap.max_connection = 4;
        err = esp_wifi_set_config(WIFI_IF_AP, &config);
        wifi_clear_secret(&config, sizeof(config));
    }
    if (err == ESP_OK) {
        step = "start APSTA radio";
        portENTER_CRITICAL(&s_lock);
        s_ap_expected = true;
        portEXIT_CRITICAL(&s_lock);
        err = start_radio();
    }
    if (err == ESP_OK) {
        portENTER_CRITICAL(&s_lock);
        s_status.ap_active = s_ap_expected;
        s_status.last_error = ESP_OK;
        ++s_status.generation;
        portEXIT_CRITICAL(&s_lock);
        return ESP_OK;
    }

    ESP_LOGE(TAG, "%s: %s", step, esp_err_to_name(err));
    portENTER_CRITICAL(&s_lock);
    end_ap();
    portEXIT_CRITICAL(&s_lock);

    const char *rollback_step = "stop APSTA radio and drain events";
    esp_err_t rollback = stop_radio();
    if (rollback == ESP_OK) {
        rollback_step = "restore STA mode";
        rollback = set_mode(WIFI_MODE_STA);
    }
    if (rollback == ESP_OK) {
        rollback_step = "restart STA radio";
        rollback = start_radio();
    }
    if (rollback != ESP_OK) {
        ESP_LOGE(TAG, "%s: %s", rollback_step, esp_err_to_name(rollback));
        block_operations(rollback);
    } else record_error(err);
    return err;
}

esp_err_t tg_wifi_ap_stop(void)
{
    if (s_blocked || s_radio != RADIO_STARTED) return ESP_ERR_INVALID_STATE;
    if (s_mode != WIFI_MODE_APSTA) return ESP_OK;

    esp_err_t err = set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) return record_error(err);
    portENTER_CRITICAL(&s_lock);
    end_ap();
    ++s_status.generation;
    portEXIT_CRITICAL(&s_lock);
    return ESP_OK;
}
