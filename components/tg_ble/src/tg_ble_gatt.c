#include "gatt_internal.h"

#include <string.h>

#include "host/ble_hs.h"
#include "os/os_mbuf.h"

#define LINK_CAPACITY 2
#define GATT_CAPACITY 32
#define GATT_VALUE_CAPACITY (sizeof(((tg_ble_gatt_event_t *)0)->data))

typedef enum {
    LINK_FREE,
    LINK_UP,
    LINK_LOST,  /* GATT reported ENOTCONN; GAP disconnect is still due. */
    LINK_DOWN,  /* GAP disconnect arrived; keep any undelivered completion. */
} link_state_t;

typedef enum {
    OP_IDLE,
    OP_SUBMITTING,
    OP_EARLY_DONE,
    OP_ACTIVE,
    OP_QUEUED,
} operation_state_t;

typedef struct {
    uintptr_t token;
    uint32_t request_id;
    operation_state_t state;
    int early_status;
    unsigned queue_index;
} operation_t;

typedef struct {
    uintptr_t token;
    uint16_t handle;
    link_state_t state;
    int disconnect_reason;
    operation_t operation;
} link_t;

static link_t s_links[LINK_CAPACITY];
static uintptr_t s_connect_token;
static tg_ble_gatt_event_t s_queue[GATT_CAPACITY];
static unsigned s_head, s_count, s_done_count;
static uint32_t s_dropped_events;

bool tg_gatt_connecting_locked(void)
{
    return s_connect_token != 0;
}

void tg_gatt_clear_locked(bool clear_statistics)
{
    memset(s_links, 0, sizeof(s_links));
    s_connect_token = 0;
    s_head = s_count = s_done_count = 0;
    if (clear_statistics) s_dropped_events = 0;
}

static link_t *free_link_locked(void)
{
    for (unsigned i = 0; i < LINK_CAPACITY; ++i) {
        if (s_links[i].state == LINK_FREE) return &s_links[i];
    }
    return NULL;
}

static link_t *live_link_locked(uint16_t conn)
{
    for (unsigned i = 0; i < LINK_CAPACITY; ++i) {
        if (s_links[i].state == LINK_UP && s_links[i].handle == conn) return &s_links[i];
    }
    return NULL;
}

static link_t *operation_link_locked(uint16_t conn, uintptr_t token)
{
    for (unsigned i = 0; i < LINK_CAPACITY; ++i) {
        if (s_links[i].handle == conn && s_links[i].operation.token == token &&
            token != 0) {
            return &s_links[i];
        }
    }
    return NULL;
}

static esp_err_t result(int rc)
{
    return rc == 0 ? ESP_OK : ESP_FAIL;
}

static unsigned append_event_locked(const tg_ble_gatt_event_t *event)
{
    unsigned index = (s_head + s_count) % GATT_CAPACITY;
    s_queue[index] = *event;
    ++s_count;
    return index;
}

static void emit_locked(const tg_ble_gatt_event_t *event)
{
    /* One position per link is reserved for OPERATION_DONE. */
    if (s_count - s_done_count < GATT_CAPACITY - LINK_CAPACITY) {
        append_event_locked(event);
    } else if (s_dropped_events != UINT32_MAX) {
        ++s_dropped_events;
    }
}

static void queue_done_locked(link_t *link, int status)
{
    operation_t *op = &link->operation;
    op->queue_index = append_event_locked(&(tg_ble_gatt_event_t){
        .kind = TG_BLE_OPERATION_DONE,
        .connection = link->handle,
        .request_id = op->request_id,
        .status = status == BLE_HS_EDONE ? 0 : status,
    });
    op->state = OP_QUEUED;
    ++s_done_count;
}

static void publish_unlink_locked(link_t *link)
{
    emit_locked(&(tg_ble_gatt_event_t){
        .kind = TG_BLE_UNLINK,
        .connection = link->handle,
        .status = link->disconnect_reason,
    });
    if (link->operation.state == OP_IDLE) *link = (link_t){0};
}

