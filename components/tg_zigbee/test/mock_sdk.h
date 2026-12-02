#pragma once

/* The subset of ESP-IDF and Zigbee 2.1 used by tg_zigbee.c. Host tests supply
 * implementations for the entry points exercised, and link away unused ones. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int32_t esp_err_t;
enum {
    ESP_OK = 0,
    ESP_FAIL = -1,
    ESP_ERR_NO_MEM = 0x101,
    ESP_ERR_INVALID_ARG = 0x102,
    ESP_ERR_INVALID_STATE = 0x103,
    ESP_ERR_NOT_FOUND = 0x105,
    ESP_ERR_TIMEOUT = 0x107,
    ESP_ERR_INVALID_RESPONSE = 0x108,
};

typedef int portMUX_TYPE;
typedef void *QueueHandle_t;
#define portMUX_INITIALIZER_UNLOCKED 0
#define pdMS_TO_TICKS(ms) (ms)
#define pdTRUE 1
#define pdPASS 1
void portENTER_CRITICAL(portMUX_TYPE *lock);
void portEXIT_CRITICAL(portMUX_TYPE *lock);
int xQueueSend(QueueHandle_t queue, const void *item, unsigned ticks);
int xQueueReceive(QueueHandle_t queue, void *item, unsigned ticks);
QueueHandle_t xQueueCreate(unsigned capacity, size_t item_size);
void vQueueDelete(QueueHandle_t queue);
int xTaskCreate(void (*task)(void *), const char *name, unsigned stack, void *arg,
                unsigned priority, void *handle);
void vTaskDelete(void *task);
esp_err_t nvs_flash_init_partition(const char *name);
int64_t esp_timer_get_time(void);
void mock_log(const char *tag, const char *format, ...) __attribute__((format(printf, 2, 3)));
#define ESP_LOGW mock_log
#define ESP_LOGE mock_log
#define ESP_LOGI mock_log

#define CONFIG_TG_ZIGBEE_CHANNEL 15
#define CONFIG_ESP_COEX_SW_COEXIST_ENABLE 0
#define CONFIG_SOC_WIFI_SUPPORTED 0
#define CONFIG_SOC_IEEE802154_SUPPORTED 0
enum {
    EZB_ERR_NONE = 0,
    EZB_ADDR_MODE_GROUP = 1,
    EZB_ADDR_MODE_SHORT = 2,
    EZB_ADDR_MODE_EXT = 3,
    ZDO_ADDR_REQUEST_TYPE_SINGLE_DEVICE = 0,
    EZB_ZCL_STD_MANUF_CODE = 0,
    EZB_NWK_DEVICE_TYPE_COORDINATOR = 0,
    ESP_ZIGBEE_RADIO_MODE_NATIVE = 0,
    EZB_ZCL_CLUSTER_CLIENT = 0,
    EZB_ZCL_REPORTING_SEND = 0,
};

typedef int32_t ezb_err_t;
typedef struct { uint8_t u8[8]; } ezb_extaddr_t;
typedef union {
    uint16_t short_addr;
    ezb_extaddr_t extended_addr;
} ezb_addr_data_t;
typedef struct {
    uint8_t addr_mode;
    ezb_addr_data_t u;
} ezb_address_t;

typedef struct {
    struct { int device_type; struct { unsigned max_children; } zczr_config; } device_config;
    struct {
        const char *storage_partition_name;
        struct { int radio_mode; } radio_config;
    } platform_config;
} esp_zigbee_config_t;
esp_err_t esp_zigbee_init(const esp_zigbee_config_t *config);
esp_err_t esp_zigbee_start(bool autostart);
esp_err_t esp_zigbee_launch_mainloop(void);
bool esp_zigbee_lock_acquire(unsigned ticks);
void esp_zigbee_lock_release(void);
esp_err_t esp_zigbee_err_to_esp(ezb_err_t error);
ezb_err_t ezb_address_extended_by_short(uint16_t address, ezb_extaddr_t *ieee);
ezb_err_t ezb_address_short_by_extended(const ezb_extaddr_t *ieee, uint16_t *address);
void ezb_nwk_get_extended_address(ezb_extaddr_t *ieee);
uint8_t ezb_nwk_get_current_channel(void);
uint16_t ezb_nwk_get_panid(void);

enum {
    EZB_ZDO_SIGNAL_SKIP_STARTUP,
    EZB_BDB_SIGNAL_DEVICE_FIRST_START,
    EZB_BDB_SIGNAL_DEVICE_REBOOT,
    EZB_BDB_SIGNAL_FORMATION,
    EZB_NWK_SIGNAL_PERMIT_JOIN_STATUS,
    EZB_ZDO_SIGNAL_DEVICE_ANNCE,
    EZB_ZDO_SIGNAL_LEAVE_INDICATION,
};
enum { EZB_BDB_STATUS_SUCCESS, EZB_BDB_MODE_INITIALIZATION, EZB_BDB_MODE_NETWORK_FORMATION };
typedef int ezb_app_signal_type_t;
typedef int ezb_bdb_comm_status_t;
typedef struct { ezb_app_signal_type_t type; const void *params; } ezb_app_signal_t;
typedef struct { uint16_t short_addr; ezb_extaddr_t device_addr; } ezb_zdo_signal_device_annce_params_t;
typedef ezb_zdo_signal_device_annce_params_t ezb_zdo_signal_leave_indication_params_t;

ezb_app_signal_type_t ezb_app_signal_get_type(const ezb_app_signal_t *signal);
const void *ezb_app_signal_get_params(const ezb_app_signal_t *signal);
ezb_err_t ezb_app_signal_add_handler(bool (*handler)(const ezb_app_signal_t *));
void ezb_aps_secur_enable_distributed_security(bool enabled);
ezb_err_t ezb_bdb_start_top_level_commissioning(int mode);
bool ezb_bdb_is_factory_new(void);
ezb_err_t ezb_bdb_open_network(uint8_t seconds);
ezb_err_t ezb_bdb_set_primary_channel_set(uint32_t channels);
ezb_err_t ezb_bdb_set_secondary_channel_set(uint32_t channels);

typedef void *ezb_af_device_desc_t;
typedef void *ezb_af_ep_desc_t;
typedef void *ezb_zcl_cluster_desc_t;
typedef int ezb_zha_on_off_switch_config_t;
#define EZB_ZHA_ON_OFF_SWITCH_CONFIG() 0
ezb_af_device_desc_t ezb_af_create_device_desc(void);
ezb_af_ep_desc_t ezb_zha_create_on_off_switch(uint8_t ep, const ezb_zha_on_off_switch_config_t *config);
ezb_zcl_cluster_desc_t ezb_zcl_temperature_measurement_create_cluster_desc(const void *config, int role);
ezb_err_t ezb_af_endpoint_add_cluster_desc(ezb_af_ep_desc_t ep, ezb_zcl_cluster_desc_t cluster);
ezb_err_t ezb_af_device_add_endpoint_desc(ezb_af_device_desc_t device, ezb_af_ep_desc_t ep);
ezb_err_t ezb_af_device_desc_register(ezb_af_device_desc_t device);

typedef struct {
    uint8_t ep_id;
    uint16_t app_profile_id;
    uint8_t app_input_cluster_count;
    uint8_t app_output_cluster_count;
    uint16_t *app_cluster_list;
} ezb_af_simple_desc_t;
typedef struct {
    uint8_t status;
    uint16_t nwk_addr_of_interest;
    uint8_t length;
    ezb_af_simple_desc_t desc;
} ezb_zdp_simple_desc_rsp_field_t;
typedef struct {
    ezb_err_t error;
    ezb_zdp_simple_desc_rsp_field_t *rsp;
} ezb_zdo_simple_desc_req_result_t;
typedef struct {
    uint16_t dst_nwk_addr;
    struct { uint16_t nwk_addr_of_interest; uint8_t endpoint; } field;
    void (*cb)(const ezb_zdo_simple_desc_req_result_t *, void *);
    void *user_ctx;
} ezb_zdo_simple_desc_req_t;

typedef struct {
    uint8_t status;
    uint16_t nwk_addr_of_interest;
    uint8_t active_ep_count;
    uint8_t *active_ep_list;
} ezb_zdp_active_ep_rsp_field_t;
typedef struct {
    ezb_err_t error;
    ezb_zdp_active_ep_rsp_field_t *rsp;
} ezb_zdo_active_ep_req_result_t;
typedef struct {
    uint16_t dst_nwk_addr;
    struct { uint16_t nwk_addr_of_interest; } field;
    void (*cb)(const ezb_zdo_active_ep_req_result_t *, void *);
    void *user_ctx;
} ezb_zdo_active_ep_req_t;

typedef struct {
    uint8_t status;
    ezb_extaddr_t ieee_addr_remote_dev;
    uint16_t nwk_addr_remote_dev;
} ezb_zdp_ieee_addr_rsp_field_t;
typedef struct {
    ezb_err_t error;
    ezb_zdp_ieee_addr_rsp_field_t *rsp;
} ezb_zdo_ieee_addr_req_result_t;
typedef struct {
    uint16_t dst_nwk_addr;
    struct { uint16_t nwk_addr_of_interest; uint8_t request_type; } field;
    void (*cb)(const ezb_zdo_ieee_addr_req_result_t *, void *);
    void *user_ctx;
} ezb_zdo_ieee_addr_req_t;

typedef struct { uint8_t status; } ezb_zdp_bind_rsp_field_t;
typedef struct {
    ezb_err_t error;
    ezb_zdp_bind_rsp_field_t *rsp;
} ezb_zdp_bind_req_result_t;
typedef struct {
    uint16_t dst_nwk_addr;
    struct {
        ezb_extaddr_t src_addr;
        uint8_t src_ep;
        uint16_t cluster_id;
        uint8_t dst_addr_mode;
        ezb_addr_data_t dst_addr;
        uint8_t dst_ep;
    } field;
    void (*cb)(const ezb_zdp_bind_req_result_t *, void *);
    void *user_ctx;
} ezb_zdo_bind_req_t;

ezb_err_t ezb_zdo_simple_desc_req(const ezb_zdo_simple_desc_req_t *request);
ezb_err_t ezb_zdo_active_ep_req(const ezb_zdo_active_ep_req_t *request);
ezb_err_t ezb_zdo_ieee_addr_req(const ezb_zdo_ieee_addr_req_t *request);
ezb_err_t ezb_zdo_bind_req(const ezb_zdo_bind_req_t *request);

typedef struct {
    ezb_address_t src_addr;
    uint8_t src_ep, tsn;
    uint16_t cluster_id, profile_id, manuf_code;
} ezb_zcl_cmd_hdr_t;
typedef struct {
    uint8_t status, tsn;
    ezb_address_t dst_addr;
    uint8_t dst_ep;
    uint16_t cluster_id, profile_id;
} ezb_af_user_cnf_t;
typedef struct {
    ezb_address_t dst_addr;
    uint8_t dst_ep, src_ep;
    uint16_t cluster_id, manuf_code;
    struct { void (*cb)(ezb_af_user_cnf_t *, void *); void *user_ctx; } cnf_ctx;
} ezb_zcl_cmd_ctrl_t;
typedef struct { ezb_zcl_cmd_ctrl_t cmd_ctrl; } ezb_zcl_on_off_cmd_t;
typedef struct {
    ezb_zcl_cmd_ctrl_t cmd_ctrl;
    struct { uint16_t attr_number; uint16_t *attr_field; } payload;
} ezb_zcl_read_attr_cmd_t;
typedef struct {
    uint8_t direction;
    uint16_t attr_id;
    struct {
        uint8_t attr_type;
        uint16_t min_interval, max_interval;
        uint64_t reportable_change;
    } client;
} ezb_zcl_config_report_record_t;
typedef struct {
    ezb_zcl_cmd_ctrl_t cmd_ctrl;
    struct { uint16_t record_number; ezb_zcl_config_report_record_t *record_field; } payload;
} ezb_zcl_config_report_cmd_t;

typedef int ezb_zcl_core_action_callback_id_t;
enum {
    EZB_ZCL_CORE_REPORT_ATTR_CB_ID,
    EZB_ZCL_CORE_READ_ATTR_RSP_CB_ID,
    EZB_ZCL_CORE_DEFAULT_RSP_CB_ID,
    EZB_ZCL_CORE_CONFIG_REPORT_RSP_CB_ID,
};
typedef struct mock_report_variable {
    struct mock_report_variable *next;
    uint16_t attr_id;
    uint8_t attr_type;
    const void *attr_value;
} ezb_zcl_report_attr_variable_t;
typedef struct mock_read_variable {
    struct mock_read_variable *next;
    uint16_t attr_id;
    uint8_t attr_type, status;
    const void *attr_value;
} ezb_zcl_read_attr_rsp_variable_t;
typedef struct mock_config_variable {
    struct mock_config_variable *next;
    uint16_t attr_id;
    uint8_t status;
} ezb_zcl_config_report_rsp_variable_t;
typedef struct {
    struct { const ezb_zcl_cmd_hdr_t *header; ezb_zcl_report_attr_variable_t *variables; } in;
} ezb_zcl_cmd_report_attr_message_t;
typedef struct {
    struct { const ezb_zcl_cmd_hdr_t *header; ezb_zcl_read_attr_rsp_variable_t *variables; } in;
} ezb_zcl_cmd_read_attr_rsp_message_t;
typedef struct {
    struct { const ezb_zcl_cmd_hdr_t *header; ezb_zcl_config_report_rsp_variable_t *variables; } in;
} ezb_zcl_cmd_config_report_rsp_message_t;
typedef struct {
    struct { const ezb_zcl_cmd_hdr_t *header; uint8_t status_code, rsp_to_cmd; } in;
} ezb_zcl_cmd_default_rsp_message_t;

ezb_err_t ezb_zcl_on_off_off_cmd_req(const ezb_zcl_on_off_cmd_t *request);
ezb_err_t ezb_zcl_on_off_on_cmd_req(const ezb_zcl_on_off_cmd_t *request);
ezb_err_t ezb_zcl_on_off_toggle_cmd_req(const ezb_zcl_on_off_cmd_t *request);
ezb_err_t ezb_zcl_read_attr_cmd_req(const ezb_zcl_read_attr_cmd_t *request);
ezb_err_t ezb_zcl_config_report_cmd_req(const ezb_zcl_config_report_cmd_t *request);
void ezb_zcl_core_action_handler_register(void (*handler)(ezb_zcl_core_action_callback_id_t, void *));
bool ezb_zcl_attr_type_is_analog(uint8_t type);
uint16_t ezb_zcl_get_attr_value_size(uint8_t type, const void *value);
