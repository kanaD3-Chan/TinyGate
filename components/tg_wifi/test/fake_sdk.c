#include "fake_sdk.h"

#include <assert.h>
#include <string.h>

ESP_EVENT_DEFINE_BASE(WIFI_EVENT);
ESP_EVENT_DEFINE_BASE(IP_EVENT);

struct fake_sdk sdk;
static portMUX_TYPE lock_depth;
static struct subscriber {
    esp_event_base_t base;
    int32_t id;
    esp_event_handler_t handler;
    void *arg;
} subscribers[3];
static struct queued_event {
    esp_event_base_t base;
    int32_t id;
    union {
        uint32_t token;
        ip_event_got_ip_t ip;
        wifi_event_sta_scan_done_t scan;
        wifi_event_sta_disconnected_t disconnected;
    } payload;
    size_t size;
} queue[32];
static size_t queued;
static uint8_t nvs_pending[BLOB_CAPACITY];
static size_t nvs_pending_size;

static void outside_lock(void)
{
    assert(lock_depth == 0);
}

static esp_err_t called(enum sdk_step step)
{
    outside_lock();
    ++sdk.calls[step];
    esp_err_t error = sdk.error[step];
    sdk.error[step] = ESP_OK;
    return error;
}

static esp_err_t done(enum sdk_step step, esp_err_t error)
{
    void (*hook)(void) = sdk.before_return[step];
    sdk.before_return[step] = NULL;
    if (hook) hook();
    return error;
}

void fake_expect_clean(void)
{
    outside_lock();
    assert(!sdk.initialized && !sdk.started && !sdk.sta.allocated && !sdk.ap.allocated);
    assert(!sdk.sta.attached && !sdk.ap.attached && !sdk.nvs_open);
    assert(!sdk.scan_pending && !sdk.scan_list && queued == 0);
    for (size_t i = 0; i < sizeof(subscribers) / sizeof(subscribers[0]); ++i) {
        assert(!subscribers[i].handler);
    }
}

void fake_reset(void)
{
    fake_expect_clean();
    memset(&sdk, 0, sizeof(sdk));
    sdk.rssi = -42;
    queued = 0;
}

void test_log(const char *tag, const char *message, ...)
{
    outside_lock();
    assert(tag && message);
}

const char *esp_err_to_name(esp_err_t error)
{
    assert(error != ESP_OK);
    return "injected error";
}

void portENTER_CRITICAL(portMUX_TYPE *lock)
{
    assert(*lock == 0 && lock_depth == 0);
    *lock = ++lock_depth;
}

void portEXIT_CRITICAL(portMUX_TYPE *lock)
{
    assert(*lock == 1 && lock_depth == 1);
    *lock = --lock_depth;
}

TickType_t xTaskGetTickCount(void)
{
    outside_lock();
    return sdk.clock;
}

void vTaskDelay(TickType_t ticks)
{
    outside_lock();
    sdk.clock += ticks;
    fake_run_events();
}

void fake_emit(esp_event_base_t base, int32_t id, void *data)
{
    outside_lock();
    for (size_t i = 0; i < sizeof(subscribers) / sizeof(subscribers[0]); ++i) {
        struct subscriber *sub = &subscribers[i];
        if (sub->handler && sub->base == base && (sub->id == ESP_EVENT_ANY_ID || sub->id == id)) {
            sub->handler(sub->arg, base, id, data);
        }
    }
}

void fake_queue(esp_event_base_t base, int32_t id, const void *data, size_t size)
{
    outside_lock();
    assert(queued < sizeof(queue) / sizeof(queue[0]) && size <= sizeof(queue[0].payload));
    struct queued_event *event = &queue[queued++];
    event->base = base;
    event->id = id;
    event->size = size;
    if (size != 0) memcpy(&event->payload, data, size);
}

void fake_run_events(void)
{
    outside_lock();
    while (queued != 0 && !sdk.pause_loop) {
        struct queued_event event = queue[0];
        memmove(queue, queue + 1, --queued * sizeof(queue[0]));
        fake_emit(event.base, event.id, event.size ? &event.payload : NULL);
    }
}

esp_err_t esp_event_loop_create_default(void)
{
    esp_err_t error = called(LOOP_CREATE);
    if (error != ESP_OK) return error;
    if (sdk.loop) return ESP_ERR_INVALID_STATE;
    sdk.loop = true;
    return ESP_OK;
}

static size_t subscriber_index(esp_event_base_t base)
{
    if (base == WIFI_EVENT) return 0;
    if (base == IP_EVENT) return 1;
    return 2;
}