static void finish_locked(link_t *link, int status)
{
    if (status == BLE_HS_ENOTCONN && link->state == LINK_UP) {
        link->state = LINK_LOST;
    }
    operation_t *op = &link->operation;
    if (op->state == OP_SUBMITTING) {
        op->state = OP_EARLY_DONE;
        op->early_status = status;
    } else if (op->state == OP_ACTIVE) {
        queue_done_locked(link, status);
    }
}

static void gatt_result(uint16_t conn, void *ctx, tg_ble_gatt_event_t *event,
                        bool terminal, int status)
{
    portENTER_CRITICAL(&tg_ble_lock);
    link_t *link = operation_link_locked(conn, (uintptr_t)ctx);
    if (link && (link->operation.state == OP_SUBMITTING || link->operation.state == OP_ACTIVE)) {
        if (event) {
            event->request_id = link->operation.request_id;
            emit_locked(event);
        }
        if (terminal) finish_locked(link, status);
    }
    portEXIT_CRITICAL(&tg_ble_lock);
}

static esp_err_t begin(uint16_t conn, uint32_t id, void **ctx)
{
    if (!id) return ESP_ERR_INVALID_ARG;

    esp_err_t err = ESP_ERR_INVALID_STATE;
    portENTER_CRITICAL(&tg_ble_lock);
    link_t *link = live_link_locked(conn);
    if (link && link->operation.state == OP_IDLE) {
        uintptr_t token = tg_ble_next_token_locked();
        if (token) {
            link->operation = (operation_t){
                .token = token, .request_id = id, .state = OP_SUBMITTING,
            };
            *ctx = (void *)token;
            err = ESP_OK;
        } else {
            err = ESP_FAIL;
        }
    }
    portEXIT_CRITICAL(&tg_ble_lock);
    return err;
}

static void settle_submission(uint16_t conn, void *ctx, bool accepted)
{
    portENTER_CRITICAL(&tg_ble_lock);
    link_t *link = operation_link_locked(conn, (uintptr_t)ctx);
    if (link) {
        operation_t *op = &link->operation;
        if (!accepted) {
            /* The synchronous return is the only completion for rejection. */
            *op = (operation_t){0};
        } else if (op->state == OP_EARLY_DONE) {
            queue_done_locked(link, op->early_status);
        } else {
            op->state = OP_ACTIVE;
        }
        /* If disconnect arrived inside submission, preserve DONE before UNLINK. */
        if (link->state == LINK_DOWN) publish_unlink_locked(link);
    }
    portEXIT_CRITICAL(&tg_ble_lock);
}

static esp_err_t submit(uint16_t conn, void *ctx, int rc)
{
    settle_submission(conn, ctx, rc == 0);
    return result(rc);
}

static void copy_value(tg_ble_gatt_event_t *event, const struct os_mbuf *om)
{
    uint16_t length = OS_MBUF_PKTLEN(om);
    event->truncated = length > GATT_VALUE_CAPACITY;
    event->data_len = event->truncated ? GATT_VALUE_CAPACITY : length;
    if (os_mbuf_copydata(om, 0, event->data_len, event->data)) {
        event->status = BLE_HS_EBADDATA;
        event->data_len = 0;
        event->truncated = false;
        memset(event->data, 0, sizeof(event->data));
    }
}

static void disconnect_locked(link_t *link, int reason)
{
    link->state = LINK_DOWN;
    link->disconnect_reason = reason;
    if (link->operation.state == OP_SUBMITTING || link->operation.state == OP_ACTIVE) {
        finish_locked(link, BLE_HS_ENOTCONN);
    }
    if (link->operation.state != OP_EARLY_DONE) publish_unlink_locked(link);
}

