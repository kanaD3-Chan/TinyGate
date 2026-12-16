#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL (-1)
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_INVALID_SIZE 0x104
#define ESP_ERR_NOT_FOUND 0x105
#define ESP_ERR_TIMEOUT 0x107

#define pdPASS 1
#define NIMBLE_HS_STACK_SIZE 4096
#define configMAX_PRIORITIES 25
#define NIMBLE_CORE 0
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))

typedef uint32_t TickType_t;
typedef struct fake_task *TaskHandle_t;
typedef void (*TaskFunction_t)(void *);
typedef enum {eRunning, eSuspended} eTaskState;
typedef unsigned portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(lock) fake_lock_enter(lock)
#define portEXIT_CRITICAL(lock) fake_lock_exit(lock)
void fake_lock_enter(portMUX_TYPE *lock);
void fake_lock_exit(portMUX_TYPE *lock);

int xTaskCreatePinnedToCore(TaskFunction_t entry, const char *name, uint32_t stack,
                            void *arg, unsigned priority, TaskHandle_t *task, int core);
void vTaskSuspend(TaskHandle_t task);
void vTaskDelete(TaskHandle_t task);
eTaskState eTaskGetState(TaskHandle_t task);
TickType_t xTaskGetTickCount(void);
void vTaskDelay(TickType_t ticks);

#define BLE_HS_FOREVER INT32_MAX
#define BLE_HS_EDONE 14
#define BLE_HS_EALREADY 2
#define BLE_HS_ENOTCONN 7
#define BLE_HS_EBADDATA 10
#define BLE_HS_ETIMEOUT 13
#define BLE_HS_ENOMEM 6
#define BLE_HS_ECONTROLLER 12
#define BLE_ERR_REM_USER_CONN_TERM 0x13

#define BLE_GAP_EVENT_CONNECT 0
#define BLE_GAP_EVENT_DISCONNECT 1
#define BLE_GAP_EVENT_DISC 7
#define BLE_GAP_EVENT_DISC_COMPLETE 8
#define BLE_GAP_EVENT_NOTIFY_RX 12

struct os_mbuf {
    const struct os_mbuf *next;
    const uint8_t *data;
    uint16_t length;
    uint16_t pkt_len;
};
#define OS_MBUF_PKTLEN(om) ((om)->pkt_len)
int os_mbuf_copydata(const struct os_mbuf *om, int offset, int len, void *dst);

typedef struct {
    uint8_t type;
    uint8_t val[6];
} ble_addr_t;

struct ble_gap_disc_desc {
    ble_addr_t addr;
    int8_t rssi;
    uint8_t event_type, length_data;
    const uint8_t *data;
};
struct ble_gap_disc_params {
    uint16_t itvl, window;
    unsigned passive : 1;
    unsigned filter_duplicates : 1;
};
struct ble_gap_conn_params {
    uint16_t scan_itvl, scan_window;
    uint16_t itvl_min, itvl_max;
    uint16_t latency, supervision_timeout;
    uint16_t min_ce_len, max_ce_len;
};
struct ble_gap_event {
    int type;
    union {
        struct ble_gap_disc_desc disc;
        struct {int reason;} disc_complete;
        struct {int status; uint16_t conn_handle;} connect;
        struct {int reason; struct {uint16_t conn_handle;} conn;} disconnect;
        struct {uint16_t conn_handle, attr_handle; struct os_mbuf *om;} notify_rx;
    };
};
typedef int ble_gap_event_fn(struct ble_gap_event *event, void *arg);

typedef struct {unsigned value;} ble_uuid_t;
typedef union {ble_uuid_t u;} ble_uuid_any_t;
struct ble_gatt_error {uint16_t status, att_handle;};
struct ble_gatt_svc {uint16_t start_handle, end_handle; ble_uuid_any_t uuid;};
struct ble_gatt_chr {uint16_t def_handle, val_handle; uint8_t properties; ble_uuid_any_t uuid;};
struct ble_gatt_dsc {uint16_t handle; ble_uuid_any_t uuid;};
struct ble_gatt_attr {uint16_t handle; struct os_mbuf *om;};
typedef int ble_gatt_disc_svc_fn(uint16_t, const struct ble_gatt_error *,
                                const struct ble_gatt_svc *, void *);
