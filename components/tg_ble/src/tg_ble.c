#include "gatt_internal.h"

#include <string.h>

#include "freertos/task.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "nvs_flash.h"

#define REPORT_CAPACITY 32
#define HOST_WAIT_TIMEOUT_MS 1000

typedef enum {
    PORT_EMPTY,
    PORT_INITIALIZED,
    PORT_FAULT,
} port_phase_t;

typedef enum {
    HOST_ABSENT,
    HOST_STARTING,
    HOST_RUNNING,
    HOST_STOP_PENDING,
    HOST_STOPPING,
    HOST_STOPPED,
    HOST_JOINED,
    HOST_FAULT,
} host_phase_t;

/* The owner task advances the phases. The Host observes them under the lock. */
static port_phase_t s_port;
static host_phase_t s_host;
static esp_err_t s_cleanup_error;
static TaskHandle_t s_host_task;
static bool s_run_returned;

portMUX_TYPE tg_ble_lock = portMUX_INITIALIZER_UNLOCKED;
static tg_ble_status_t s_status;
static tg_ble_event_t s_reports[REPORT_CAPACITY];
static unsigned s_head, s_count;
static bool s_complete_pending, s_reset_pending;
static int s_complete_reason, s_reset_reason;
static uintptr_t s_last_token, s_scan_token;

bool tg_ble_ready_locked(void)
{
    return s_status.ready;
}

bool tg_ble_scanning_locked(void)
{
    return s_status.scanning;
}

bool tg_ble_initialized_locked(void)
{
    return s_status.initialized;
}

uintptr_t tg_ble_next_token_locked(void)
{
    /* Callback arguments are opaque values, never pointers to reusable slots.
     * Keep them unique even across deinit/init. Zero means exhausted. */
    return s_last_token == UINTPTR_MAX ? 0 : ++s_last_token;
}

static void clear_session_locked(bool clear_statistics)
{
    s_status.ready = false;
    s_status.scanning = false;
    s_scan_token = 0;
    s_head = s_count = 0;
    s_complete_pending = s_reset_pending = false;
    tg_gatt_clear_locked(clear_statistics);
}

static void on_sync(void)
{
    portENTER_CRITICAL(&tg_ble_lock);
    /* The task can run before xTaskCreatePinnedToCore() returns. */
    if (s_host == HOST_STARTING || s_host == HOST_RUNNING) {
        s_status.ready = true;
    }
    portEXIT_CRITICAL(&tg_ble_lock);
}

static void on_reset(int reason)
{
    portENTER_CRITICAL(&tg_ble_lock);
    if (s_host == HOST_STARTING || s_host == HOST_RUNNING) {
        clear_session_locked(false);
        s_status.last_host_error = reason;
        s_reset_reason = reason;
        s_reset_pending = true;
    }
    portEXIT_CRITICAL(&tg_ble_lock);
}

static void complete_scan_locked(uintptr_t token, int reason)
{
    if (s_status.scanning && s_scan_token == token) {
        s_status.scanning = false;
        s_complete_reason = reason;
        s_complete_pending = true;
    }
}

static int on_scan_gap(struct ble_gap_event *event, void *arg)
{
    uintptr_t token = (uintptr_t)arg;
    portENTER_CRITICAL(&tg_ble_lock);
    if (s_status.scanning && s_scan_token == token) {
        if (event->type == BLE_GAP_EVENT_DISC_COMPLETE) {
            complete_scan_locked(token, event->disc_complete.reason);
        } else if (event->type == BLE_GAP_EVENT_DISC) {
            if (s_count < REPORT_CAPACITY) {
                const struct ble_gap_disc_desc *disc = &event->disc;
                tg_ble_event_t *report = &s_reports[(s_head + s_count) % REPORT_CAPACITY];
                *report = (tg_ble_event_t){
                    .kind = TG_BLE_EVENT_REPORT,
                    .address_type = disc->addr.type,
                    .rssi = disc->rssi,
                    .advertising_type = disc->event_type,
                    .data_len = disc->length_data > TG_BLE_ADV_MAX_LEN
                                    ? TG_BLE_ADV_MAX_LEN : disc->length_data,
                };
                memcpy(report->address, disc->addr.val, sizeof(report->address));
                if (report->data_len) {
                    memcpy(report->data, disc->data, report->data_len);
                }
                ++s_count;
            } else if (s_status.dropped_reports != UINT32_MAX) {
                ++s_status.dropped_reports;
            }
        }
    }
    portEXIT_CRITICAL(&tg_ble_lock);
    return 0;
}

static void host_task(void *arg)
{
    (void)arg;
    nimble_port_run();
    portENTER_CRITICAL(&tg_ble_lock);
    s_run_returned = true;
    if (s_host == HOST_STARTING || s_host == HOST_RUNNING) clear_session_locked(false);
    portEXIT_CRITICAL(&tg_ble_lock);
    /* The owner deletes the parked task after observing it suspended. */
    vTaskSuspend(NULL);
}