static int link_gap(struct ble_gap_event *event, void *arg)
{
    uintptr_t token = (uintptr_t)arg;
    if (event->type == BLE_GAP_EVENT_CONNECT) {
        portENTER_CRITICAL(&tg_ble_lock);
        if (token && s_connect_token == token) {
            s_connect_token = 0;
            if (!event->connect.status) {
                /* The pending connect owns the last available slot. */
                link_t *link = free_link_locked();
                *link = (link_t){
                    .token = token, .handle = event->connect.conn_handle, .state = LINK_UP,
                };
            }
            emit_locked(&(tg_ble_gatt_event_t){
                .kind = TG_BLE_LINK,
                .connection = event->connect.conn_handle,
                .status = event->connect.status,
            });
        }
        portEXIT_CRITICAL(&tg_ble_lock);
        return 0;
    }

    if (event->type != BLE_GAP_EVENT_DISCONNECT && event->type != BLE_GAP_EVENT_NOTIFY_RX) {
        return 0;
    }
    tg_ble_gatt_event_t notification = {0};
    uint16_t conn;
    if (event->type == BLE_GAP_EVENT_NOTIFY_RX) {
        conn = event->notify_rx.conn_handle;
        notification.kind = TG_BLE_NOTIFICATION;
        notification.connection = conn;
        notification.handle = event->notify_rx.attr_handle;
        copy_value(&notification, event->notify_rx.om);
    } else {
        conn = event->disconnect.conn.conn_handle;
    }

    portENTER_CRITICAL(&tg_ble_lock);
    for (unsigned i = 0; i < LINK_CAPACITY; ++i) {
        link_t *link = &s_links[i];
        if (link->token != token || link->handle != conn) continue;
        if (event->type == BLE_GAP_EVENT_DISCONNECT &&
            (link->state == LINK_UP || link->state == LINK_LOST)) {
            disconnect_locked(link, event->disconnect.reason);
        } else if (event->type == BLE_GAP_EVENT_NOTIFY_RX && link->state == LINK_UP) {
            emit_locked(&notification);
        }
        break;
    }
    portEXIT_CRITICAL(&tg_ble_lock);
    return 0;
}

esp_err_t tg_ble_connect(const uint8_t address[6], uint8_t type)
{
    if (!address || type > 3) return ESP_ERR_INVALID_ARG;

    portENTER_CRITICAL(&tg_ble_lock);
    bool allowed = tg_ble_ready_locked() && !tg_ble_scanning_locked() &&
                   !s_connect_token && free_link_locked();
    uintptr_t token = allowed ? tg_ble_next_token_locked() : 0;
    if (token) s_connect_token = token;
    portEXIT_CRITICAL(&tg_ble_lock);
    if (!allowed) return ESP_ERR_INVALID_STATE;
    if (!token) return ESP_FAIL;

    ble_addr_t peer = {.type = type};
    memcpy(peer.val, address, sizeof(peer.val));
    uint8_t own;
    int rc = ble_hs_id_infer_auto(0, &own);
    if (!rc) {
        portENTER_CRITICAL(&tg_ble_lock);
        bool current = s_connect_token == token;
        portEXIT_CRITICAL(&tg_ble_lock);
        if (!current) return ESP_FAIL;
        /* Bounded 15% initiation scan duty (15 ms / 100 ms) and 60..100 ms
         * connection interval preserve contiguous Wi-Fi windows under 3-radio coex. */
        const struct ble_gap_conn_params params = {
            .scan_itvl = 160,
            .scan_window = 24,
            .itvl_min = 48,
            .itvl_max = 80,
            .latency = 0,
            .supervision_timeout = 500,
            .min_ce_len = 0,
            .max_ce_len = 0,
        };
        rc = ble_gap_connect(own, &peer, 10000, &params, link_gap, (void *)token);
    }
    if (rc) {
        portENTER_CRITICAL(&tg_ble_lock);
        if (s_connect_token == token) s_connect_token = 0;
        portEXIT_CRITICAL(&tg_ble_lock);
    }
    return result(rc);
}

esp_err_t tg_ble_connect_cancel(void)
{
    tg_ble_status_t status;
    tg_ble_get_status(&status);
    if (!status.ready) return ESP_ERR_INVALID_STATE;
    return result(ble_gap_conn_cancel());
}