typedef int ble_gatt_chr_fn(uint16_t, const struct ble_gatt_error *,
                           const struct ble_gatt_chr *, void *);
typedef int ble_gatt_dsc_fn(uint16_t, const struct ble_gatt_error *, uint16_t,
                           const struct ble_gatt_dsc *, void *);
typedef int ble_gatt_attr_fn(uint16_t, const struct ble_gatt_error *,
                            struct ble_gatt_attr *, void *);

extern struct ble_hs_cfg {
    void (*sync_cb)(void);
    void (*reset_cb)(int);
} ble_hs_cfg;

esp_err_t nvs_flash_init(void);
esp_err_t nimble_port_init(void);
esp_err_t nimble_port_deinit(void);
int nimble_port_stop(void);
void nimble_port_run(void);
int ble_hs_is_enabled(void);
int ble_hs_id_infer_auto(int privacy, uint8_t *out_own_addr_type);
int ble_gap_disc(uint8_t, int32_t, const struct ble_gap_disc_params *, ble_gap_event_fn *, void *);
int ble_gap_disc_cancel(void);
int ble_gap_connect(uint8_t, const ble_addr_t *, int32_t, const struct ble_gap_conn_params *,
                    ble_gap_event_fn *, void *);
int ble_gap_conn_cancel(void);
int ble_gap_terminate(uint16_t conn, uint8_t reason);
uint16_t ble_att_mtu(uint16_t conn);
int ble_gattc_disc_all_svcs(uint16_t, ble_gatt_disc_svc_fn *, void *);
int ble_gattc_disc_all_chrs(uint16_t, uint16_t, uint16_t, ble_gatt_chr_fn *, void *);
int ble_gattc_disc_all_dscs(uint16_t, uint16_t, uint16_t, ble_gatt_dsc_fn *, void *);
int ble_gattc_read(uint16_t, uint16_t, ble_gatt_attr_fn *, void *);
int ble_gattc_write_flat(uint16_t, uint16_t, const void *, uint16_t, ble_gatt_attr_fn *, void *);
char *ble_uuid_to_str(const ble_uuid_t *uuid, char *dst);

typedef struct {
    ble_gap_event_fn *cb;
    void *arg;
} fake_gap_t;

typedef struct {
    void *arg;
    ble_gatt_disc_svc_fn *svc;
    ble_gatt_chr_fn *chr;
    ble_gatt_dsc_fn *dsc;
    ble_gatt_attr_fn *attr;
    uint16_t conn;
} fake_gatt_t;

extern struct fake_sdk {
    int nvs_error, port_init_error, port_deinit_error, stop_error;
    bool create_fails, sync_during_create, host_enabled, wait_to_start, exit_on_stop;
    unsigned create_calls, stop_calls, delete_calls, deinit_calls;
    TickType_t tick;
    void (*on_delay)(void);
    void (*on_stop)(void);
    void (*on_infer)(void);
    void (*on_scan_cancel)(void);
    void (*on_submit)(void);
    int scan_cancel_error, submit_error;
    bool scan_active;
    uint32_t scan_expiry;
    unsigned scan_calls, scan_cancel_calls;
    fake_gap_t scan, connect;
    fake_gatt_t gatt;
    unsigned write_calls, mtu_calls;
    uint16_t write_len, write_conn, write_handle, mtu_conn, mtu;
    uint8_t write_data[128];
} fake;

void fake_reset(void);
void fake_host_exit(void);
void fake_advance_scan(uint32_t delta);
void fake_gap_event(fake_gap_t cb, struct ble_gap_event *event);
void fake_attr_result(fake_gatt_t cb, int status, struct ble_gatt_attr *attr);