static esp_err_t release_port(void)
{
    esp_err_t err = nimble_port_deinit();
    if (err != ESP_OK) {
        /* SDK teardown can fail after freeing Host resources. Its public
         * API cannot resume at the failing controller/port step. */
        s_port = PORT_FAULT;
        s_cleanup_error = err == ESP_ERR_INVALID_STATE ? ESP_FAIL : err;
        return s_cleanup_error;
    }
    s_port = PORT_EMPTY;
    s_cleanup_error = ESP_OK;
    s_host = HOST_ABSENT;
    return ESP_OK;
}

esp_err_t tg_ble_init(void)
{
    if (s_cleanup_error != ESP_OK) return s_cleanup_error;
    if (s_host == HOST_STOP_PENDING || s_host == HOST_STOPPED) return ESP_ERR_TIMEOUT;
    if (s_port != PORT_EMPTY) return ESP_ERR_INVALID_STATE;

    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) return err;
    err = nimble_port_init();
    if (err != ESP_OK) {
        /* The SDK can hide a rollback failure during combined port init. */
        s_port = PORT_FAULT;
        s_cleanup_error = err == ESP_ERR_INVALID_STATE ? ESP_FAIL : err;
        return s_cleanup_error;
    }
    s_port = PORT_INITIALIZED;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    portENTER_CRITICAL(&tg_ble_lock);
    s_status = (tg_ble_status_t){0};
    clear_session_locked(true);
    s_run_returned = false;
    s_host = HOST_STARTING;
    portEXIT_CRITICAL(&tg_ble_lock);

    /* Match the ESP-IDF v6.1 wrapper's task parameters and check allocation. */
    if (xTaskCreatePinnedToCore(host_task, "nimble_host", NIMBLE_HS_STACK_SIZE,
                                NULL, configMAX_PRIORITIES - 4, &s_host_task,
                                NIMBLE_CORE) != pdPASS) {
        portENTER_CRITICAL(&tg_ble_lock);
        s_host = HOST_ABSENT;
        clear_session_locked(false);
        portEXIT_CRITICAL(&tg_ble_lock);
        err = release_port();
        return err == ESP_OK ? ESP_ERR_NO_MEM : err;
    }

    portENTER_CRITICAL(&tg_ble_lock);
    s_host = HOST_RUNNING;
    s_status.initialized = true;
    portEXIT_CRITICAL(&tg_ble_lock);
    return ESP_OK;
}