esp_err_t esp_event_handler_instance_register(esp_event_base_t base, int32_t id,
                                             esp_event_handler_t fn, void *arg,
                                             esp_event_handler_instance_t *instance)
{
    size_t index = subscriber_index(base);
    assert(sdk.loop && sdk.initialized && !subscribers[index].handler);
    esp_err_t error = called((enum sdk_step)(WIFI_REGISTER + index));
    if (error == ESP_OK) {
        subscribers[index] = (struct subscriber){ base, id, fn, arg };
        *instance = &subscribers[index];
    }
    return error;
}

esp_err_t esp_event_handler_instance_unregister(esp_event_base_t base, int32_t id,
                                               esp_event_handler_instance_t instance)
{
    size_t index = subscriber_index(base);
    struct subscriber *sub = &subscribers[index];
    assert(instance == sub && sub->handler && sub->base == base && id == sub->id);
    esp_err_t error = called((enum sdk_step)(WIFI_UNREGISTER + index));
    if (error == ESP_OK) sub->handler = NULL;
    return error;
}

esp_err_t esp_event_post(esp_event_base_t base, int32_t id, const void *data,
                         size_t size, TickType_t wait)
{
    assert(sdk.loop && size == sizeof(uint32_t) && wait == 0);
    esp_err_t error = called(POST);
    if (error == ESP_OK) fake_queue(base, id, data, size);
    return error;
}

esp_err_t esp_netif_init(void)
{
    esp_err_t error = called(NETIF_INIT);
    if (error == ESP_OK) sdk.netif_runtime = true;
    return error;
}

esp_netif_t *esp_netif_new(const esp_netif_config_t *config)
{
    assert(sdk.initialized && sdk.netif_runtime && sdk.loop);
    esp_netif_t *netif = config->ap ? &sdk.ap : &sdk.sta;
    assert(!netif->allocated);
    if (called(config->ap ? AP_NEW : STA_NEW) != ESP_OK) return NULL;
    *netif = (esp_netif_t){ .ap = config->ap, .allocated = true };
    return netif;
}

void esp_netif_destroy(esp_netif_t *netif)
{
    assert(netif->allocated && !netif->attached);
    called(netif->ap ? AP_DESTROY : STA_DESTROY);
    netif->allocated = false;
}

static esp_err_t attach(esp_netif_t *netif, bool ap)
{
    assert(netif->allocated && !netif->attached && netif->ap == ap);
    netif->attached = true;  // The default pointer is published before the IO attach.
    return called(ap ? AP_ATTACH : STA_ATTACH);
}

esp_err_t esp_netif_attach_wifi_station(esp_netif_t *netif) { return attach(netif, false); }
esp_err_t esp_netif_attach_wifi_ap(esp_netif_t *netif) { return attach(netif, true); }

esp_err_t esp_wifi_set_default_wifi_sta_handlers(void)
{
    assert(sdk.sta.attached);
    return called(STA_DEFAULT);
}

esp_err_t esp_wifi_set_default_wifi_ap_handlers(void)
{
    assert(sdk.ap.attached);
    return called(AP_DEFAULT);
}

esp_err_t esp_wifi_clear_default_wifi_driver_and_handlers(void *arg)
{
    esp_netif_t *netif = arg;
    assert(netif->attached && sdk.initialized);
    netif->attached = false;
    return called(netif->ap ? AP_CLEAR : STA_CLEAR);
}

bool esp_netif_is_netif_up(esp_netif_t *netif)
{
    outside_lock();
    assert(netif->allocated);
    return netif->up;
}

esp_err_t esp_netif_get_ip_info(esp_netif_t *netif, esp_netif_ip_info_t *info)
{
    outside_lock();
    assert(netif->allocated);
    info->ip.addr = netif->addr;
    return ESP_OK;
}

esp_err_t esp_wifi_init(const wifi_init_config_t *config)
{
    assert(config && sdk.nvs_ready && !sdk.initialized);
    esp_err_t error = called(WIFI_INIT);
    if (sdk.external_wifi) return ESP_ERR_INVALID_STATE;
    if (error == ESP_OK) sdk.initialized = true;
    return error;
}

esp_err_t esp_wifi_deinit(void)
{
    assert(sdk.initialized && !sdk.started && !sdk.sta.allocated && !sdk.ap.allocated);
    esp_err_t error = called(WIFI_DEINIT);
    if (error == ESP_OK) {
        sdk.initialized = false;
        sdk.ram = false;
    }
    return error;
}

esp_err_t esp_wifi_start(void)
{
    assert(sdk.initialized && !sdk.started && sdk.ram && sdk.mode != WIFI_MODE_NULL);
    assert(sdk.mode != WIFI_MODE_APSTA || (sdk.ap.attached && sdk.ap_configured));
    esp_err_t error = called(WIFI_START);
    // Model a failing start that has already touched the radio.
    sdk.started = true;
    fake_queue(WIFI_EVENT, WIFI_EVENT_STA_START, NULL, 0);
    if (sdk.mode == WIFI_MODE_APSTA) fake_queue(WIFI_EVENT, WIFI_EVENT_AP_START, NULL, 0);
    return done(WIFI_START, error);
}

