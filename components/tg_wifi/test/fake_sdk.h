#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int esp_err_t;
enum {
    ESP_OK, ESP_FAIL, ESP_ERR_NO_MEM, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE,
    ESP_ERR_INVALID_RESPONSE, ESP_ERR_NOT_FOUND, ESP_ERR_TIMEOUT,
    ESP_ERR_WIFI_NOT_INIT, ESP_ERR_WIFI_NOT_STARTED, ESP_ERR_WIFI_NOT_CONNECT,
    ESP_ERR_NVS_NOT_FOUND, ESP_ERR_NVS_INVALID_LENGTH,
};
void test_log(const char *tag, const char *message, ...);
#define ESP_LOGE test_log
const char *esp_err_to_name(esp_err_t error);

typedef uint32_t TickType_t;
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define pdMS_TO_TICKS(ms) (ms)
void portENTER_CRITICAL(portMUX_TYPE *lock);
void portEXIT_CRITICAL(portMUX_TYPE *lock);
TickType_t xTaskGetTickCount(void);
void vTaskDelay(TickType_t ticks);

typedef const char *esp_event_base_t;
typedef void *esp_event_handler_instance_t;
typedef void (*esp_event_handler_t)(void *, esp_event_base_t, int32_t, void *);
#define ESP_EVENT_DEFINE_BASE(name) esp_event_base_t const name = #name
#define ESP_EVENT_ANY_ID (-1)
extern esp_event_base_t const WIFI_EVENT, IP_EVENT;
esp_err_t esp_event_loop_create_default(void);
esp_err_t esp_event_handler_instance_register(esp_event_base_t base, int32_t id,
                                             esp_event_handler_t fn, void *arg,
                                             esp_event_handler_instance_t *instance);
esp_err_t esp_event_handler_instance_unregister(esp_event_base_t base, int32_t id,
                                               esp_event_handler_instance_t instance);
esp_err_t esp_event_post(esp_event_base_t base, int32_t id, const void *data,
                         size_t size, TickType_t wait);

typedef struct { bool ap, allocated, attached, up; uint32_t addr; } esp_netif_t;
typedef struct { bool ap; } esp_netif_config_t;
#define ESP_NETIF_DEFAULT_WIFI_STA() { false }
#define ESP_NETIF_DEFAULT_WIFI_AP() { true }
typedef struct { struct { uint32_t addr; } ip; } esp_netif_ip_info_t;
typedef struct {
    esp_netif_t *esp_netif;
    esp_netif_ip_info_t ip_info;
} ip_event_got_ip_t;
enum { IP_EVENT_STA_GOT_IP, IP_EVENT_STA_LOST_IP };
esp_err_t esp_netif_init(void);
esp_netif_t *esp_netif_new(const esp_netif_config_t *config);
void esp_netif_destroy(esp_netif_t *netif);
esp_err_t esp_netif_attach_wifi_station(esp_netif_t *netif);
esp_err_t esp_netif_attach_wifi_ap(esp_netif_t *netif);
esp_err_t esp_wifi_set_default_wifi_sta_handlers(void);
esp_err_t esp_wifi_set_default_wifi_ap_handlers(void);
esp_err_t esp_wifi_clear_default_wifi_driver_and_handlers(void *netif);
bool esp_netif_is_netif_up(esp_netif_t *netif);
esp_err_t esp_netif_get_ip_info(esp_netif_t *netif, esp_netif_ip_info_t *info);

