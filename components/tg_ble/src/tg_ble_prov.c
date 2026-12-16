/* BLE provisioning peripheral for TinyGate.
 *
 * While the gateway has no uplink and no terminal attached, it advertises a
 * GATT service carrying the Wi-Fi credential and terminal binding
 * characteristics described in contracts/provisioning.md. Writes are queued
 * for the single application owner through tg_ble_prov_poll().
 */
#include "gatt_internal.h"

#include <stdio.h>
#include <string.h>

#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "os/os_mbuf.h"

#define PROV_EVENT_CAPACITY 8
#define PROV_DATA_MAX 128

#define PROV_CHR_WIFI 1
#define PROV_CHR_STATUS 2
#define PROV_CHR_TERMINAL 3

typedef struct {
    uint8_t kind;
    uint8_t len;
    char data[PROV_DATA_MAX];
} prov_event_t;

static bool s_active;
static bool s_connected;
static bool s_subscribed;
static uint16_t s_conn;
static uint16_t s_status_handle;
static char s_name[24];
static uint32_t s_dropped;
static int32_t s_last_error;
static prov_event_t s_events[PROV_EVENT_CAPACITY];
static unsigned s_head, s_count;

/* 128-bit UUIDs from contracts/provisioning.md, little-endian on air. */
static const ble_uuid128_t s_svc_uuid = BLE_UUID128_INIT(
    0x61, 0x67, 0x79, 0x6e, 0x69, 0x74, 0x7f, 0x9a,
    0x1e, 0x4c, 0x3c, 0x7d, 0x01, 0x00, 0x1a, 0x6f);
static const ble_uuid128_t s_wifi_uuid = BLE_UUID128_INIT(
    0x61, 0x67, 0x79, 0x6e, 0x69, 0x74, 0x7f, 0x9a,
    0x1e, 0x4c, 0x3c, 0x7d, 0x02, 0x00, 0x1a, 0x6f);
static const ble_uuid128_t s_status_uuid = BLE_UUID128_INIT(
    0x61, 0x67, 0x79, 0x6e, 0x69, 0x74, 0x7f, 0x9a,
    0x1e, 0x4c, 0x3c, 0x7d, 0x03, 0x00, 0x1a, 0x6f);
static const ble_uuid128_t s_terminal_uuid = BLE_UUID128_INIT(
    0x61, 0x67, 0x79, 0x6e, 0x69, 0x74, 0x7f, 0x9a,
    0x1e, 0x4c, 0x3c, 0x7d, 0x04, 0x00, 0x1a, 0x6f);

static int prov_access(uint16_t conn_handle, uint16_t attr_handle,
                       struct ble_gatt_access_ctxt *ctxt, void *arg);

static const struct ble_gatt_chr_def s_chrs[] = {
    {
        .uuid = &s_wifi_uuid.u,
        .access_cb = prov_access,
        .arg = (void *)(uintptr_t)PROV_CHR_WIFI,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
    },
    {
        .uuid = &s_status_uuid.u,
        .access_cb = prov_access,
        .arg = (void *)(uintptr_t)PROV_CHR_STATUS,
        .flags = BLE_GATT_CHR_F_NOTIFY,
        .val_handle = &s_status_handle,
    },
    {
        .uuid = &s_terminal_uuid.u,
        .access_cb = prov_access,
        .arg = (void *)(uintptr_t)PROV_CHR_TERMINAL,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
    },
    {0},
};

static const struct ble_gatt_svc_def s_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_svc_uuid.u,
        .characteristics = s_chrs,
    },
    {0},
};

static void queue_write_locked(uint8_t kind, const uint8_t *data, uint16_t len)
{
    if (len > PROV_DATA_MAX) len = PROV_DATA_MAX;
    if (s_count == PROV_EVENT_CAPACITY) {
        ++s_dropped;
        return;
    }
    prov_event_t *event = &s_events[(s_head + s_count) % PROV_EVENT_CAPACITY];
    memset(event, 0, sizeof(*event));
    event->kind = kind;
    event->len = (uint8_t)len;
    if (len) memcpy(event->data, data, len);
    ++s_count;
}

static int prov_access(uint16_t conn_handle, uint16_t attr_handle,
                       struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    uint8_t chr = (uint8_t)(uintptr_t)arg;

    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    if (chr != PROV_CHR_WIFI && chr != PROV_CHR_TERMINAL) {
        return BLE_ATT_ERR_REQ_NOT_SUPPORTED;
    }
    uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
    if (len == 0 || len > PROV_DATA_MAX) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    uint8_t buffer[PROV_DATA_MAX];
    if (os_mbuf_copydata(ctxt->om, 0, len, buffer) != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    portENTER_CRITICAL(&tg_ble_lock);
    queue_write_locked(chr == PROV_CHR_WIFI ? TG_BLE_PROV_WIFI : TG_BLE_PROV_TERMINAL,
                      buffer, len);
    portEXIT_CRITICAL(&tg_ble_lock);
    return 0;
}

static void start_advertising(void);

static int prov_gap(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    bool retry = false;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        portENTER_CRITICAL(&tg_ble_lock);
        if (event->connect.status == 0) {
            s_connected = true;
            s_conn = event->connect.conn_handle;
        } else {
            s_last_error = event->connect.status;
        }
        retry = s_active && !s_connected;
        portEXIT_CRITICAL(&tg_ble_lock);
        if (retry) start_advertising();
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        portENTER_CRITICAL(&tg_ble_lock);
        s_connected = false;
        s_subscribed = false;
        s_conn = 0;
        retry = s_active;
        portEXIT_CRITICAL(&tg_ble_lock);
        if (retry) start_advertising();
        break;
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == s_status_handle) {
            portENTER_CRITICAL(&tg_ble_lock);
            s_subscribed = event->subscribe.cur_notify != 0;
            portEXIT_CRITICAL(&tg_ble_lock);
        }
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        portENTER_CRITICAL(&tg_ble_lock);
        retry = s_active && !s_connected;
        portEXIT_CRITICAL(&tg_ble_lock);
        if (retry) start_advertising();
        break;
    default:
        break;
    }
    return 0;
}