esp_err_t esp_wifi_stop(void)
{
    assert(sdk.initialized);
    esp_err_t error = called(WIFI_STOP);
    if (error != ESP_OK) return done(WIFI_STOP, error);
    if (sdk.started) {
        fake_queue(WIFI_EVENT, WIFI_EVENT_STA_STOP, NULL, 0);
        if (sdk.mode == WIFI_MODE_APSTA) fake_queue(WIFI_EVENT, WIFI_EVENT_AP_STOP, NULL, 0);
    }
    sdk.started = sdk.live_link = sdk.sta.up = sdk.scan_pending = sdk.scan_list = false;
    return done(WIFI_STOP, ESP_OK);
}

esp_err_t esp_wifi_set_mode(wifi_mode_t mode)
{
    assert(sdk.initialized && (mode == WIFI_MODE_STA || (mode == WIFI_MODE_APSTA && !sdk.started)));
    enum sdk_step step = mode == WIFI_MODE_STA ? STA_MODE : APSTA_MODE;
    esp_err_t error = called(step);
    if (error == ESP_OK) {
        if (sdk.started && sdk.mode == WIFI_MODE_APSTA && mode == WIFI_MODE_STA) {
            fake_queue(WIFI_EVENT, WIFI_EVENT_AP_STOP, NULL, 0);
        }
        sdk.mode = mode;
        if (mode == WIFI_MODE_APSTA) sdk.ap_configured = false;
    }
    return done(step, error);
}

esp_err_t esp_wifi_set_storage(int storage)
{
    assert(storage == WIFI_STORAGE_RAM && sdk.initialized && !sdk.started);
    esp_err_t error = called(RAM_STORAGE);
    if (error == ESP_OK) sdk.ram = true;
    return error;
}

esp_err_t esp_wifi_set_config(wifi_interface_t iface, wifi_config_t *config)
{
    assert(sdk.initialized && sdk.ram);
    if (iface == WIFI_IF_STA) {
        assert(sdk.started && config->sta.pmf_cfg.capable);
        return done(STA_CONFIG, called(STA_CONFIG));
    }
    assert(sdk.mode == WIFI_MODE_APSTA && !sdk.started);
    assert(config->ap.authmode == WIFI_AUTH_WPA2_PSK && config->ap.max_connection == 4);
    assert(config->ap.channel == 1 && config->ap.ssid_len == 5);
    esp_err_t error = called(AP_CONFIG);
    if (error == ESP_OK) sdk.ap_configured = true;
    return done(AP_CONFIG, error);
}

esp_err_t esp_wifi_connect(void)
{
    assert(sdk.started && !sdk.live_link);
    return done(STA_CONNECT, called(STA_CONNECT));
}

esp_err_t esp_wifi_disconnect(void)
{
    assert(sdk.started);
    esp_err_t error = called(STA_DISCONNECT);
    if (error == ESP_OK) sdk.live_link = false;
    return done(STA_DISCONNECT, error);
}

esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap)
{
    outside_lock();
    if (!sdk.started) return ESP_ERR_WIFI_NOT_STARTED;
    if (!sdk.live_link) return ESP_ERR_WIFI_NOT_CONNECT;
    memcpy(ap->bssid, sdk.live_bssid, sizeof(ap->bssid));
    ap->rssi = sdk.rssi;
    return ESP_OK;
}

esp_err_t esp_wifi_scan_start(const wifi_scan_config_t *config, bool block)
{
    assert(config->show_hidden && !block && sdk.started && !sdk.scan_pending && !sdk.scan_list);
    esp_err_t error = called(SCAN_START);
    if (error == ESP_OK) {
        sdk.scan_pending = true;
        ++sdk.scan_id;
    }
    return done(SCAN_START, error);
}

esp_err_t esp_wifi_scan_stop(void)
{
    assert(sdk.started);
    esp_err_t error = called(SCAN_STOP);
    if (error == ESP_OK) sdk.scan_pending = false;
    return done(SCAN_STOP, error);
}

esp_err_t esp_wifi_scan_get_ap_num(uint16_t *count)
{
    assert(!sdk.scan_pending && sdk.scan_list);
    esp_err_t error = called(SCAN_NUM);
    if (error == ESP_OK) *count = sdk.scan_count;
    return error;
}