esp_err_t tg_ble_disconnect(uint16_t conn)
{
    portENTER_CRITICAL(&tg_ble_lock);
    bool exists = live_link_locked(conn) != NULL;
    portEXIT_CRITICAL(&tg_ble_lock);
    if (!exists) return ESP_ERR_INVALID_STATE;
    return result(ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM));
}

static int service_cb(uint16_t conn, const struct ble_gatt_error *err,
                      const struct ble_gatt_svc *svc, void *ctx)
{
    if (err->status) {
        gatt_result(conn, ctx, NULL, true, err->status);
    } else {
        tg_ble_gatt_event_t event = {
            .kind = TG_BLE_SERVICE, .connection = conn,
            .handle = svc->start_handle, .end_handle = svc->end_handle,
        };
        ble_uuid_to_str(&svc->uuid.u, event.uuid);
        gatt_result(conn, ctx, &event, false, 0);
    }
    return 0;
}

static int chr_cb(uint16_t conn, const struct ble_gatt_error *err,
                  const struct ble_gatt_chr *chr, void *ctx)
{
    if (err->status) {
        gatt_result(conn, ctx, NULL, true, err->status);
    } else {
        tg_ble_gatt_event_t event = {
            .kind = TG_BLE_CHARACTERISTIC, .connection = conn, .handle = chr->val_handle,
            .end_handle = chr->def_handle, .properties = chr->properties,
        };
        ble_uuid_to_str(&chr->uuid.u, event.uuid);
        gatt_result(conn, ctx, &event, false, 0);
    }
    return 0;
}

static int dsc_cb(uint16_t conn, const struct ble_gatt_error *err, uint16_t chr_handle,
                  const struct ble_gatt_dsc *dsc, void *ctx)
{
    (void)chr_handle;
    if (err->status) {
        gatt_result(conn, ctx, NULL, true, err->status);
    } else {
        tg_ble_gatt_event_t event = {
            .kind = TG_BLE_DESCRIPTOR, .connection = conn, .handle = dsc->handle,
        };
        ble_uuid_to_str(&dsc->uuid.u, event.uuid);
        gatt_result(conn, ctx, &event, false, 0);
    }
    return 0;
}

static int read_cb(uint16_t conn, const struct ble_gatt_error *err,
                   struct ble_gatt_attr *attr, void *ctx)
{
    if (err->status || !attr || !attr->om) {
        gatt_result(conn, ctx, NULL, true, err->status ? err->status : BLE_HS_EBADDATA);
    } else {
        tg_ble_gatt_event_t event = {
            .kind = TG_BLE_VALUE, .connection = conn, .handle = attr->handle,
        };
        copy_value(&event, attr->om);
        gatt_result(conn, ctx, &event, true, event.status);
    }
    return 0;
}

static int write_cb(uint16_t conn, const struct ble_gatt_error *err,
                    struct ble_gatt_attr *attr, void *ctx)
{
    (void)attr;
    gatt_result(conn, ctx, NULL, true, err->status);
    return 0;
}

esp_err_t tg_ble_services(uint16_t conn, uint32_t id)
{
    void *ctx;
    esp_err_t err = begin(conn, id, &ctx);
    if (err != ESP_OK) return err;
    return submit(conn, ctx, ble_gattc_disc_all_svcs(conn, service_cb, ctx));
}

esp_err_t tg_ble_characteristics(uint16_t conn, uint16_t start, uint16_t end, uint32_t id)
{
    if (!start || start > end) return ESP_ERR_INVALID_ARG;
    void *ctx;
    esp_err_t err = begin(conn, id, &ctx);
    if (err != ESP_OK) return err;
    return submit(conn, ctx, ble_gattc_disc_all_chrs(conn, start, end, chr_cb, ctx));
}

