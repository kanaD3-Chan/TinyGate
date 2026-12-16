#include "fake_sdk.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

struct fake_sdk fake;
struct ble_hs_cfg ble_hs_cfg;

struct fake_task {
    TaskFunction_t entry;
    void *arg;
    bool running, in_entry, suspended;
};
static struct fake_task host;
static bool locked;

void fake_reset(void)
{
    assert(!locked && !host.running);
    fake = (struct fake_sdk){.exit_on_stop = true, .mtu = 23};
    ble_hs_cfg = (struct ble_hs_cfg){0};
    host = (struct fake_task){0};
}

void fake_lock_enter(portMUX_TYPE *lock)
{
    assert(!locked && !*lock);
    *lock = 1;
    locked = true;
}

void fake_lock_exit(portMUX_TYPE *lock)
{
    assert(locked && *lock);
    *lock = 0;
    locked = false;
}

int xTaskCreatePinnedToCore(TaskFunction_t entry, const char *name, uint32_t stack,
                            void *arg, unsigned priority, TaskHandle_t *task, int core)
{
    assert(!locked && !host.running);
    assert(!strcmp(name, "nimble_host") && stack == 4096 && priority == 21 && core == 0);
    ++fake.create_calls;
    if (fake.create_fails) return 0;
    host = (struct fake_task){.entry = entry, .arg = arg, .running = true};
    *task = &host;
    fake.host_enabled = !fake.wait_to_start;
    if (fake.sync_during_create) ble_hs_cfg.sync_cb();
    return pdPASS;
}

void vTaskSuspend(TaskHandle_t task)
{
    assert(!locked && !task && host.in_entry);
    host.suspended = true;
}

void vTaskDelete(TaskHandle_t task)
{
    assert(!locked && task == &host && host.suspended && !host.in_entry);
    host.running = false;
    ++fake.delete_calls;
}

eTaskState eTaskGetState(TaskHandle_t task)
{
    assert(!locked && task == &host && host.running);
    return host.suspended ? eSuspended : eRunning;
}

TickType_t xTaskGetTickCount(void)
{
    assert(!locked);
    return fake.tick;
}

void vTaskDelay(TickType_t ticks)
{
    assert(!locked);
    fake.tick += ticks;
    if (fake.on_delay) fake.on_delay();
}

esp_err_t nvs_flash_init(void)
{
    assert(!locked);
    return fake.nvs_error;
}

esp_err_t nimble_port_init(void)
{
    assert(!locked && !host.running);
    return fake.port_init_error;
}

esp_err_t nimble_port_deinit(void)
{
    assert(!locked && !host.running);
    ++fake.deinit_calls;
    return fake.port_deinit_error;
}

void fake_host_exit(void)
{
    assert(!locked && host.running && !host.suspended && !host.in_entry);
    host.in_entry = true;
    host.entry(host.arg);
    assert(host.suspended);
    host.in_entry = false;
}

void nimble_port_run(void)
{
    assert(!locked && host.running && host.in_entry && fake.stop_calls);
}

int nimble_port_stop(void)
{
    assert(!locked && host.running && !host.suspended && fake.host_enabled);
    ++fake.stop_calls;
    if (fake.on_stop) fake.on_stop();
    if (fake.stop_error) return fake.stop_error;
    fake.host_enabled = false;
    fake.scan_active = false;
    if (fake.exit_on_stop) fake_host_exit();
    return 0;
}

int ble_hs_is_enabled(void)
{
    assert(!locked);
    return fake.host_enabled;
}

void fake_gap_event(fake_gap_t cb, struct ble_gap_event *event)
{
    assert(!locked && cb.cb && cb.arg);
    assert(cb.cb(event, cb.arg) == 0);
}

int ble_hs_id_infer_auto(int privacy, uint8_t *out_own_addr_type)
{
    assert(!locked && !privacy);
    if (fake.on_infer) fake.on_infer();
    *out_own_addr_type = 0;
    return 0;
}

int ble_gap_disc(uint8_t own, int32_t duration, const struct ble_gap_disc_params *params,
                 ble_gap_event_fn *cb, void *arg)
{
    assert(!locked && !fake.scan_active && own == 0);
    assert(duration > 0 && duration < BLE_HS_FOREVER && params->window <= params->itvl);
    fake.scan = (fake_gap_t){cb, arg};
    fake.scan_expiry = fake.tick + (uint32_t)duration;
    fake.scan_active = true;
    ++fake.scan_calls;
    return 0;
}