static void start_advertising(void)
{
    struct ble_hs_adv_fields fields = {0};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids128 = &s_svc_uuid;
    fields.num_uuids128 = 1;
    fields.uuids128_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&fields);
    if (rc) {
        s_last_error = rc;
        return;
    }

    struct ble_hs_adv_fields response = {0};
    response.name = (const uint8_t *)s_name;
    response.name_len = (uint8_t)strlen(s_name);
    response.name_is_complete = 1;
    rc = ble_gap_adv_rsp_set_fields(&response);
    if (rc) {
        s_last_error = rc;
        return;
    }

    struct ble_gap_adv_params params = {0};
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    /* Relax provisioning advertising from NimBLE's 30..60 ms default to 200..300 ms
     * so Wi-Fi keeps priority airtime while the phone app still discovers quickly. */
    params.itvl_min = 320;
    params.itvl_max = 480;
    rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, NULL, BLE_HS_FOREVER, &params,
                           prov_gap, NULL);
    if (rc && rc != BLE_HS_EALREADY) {
        s_last_error = rc;
    }
}

esp_err_t tg_ble_prov_start(const char *name)
{
    if (!name || !*name || strlen(name) >= sizeof(s_name)) return ESP_ERR_INVALID_ARG;
    if (!ble_hs_is_enabled()) return ESP_ERR_INVALID_STATE;

    esp_err_t err = ESP_OK;
    portENTER_CRITICAL(&tg_ble_lock);
    if (s_active) {
        err = ESP_ERR_INVALID_STATE;
    } else {
        s_active = true;
        s_connected = false;
        s_subscribed = false;
        s_conn = 0;
        s_head = s_count = 0;
        s_dropped = 0;
        s_last_error = 0;
        snprintf(s_name, sizeof(s_name), "%s", name);
    }
    portEXIT_CRITICAL(&tg_ble_lock);
    if (err != ESP_OK) return err;

    int rc = ble_gatts_count_cfg(s_svcs);
    if (!rc) rc = ble_gatts_add_svcs(s_svcs);
    if (!rc) rc = ble_gatts_start();
    if (rc == BLE_HS_EALREADY) rc = 0;
    if (rc) {
        portENTER_CRITICAL(&tg_ble_lock);
        s_active = false;
        s_last_error = rc;
        portEXIT_CRITICAL(&tg_ble_lock);
        return ESP_FAIL;
    }
    start_advertising();
    portENTER_CRITICAL(&tg_ble_lock);
    rc = s_last_error;
    portEXIT_CRITICAL(&tg_ble_lock);
    return rc ? ESP_FAIL : ESP_OK;
}

esp_err_t tg_ble_prov_stop(void)
{
    portENTER_CRITICAL(&tg_ble_lock);
    bool was_active = s_active;
    uint16_t conn = s_conn;
    bool connected = s_connected;
    s_active = false;
    s_connected = false;
    s_subscribed = false;
    s_conn = 0;
    portEXIT_CRITICAL(&tg_ble_lock);
    if (!was_active) return ESP_OK;
    if (connected) {
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
    } else {
        ble_gap_adv_stop();
    }
    return ESP_OK;
}

esp_err_t tg_ble_prov_poll(tg_ble_prov_event_t *event)
{
    if (!event) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&tg_ble_lock);
    if (!s_count) {
        portEXIT_CRITICAL(&tg_ble_lock);
        return ESP_ERR_NOT_FOUND;
    }
    *event = (tg_ble_prov_event_t){0};
    event->kind = s_events[s_head].kind;
    event->len = s_events[s_head].len;
    memcpy(event->data, s_events[s_head].data, event->len);
    s_head = (s_head + 1) % PROV_EVENT_CAPACITY;
    --s_count;
    portEXIT_CRITICAL(&tg_ble_lock);
    return ESP_OK;
}

esp_err_t tg_ble_prov_status(tg_ble_prov_status_t *status)
{
    if (!status) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&tg_ble_lock);
    *status = (tg_ble_prov_status_t){
        .advertising = s_active && !s_connected,
        .connected = s_connected,
        .subscribed = s_subscribed,
        .connection = s_conn,
        .dropped_events = s_dropped,
        .last_error = s_last_error,
    };
    portEXIT_CRITICAL(&tg_ble_lock);
    return ESP_OK;
}

esp_err_t tg_ble_prov_notify(const char *text)
{
    if (!text) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&tg_ble_lock);
    bool subscribed = s_subscribed && s_connected;
    uint16_t conn = s_conn;
    uint16_t handle = s_status_handle;
    portEXIT_CRITICAL(&tg_ble_lock);
    if (!subscribed || !handle) return ESP_ERR_INVALID_STATE;

    uint16_t len = (uint16_t)strlen(text);
    if (len > PROV_DATA_MAX) len = PROV_DATA_MAX;
    struct os_mbuf *om = ble_hs_mbuf_from_flat(text, len);
    if (!om) return ESP_ERR_NO_MEM;
    int rc = ble_gatts_notify_custom(conn, handle, om);
    if (rc) os_mbuf_free_chain(om);
    return rc ? ESP_FAIL : ESP_OK;
}