esp_err_t esp_wifi_scan_get_ap_records(uint16_t *count, wifi_ap_record_t *records)
{
    assert(!sdk.scan_pending && sdk.scan_list && sdk.scan_count != 0);
    esp_err_t error = called(SCAN_READ);
    if (error == ESP_OK) {
        if (*count > sdk.scan_count) *count = sdk.scan_count;
        bool taken[TEST_SCAN_CAPACITY] = {0};
        for (uint16_t output = 0; output < *count; ++output) {
            int best = -1;
            for (uint16_t i = 0; i < sdk.scan_count; ++i) {
                if (!taken[i] && (best < 0 || sdk.records[i].rssi > sdk.records[best].rssi)) best = i;
            }
            assert(best >= 0);
            taken[best] = true;
            records[output] = sdk.records[best];
        }
        sdk.scan_list = false;
    }
    return error;
}

esp_err_t esp_wifi_clear_ap_list(void)
{
    assert(!sdk.scan_pending);
    esp_err_t error = called(SCAN_CLEAR);
    if (error == ESP_OK) sdk.scan_list = false;
    return error;
}

void fake_scan_done(uint32_t status, uint16_t count)
{
    assert(sdk.scan_pending && count <= TEST_SCAN_CAPACITY);
    sdk.scan_pending = false;
    sdk.scan_list = true;
    sdk.scan_count = count;
    wifi_event_sta_scan_done_t event = { .status = status, .number = count, .scan_id = sdk.scan_id };
    fake_emit(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, &event);
}

esp_err_t esp_wifi_set_ps(wifi_ps_type_t mode)
{
    outside_lock();
    assert(sdk.started && mode <= WIFI_PS_MAX_MODEM);
    return ESP_OK;
}

esp_err_t esp_wifi_get_ps(wifi_ps_type_t *mode)
{
    outside_lock();
    assert(sdk.started);
    *mode = WIFI_PS_MIN_MODEM;
    return ESP_OK;
}

esp_err_t esp_wifi_set_max_tx_power(int8_t power)
{
    outside_lock();
    assert(sdk.started && power >= 8 && power <= 84);
    return ESP_OK;
}

esp_err_t esp_wifi_get_max_tx_power(int8_t *power)
{
    outside_lock();
    assert(sdk.started);
    *power = 84;
    return ESP_OK;
}

esp_err_t nvs_flash_init(void)
{
    esp_err_t error = called(NVS_INIT);
    if (error == ESP_OK) sdk.nvs_ready = true;
    return error;
}

esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *handle)
{
    assert(sdk.nvs_ready && !sdk.nvs_open && strcmp(ns, "tg_wifi") == 0);
    assert(mode == NVS_READONLY || mode == NVS_READWRITE);
    esp_err_t error = called(NVS_OPEN);
    if (error == ESP_OK) {
        sdk.nvs_open = true;
        *handle = 1;
        nvs_pending_size = sdk.blob_size;
        memcpy(nvs_pending, sdk.blob, sdk.blob_size);
    }
    return error;
}

esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *blob, size_t size)
{
    assert(sdk.nvs_open && handle == 1 && strcmp(key, "credentials") == 0 && size <= BLOB_CAPACITY);
    esp_err_t error = called(NVS_SET);
    if (error == ESP_OK) {
        nvs_pending_size = size;
        memcpy(nvs_pending, blob, size);
    }
    return error;
}

esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *blob, size_t *size)
{
    assert(sdk.nvs_open && handle == 1 && strcmp(key, "credentials") == 0);
    esp_err_t error = called(NVS_GET);
    if (error != ESP_OK) return error;
    if (sdk.blob_size == 0) return ESP_ERR_NVS_NOT_FOUND;
    if (*size < sdk.blob_size) return ESP_ERR_NVS_INVALID_LENGTH;
    *size = sdk.blob_size;
    memcpy(blob, sdk.blob, *size);
    return ESP_OK;
}

esp_err_t nvs_erase_key(nvs_handle_t handle, const char *key)
{
    assert(sdk.nvs_open && handle == 1 && strcmp(key, "credentials") == 0);
    esp_err_t error = called(NVS_ERASE);
    if (error != ESP_OK) return error;
    if (nvs_pending_size == 0) return ESP_ERR_NVS_NOT_FOUND;
    nvs_pending_size = 0;
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t handle)
{
    assert(sdk.nvs_open && handle == 1);
    esp_err_t error = called(NVS_COMMIT);
    if (error == ESP_OK) {
        sdk.blob_size = nvs_pending_size;
        memcpy(sdk.blob, nvs_pending, sdk.blob_size);
    }
    return error;
}

void nvs_close(nvs_handle_t handle)
{
    assert(sdk.nvs_open && handle == 1);
    called(NVS_CLOSE);
    sdk.nvs_open = false;
}