void fake_advance_scan(uint32_t delta)
{
    fake.tick += delta;
    /* Mirrors the finite scan timer's signed distance across counter wrap. */
    if (fake.scan_active && (int32_t)(fake.scan_expiry - fake.tick) <= 0) {
        fake.scan_active = false;
        fake_gap_event(fake.scan, &(struct ble_gap_event){.type = BLE_GAP_EVENT_DISC_COMPLETE});
    }
}

int ble_gap_disc_cancel(void)
{
    assert(!locked);
    ++fake.scan_cancel_calls;
    if (fake.on_scan_cancel) fake.on_scan_cancel();
    if (fake.scan_cancel_error) return fake.scan_cancel_error;
    if (!fake.scan_active) return BLE_HS_EALREADY;
    fake.scan_active = false;
    return 0;
}

int ble_gap_connect(uint8_t own, const ble_addr_t *peer, int32_t duration,
                    const struct ble_gap_conn_params *params, ble_gap_event_fn *cb, void *arg)
{
    assert(!locked && own == 0 && peer && duration == 10000 && params);
    assert(params->scan_window > 0 && params->scan_window <= params->scan_itvl);
    assert(params->itvl_min > 0 && params->itvl_min <= params->itvl_max);
    fake.connect = (fake_gap_t){cb, arg};
    return 0;
}

int ble_gap_conn_cancel(void)
{
    assert(!locked);
    return 0;
}

int ble_gap_terminate(uint16_t conn, uint8_t reason)
{
    assert(!locked && conn != UINT16_MAX && reason == BLE_ERR_REM_USER_CONN_TERM);
    return 0;
}

static int record_gatt(fake_gatt_t gatt)
{
    assert(!locked && gatt.arg);
    fake.gatt = gatt;
    if (fake.on_submit) fake.on_submit();
    return fake.submit_error;
}

int ble_gattc_disc_all_svcs(uint16_t conn, ble_gatt_disc_svc_fn *cb, void *arg)
{
    return record_gatt((fake_gatt_t){.conn = conn, .svc = cb, .arg = arg});
}

int ble_gattc_disc_all_chrs(uint16_t conn, uint16_t start, uint16_t end,
                           ble_gatt_chr_fn *cb, void *arg)
{
    assert(start && start <= end);
    return record_gatt((fake_gatt_t){.conn = conn, .chr = cb, .arg = arg});
}

int ble_gattc_disc_all_dscs(uint16_t conn, uint16_t start, uint16_t end,
                           ble_gatt_dsc_fn *cb, void *arg)
{
    assert(start && start < end);
    return record_gatt((fake_gatt_t){.conn = conn, .dsc = cb, .arg = arg});
}

int ble_gattc_read(uint16_t conn, uint16_t handle, ble_gatt_attr_fn *cb, void *arg)
{
    assert(handle);
    return record_gatt((fake_gatt_t){.conn = conn, .attr = cb, .arg = arg});
}

void fake_attr_result(fake_gatt_t cb, int status, struct ble_gatt_attr *attr)
{
    assert(!locked && cb.attr);
    assert(cb.attr(cb.conn, &(struct ble_gatt_error){.status = status}, attr, cb.arg) == 0);
}

uint16_t ble_att_mtu(uint16_t conn)
{
    assert(!locked);
    ++fake.mtu_calls;
    fake.mtu_conn = conn;
    return fake.mtu;
}

int ble_gattc_write_flat(uint16_t conn, uint16_t handle, const void *data, uint16_t len,
                        ble_gatt_attr_fn *cb, void *arg)
{
    assert(!locked && len <= sizeof(fake.write_data));
    ++fake.write_calls;
    fake.write_len = len;
    fake.write_conn = conn;
    fake.write_handle = handle;
    memcpy(fake.write_data, data, len);
    return record_gatt((fake_gatt_t){.conn = conn, .attr = cb, .arg = arg});
}

int os_mbuf_copydata(const struct os_mbuf *om, int offset, int len, void *dst)
{
    assert(!locked && offset == 0);
    uint8_t *output = dst;
    while (om && len) {
        int count = om->length < len ? om->length : len;
        memcpy(output, om->data, (size_t)count);
        output += count;
        len -= count;
        om = om->next;
    }
    return len ? -1 : 0;
}

char *ble_uuid_to_str(const ble_uuid_t *uuid, char *dst)
{
    assert(!locked);
    snprintf(dst, 37, "0x%04x", uuid->value);
    return dst;
}