typedef struct { int unused; } wifi_init_config_t;
#define WIFI_INIT_CONFIG_DEFAULT() {0}
typedef enum { WIFI_MODE_NULL, WIFI_MODE_STA, WIFI_MODE_APSTA } wifi_mode_t;
typedef enum { WIFI_IF_STA, WIFI_IF_AP } wifi_interface_t;
typedef enum { WIFI_PS_NONE, WIFI_PS_MIN_MODEM, WIFI_PS_MAX_MODEM } wifi_ps_type_t;
enum { WIFI_STORAGE_RAM, WIFI_AUTH_OPEN, WIFI_AUTH_WPA2_PSK };
enum {
    WIFI_EVENT_SCAN_DONE, WIFI_EVENT_STA_START, WIFI_EVENT_STA_STOP,
    WIFI_EVENT_STA_CONNECTED, WIFI_EVENT_STA_DISCONNECTED, WIFI_EVENT_AP_START,
    WIFI_EVENT_AP_STOP, WIFI_EVENT_AP_STACONNECTED, WIFI_EVENT_AP_STADISCONNECTED,
};
enum { WIFI_REASON_ASSOC_LEAVE = 8, WIFI_REASON_NO_AP_FOUND = 201 };
typedef struct { uint32_t status; uint8_t number, scan_id; } wifi_event_sta_scan_done_t;
typedef struct { uint8_t ssid[32], ssid_len, bssid[6]; } wifi_event_sta_connected_t;
typedef struct { uint8_t ssid[32], ssid_len, bssid[6], reason; } wifi_event_sta_disconnected_t;
typedef struct { uint8_t ssid[33], bssid[6], primary; int8_t rssi; int authmode; } wifi_ap_record_t;
typedef struct { bool show_hidden; } wifi_scan_config_t;
typedef union {
    struct {
        uint8_t ssid[32], password[64];
        struct { int authmode; } threshold;
        struct { bool capable; } pmf_cfg;
    } sta;
    struct {
        uint8_t ssid[32], password[64], ssid_len, channel, max_connection;
        int authmode;
    } ap;
} wifi_config_t;
esp_err_t esp_wifi_init(const wifi_init_config_t *config);
esp_err_t esp_wifi_deinit(void);
esp_err_t esp_wifi_start(void);
esp_err_t esp_wifi_stop(void);
esp_err_t esp_wifi_set_mode(wifi_mode_t mode);
esp_err_t esp_wifi_set_storage(int storage);
esp_err_t esp_wifi_set_config(wifi_interface_t iface, wifi_config_t *config);
esp_err_t esp_wifi_connect(void);
esp_err_t esp_wifi_disconnect(void);
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap);
esp_err_t esp_wifi_scan_start(const wifi_scan_config_t *config, bool block);
esp_err_t esp_wifi_scan_stop(void);
esp_err_t esp_wifi_scan_get_ap_num(uint16_t *count);
esp_err_t esp_wifi_scan_get_ap_records(uint16_t *count, wifi_ap_record_t *records);
esp_err_t esp_wifi_clear_ap_list(void);
esp_err_t esp_wifi_set_ps(wifi_ps_type_t mode);
esp_err_t esp_wifi_get_ps(wifi_ps_type_t *mode);
esp_err_t esp_wifi_set_max_tx_power(int8_t power);
esp_err_t esp_wifi_get_max_tx_power(int8_t *power);

typedef int nvs_handle_t;
typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;
esp_err_t nvs_flash_init(void);
esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *handle);
esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *blob, size_t length);
esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *blob, size_t *length);
esp_err_t nvs_erase_key(nvs_handle_t handle, const char *key);
esp_err_t nvs_commit(nvs_handle_t handle);
void nvs_close(nvs_handle_t handle);

enum sdk_step {
    NVS_INIT, NETIF_INIT, LOOP_CREATE, WIFI_INIT, STA_NEW, STA_ATTACH, STA_DEFAULT,
    AP_NEW, AP_ATTACH, AP_DEFAULT, WIFI_REGISTER, IP_REGISTER, DRAIN_REGISTER,
    WIFI_UNREGISTER, IP_UNREGISTER, DRAIN_UNREGISTER, STA_CLEAR, AP_CLEAR,
    STA_DESTROY, AP_DESTROY, WIFI_DEINIT, WIFI_START, WIFI_STOP, STA_MODE, APSTA_MODE,
    RAM_STORAGE, STA_CONFIG, AP_CONFIG, STA_CONNECT, STA_DISCONNECT,
    SCAN_START, SCAN_STOP, SCAN_NUM, SCAN_READ, SCAN_CLEAR, POST,
    NVS_OPEN, NVS_SET, NVS_GET, NVS_ERASE, NVS_COMMIT, NVS_CLOSE, SDK_STEP_COUNT,
};
enum { BLOB_CAPACITY = 128, TEST_SCAN_CAPACITY = 64 };
extern struct fake_sdk {
    bool initialized, started, ram, ap_configured, netif_runtime, loop, nvs_ready;
    bool external_wifi, live_link, scan_pending, scan_list, pause_loop;
    uint8_t live_bssid[6];
    int8_t rssi;
    TickType_t clock;
    wifi_mode_t mode;
    esp_netif_t sta, ap;
    uint16_t scan_count;
    uint8_t scan_id;
    wifi_ap_record_t records[TEST_SCAN_CAPACITY];
    unsigned calls[SDK_STEP_COUNT];
    esp_err_t error[SDK_STEP_COUNT];
    void (*before_return[SDK_STEP_COUNT])(void);
    uint8_t blob[BLOB_CAPACITY];
    size_t blob_size;
    bool nvs_open;
} sdk;

void fake_reset(void);
void fake_expect_clean(void);
void fake_emit(esp_event_base_t base, int32_t id, void *data);
void fake_queue(esp_event_base_t base, int32_t id, const void *data, size_t size);
void fake_run_events(void);
void fake_scan_done(uint32_t status, uint16_t count);