esp_err_t tg_ble_scan_start(const tg_ble_scan_config_t *config)
{
    if (!config || !config->duration_ms || config->duration_ms >= BLE_HS_FOREVER ||
        config->interval_units < 4 || config->interval_units > 0x4000 ||
        config->window_units < 4 || config->window_units > config->interval_units)
        return ESP_ERR_INVALID_ARG;

    portENTER_CRITICAL(&tg_ble_lock);
    /* Consume the previous session's data/completion before starting another. */
    bool allowed = s_status.ready && !s_status.scanning && !tg_gatt_connecting_locked() &&
                   !s_complete_pending && !s_reset_pending && !s_count;
    uintptr_t token = allowed ? tg_ble_next_token_locked() : 0;
    if (token) {
        s_scan_token = token;
        s_status.scanning = true;
    }
    portEXIT_CRITICAL(&tg_ble_lock);
    if (!allowed) return ESP_ERR_INVALID_STATE;
    if (!token) return ESP_FAIL;

    uint8_t own_address_type;
    int rc = ble_hs_id_infer_auto(0, &own_address_type);
    if (!rc) {
        portENTER_CRITICAL(&tg_ble_lock);
        bool current = s_scan_token == token;
        portEXIT_CRITICAL(&tg_ble_lock);
        if (!current) return ESP_FAIL;
        struct ble_gap_disc_params params = {
            .itvl = config->interval_units,
            .window = config->window_units,
            .passive = !config->active,
            .filter_duplicates = config->filter_duplicates,
        };
        rc = ble_gap_disc(own_address_type, (int32_t)config->duration_ms,
                          &params, on_scan_gap, (void *)token);
    }
    if (rc) {
        portENTER_CRITICAL(&tg_ble_lock);
        if (s_scan_token == token && s_status.scanning) {
            s_status.scanning = false;
            s_scan_token = 0;
            s_status.last_host_error = rc;
        }
        portEXIT_CRITICAL(&tg_ble_lock);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t tg_ble_poll_event(tg_ble_event_t *event)
{
    if (!event) return ESP_ERR_INVALID_ARG;
    esp_err_t result = ESP_OK;
    portENTER_CRITICAL(&tg_ble_lock);
    *event = (tg_ble_event_t){0};
    if (!s_status.initialized) {
        result = ESP_ERR_INVALID_STATE;
    } else if (s_reset_pending) {
        event->kind = TG_BLE_EVENT_RESET;
        event->reason = s_reset_reason;
        s_reset_pending = false;
    } else if (s_count) {
        *event = s_reports[s_head];
        s_head = (s_head + 1) % REPORT_CAPACITY;
        --s_count;
    } else if (s_complete_pending) {
        event->kind = TG_BLE_EVENT_COMPLETE;
        event->reason = s_complete_reason;
        s_complete_pending = false;
    } else {
        result = ESP_ERR_NOT_FOUND;
    }
    portEXIT_CRITICAL(&tg_ble_lock);
    return result;
}

esp_err_t tg_ble_scan_stop(void)
{
    portENTER_CRITICAL(&tg_ble_lock);
    bool ready = s_status.ready;
    uintptr_t token = s_status.scanning ? s_scan_token : 0;
    portEXIT_CRITICAL(&tg_ble_lock);
    if (!ready) return ESP_ERR_INVALID_STATE;
    if (!token) return ESP_OK;

    int rc = ble_gap_disc_cancel();
    bool stopped = rc == 0 || rc == BLE_HS_EALREADY;
    portENTER_CRITICAL(&tg_ble_lock);
    if (stopped) {
        /* Manual cancellation has no callback. A natural completion already
         * published for this token wins. Reset invalidates the token. */
        complete_scan_locked(token, 0);
    } else if (s_scan_token == token && s_status.scanning) {
        s_status.last_host_error = rc;
    }
    portEXIT_CRITICAL(&tg_ble_lock);
    return stopped ? ESP_OK : ESP_FAIL;
}

esp_err_t tg_ble_get_status(tg_ble_status_t *status)
{
    if (!status) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&tg_ble_lock);
    *status = s_status;
    portEXIT_CRITICAL(&tg_ble_lock);
    return ESP_OK;
}

static bool host_returned(void)
{
    portENTER_CRITICAL(&tg_ble_lock);
    bool returned = s_run_returned;
    portEXIT_CRITICAL(&tg_ble_lock);
    return returned;
}

static bool host_wait_expired(TickType_t start)
{
    return (TickType_t)(xTaskGetTickCount() - start) >= pdMS_TO_TICKS(HOST_WAIT_TIMEOUT_MS);
}

static esp_err_t wait_for_host_start(void)
{
    /* SDK startup is queued by port_init. Stop would return EALREADY before
     * the Host processes it. Host enablement precedes controller sync. */
    const TickType_t start = xTaskGetTickCount();
    for (;;) {
        if (host_returned()) return ESP_FAIL;
        if (ble_hs_is_enabled()) return ESP_OK;
        if (host_wait_expired(start)) return ESP_ERR_TIMEOUT;
        vTaskDelay(1);
    }
}

static esp_err_t join_host(void)
{
    const TickType_t start = xTaskGetTickCount();
    for (;;) {
        if (host_returned() && eTaskGetState(s_host_task) == eSuspended) {
            vTaskDelete(s_host_task);
            s_host_task = NULL;
            return ESP_OK;
        }
        if (host_wait_expired(start)) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }
}

esp_err_t tg_ble_deinit(void)
{
    if (s_cleanup_error != ESP_OK) return s_cleanup_error;
    if (s_port == PORT_EMPTY) return ESP_ERR_INVALID_STATE;

    if (s_host == HOST_RUNNING) {
        portENTER_CRITICAL(&tg_ble_lock);
        s_host = HOST_STOP_PENDING;
        s_status.initialized = false;
        clear_session_locked(false);
        portEXIT_CRITICAL(&tg_ble_lock);
    }
    if (s_host == HOST_STOP_PENDING) {
        esp_err_t err = wait_for_host_start();
        if (err == ESP_ERR_TIMEOUT) return err;
        if (err != ESP_OK) {
            portENTER_CRITICAL(&tg_ble_lock);
            s_host = HOST_FAULT;
            portEXIT_CRITICAL(&tg_ble_lock);
            s_cleanup_error = err;
            return err;
        }
        portENTER_CRITICAL(&tg_ble_lock);
        s_host = HOST_STOPPING;
        portEXIT_CRITICAL(&tg_ble_lock);
        int rc = nimble_port_stop();
        portENTER_CRITICAL(&tg_ble_lock);
        s_host = rc ? HOST_FAULT : HOST_STOPPED;
        if (rc) s_status.last_host_error = rc;
        portEXIT_CRITICAL(&tg_ble_lock);
        if (rc) {
            s_cleanup_error = ESP_FAIL;
            return s_cleanup_error;
        }
    }
    if (s_host == HOST_STOPPED) {
        esp_err_t err = join_host();
        if (err != ESP_OK) return err;
        portENTER_CRITICAL(&tg_ble_lock);
        s_host = HOST_JOINED;
        portEXIT_CRITICAL(&tg_ble_lock);
    }
    esp_err_t err = release_port();
    if (err == ESP_OK) {
        portENTER_CRITICAL(&tg_ble_lock);
        s_status = (tg_ble_status_t){0};
        tg_gatt_clear_locked(true);
        portEXIT_CRITICAL(&tg_ble_lock);
    }
    return err;
}