esp_err_t tg_ble_descriptors(uint16_t conn, uint16_t start, uint16_t end, uint32_t id)
{
    if (!start || start >= end) return ESP_ERR_INVALID_ARG;
    void *ctx;
    esp_err_t err = begin(conn, id, &ctx);
    if (err != ESP_OK) return err;
    return submit(conn, ctx, ble_gattc_disc_all_dscs(conn, start, end, dsc_cb, ctx));
}

esp_err_t tg_ble_read(uint16_t conn, uint16_t handle, uint32_t id)
{
    if (!handle) return ESP_ERR_INVALID_ARG;
    void *ctx;
    esp_err_t err = begin(conn, id, &ctx);
    if (err != ESP_OK) return err;
    return submit(conn, ctx, ble_gattc_read(conn, handle, read_cb, ctx));
}

esp_err_t tg_ble_write(uint16_t conn, uint16_t handle, const uint8_t *data, uint16_t length,
                       uint32_t id)
{
    if (!handle || !data || !length || !id) return ESP_ERR_INVALID_ARG;
    if (length > GATT_VALUE_CAPACITY) return ESP_ERR_INVALID_SIZE;
    void *ctx;
    esp_err_t err = begin(conn, id, &ctx);
    if (err != ESP_OK) return err;

    uint16_t mtu = ble_att_mtu(conn);
    uint16_t payload_limit = mtu > 3 ? mtu - 3 : 0;
    if (length > payload_limit) {
        settle_submission(conn, ctx, false);
        return ESP_ERR_INVALID_SIZE;
    }

    portENTER_CRITICAL(&tg_ble_lock);
    link_t *link = operation_link_locked(conn, (uintptr_t)ctx);
    bool current = link && link->state == LINK_UP;
    portEXIT_CRITICAL(&tg_ble_lock);
    if (!current) {
        settle_submission(conn, ctx, false);
        return ESP_FAIL;
    }
    return submit(conn, ctx, ble_gattc_write_flat(conn, handle, data, length, write_cb, ctx));
}

esp_err_t tg_ble_subscribe(uint16_t conn, uint16_t handle, uint8_t mode, uint32_t id)
{
    if (mode > 2) return ESP_ERR_INVALID_ARG;
    const uint8_t data[] = {mode, 0};
    return tg_ble_write(conn, handle, data, sizeof(data), id);
}

esp_err_t tg_ble_poll_gatt(tg_ble_gatt_event_t *event)
{
    if (!event) return ESP_ERR_INVALID_ARG;
    esp_err_t err = ESP_ERR_NOT_FOUND;
    portENTER_CRITICAL(&tg_ble_lock);
    if (!tg_ble_initialized_locked()) {
        err = ESP_ERR_INVALID_STATE;
    } else if (s_count) {
        unsigned index = s_head;
        *event = s_queue[index];
        s_head = (s_head + 1) % GATT_CAPACITY;
        --s_count;
        if (event->kind == TG_BLE_OPERATION_DONE) {
            --s_done_count;
            for (unsigned i = 0; i < LINK_CAPACITY; ++i) {
                link_t *link = &s_links[i];
                if (link->operation.state == OP_QUEUED && link->operation.queue_index == index) {
                    link->operation = (operation_t){0};
                    if (link->state == LINK_DOWN) *link = (link_t){0};
                    break;
                }
            }
        }
        err = ESP_OK;
    }
    portEXIT_CRITICAL(&tg_ble_lock);
    return err;
}

esp_err_t tg_ble_get_links(tg_ble_links_t *status)
{
    if (!status) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&tg_ble_lock);
    *status = (tg_ble_links_t){
        .connecting = s_connect_token != 0, .dropped_events = s_dropped_events,
    };
    for (unsigned i = 0; i < LINK_CAPACITY; ++i) {
        bool live = s_links[i].state == LINK_UP;
        status->handles[i] = live ? s_links[i].handle : UINT16_MAX;
        if (live) ++status->links;
    }
    portEXIT_CRITICAL(&tg_ble_lock);
    return ESP_OK;
}
