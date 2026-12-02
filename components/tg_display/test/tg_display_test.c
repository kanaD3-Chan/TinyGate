#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "tg_display.h"

static struct i2c_master_bus_t { bool active; } s_bus;
static struct i2c_master_dev_t { bool active; } s_device;

static struct {
    i2c_master_bus_config_t bus_config;
    i2c_device_config_t device_config;
    uint16_t probed_addresses[2];
    esp_err_t probe_errors[2];
    unsigned probe_calls;
    unsigned transmit_calls;
    unsigned fail_transmit_at;
    unsigned remove_calls;
    unsigned delete_calls;
    esp_err_t remove_error;
    esp_err_t delete_error;
    char last_error_log[128];
} s_fake;

const char *esp_err_to_name(esp_err_t err)
{
    switch (err) {
    case ESP_ERR_INVALID_STATE: return "ESP_ERR_INVALID_STATE";
    case ESP_ERR_NOT_FOUND: return "ESP_ERR_NOT_FOUND";
    case ESP_ERR_TIMEOUT: return "ESP_ERR_TIMEOUT";
    default: return "other SDK error";
    }
}

void mock_log_error(const char *tag, const char *format, ...)
{
    assert(strcmp(tag, "tg_display") == 0);
    va_list args;
    va_start(args, format);
    vsnprintf(s_fake.last_error_log, sizeof(s_fake.last_error_log), format, args);
    va_end(args);
}

esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *config,
                             i2c_master_bus_handle_t *out_bus)
{
    assert(!s_bus.active && !s_device.active);
    s_fake.bus_config = *config;
    s_bus.active = true;
    *out_bus = &s_bus;
    return ESP_OK;
}

esp_err_t i2c_master_probe(i2c_master_bus_handle_t bus, uint16_t address, int timeout_ms)
{
    assert(bus == &s_bus && bus->active && !s_device.active);
    assert(timeout_ms == 100);
    unsigned call = s_fake.probe_calls++;
    assert(call < sizeof(s_fake.probed_addresses) / sizeof(s_fake.probed_addresses[0]));
    s_fake.probed_addresses[call] = address;
    return s_fake.probe_errors[call];
}

esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t bus,
                                   const i2c_device_config_t *config,
                                   i2c_master_dev_handle_t *out_device)
{
    assert(bus == &s_bus && bus->active && !s_device.active);
    s_fake.device_config = *config;
    s_device.active = true;
    *out_device = &s_device;
    return ESP_OK;
}

esp_err_t i2c_master_transmit(i2c_master_dev_handle_t device, const uint8_t *data,
                             size_t size, int timeout_ms)
{
    assert(s_bus.active && device == &s_device && device->active);
    assert(timeout_ms == 100);
    assert(data && size > 0);
    ++s_fake.transmit_calls;
    return s_fake.transmit_calls == s_fake.fail_transmit_at ? ESP_ERR_TIMEOUT : ESP_OK;
}

esp_err_t i2c_master_bus_rm_device(i2c_master_dev_handle_t device)
{
    assert(s_bus.active && device == &s_device && device->active);
    ++s_fake.remove_calls;
    if (s_fake.remove_error == ESP_OK) device->active = false;
    return s_fake.remove_error;
}

esp_err_t i2c_del_master_bus(i2c_master_bus_handle_t bus)
{
    assert(bus == &s_bus && bus->active && !s_device.active);
    ++s_fake.delete_calls;
    if (s_fake.delete_error == ESP_OK) bus->active = false;
    return s_fake.delete_error;
}

static void reset_fake(void)
{
    assert(!s_bus.active && !s_device.active);
    assert(tg_display_deinit() == ESP_ERR_INVALID_STATE);
    memset(&s_fake, 0, sizeof(s_fake));
}

static void test_board3_defaults(void)
{
    reset_fake();
    assert(tg_display_init() == ESP_OK);
    assert(s_fake.bus_config.sda_io_num == 4);
    assert(s_fake.bus_config.scl_io_num == 5);
    assert(s_fake.bus_config.flags.enable_internal_pullup);
    assert(s_fake.device_config.scl_speed_hz == 100000);
    assert(s_fake.probe_calls == 1 && s_fake.probed_addresses[0] == 0x3c);
    assert(tg_display_deinit() == ESP_OK);
}

static void test_probe_fallback(void)
{
    reset_fake();
    s_fake.probe_errors[0] = ESP_ERR_NOT_FOUND;
    assert(tg_display_init() == ESP_OK);
    assert(s_fake.probe_calls == 2);
    assert(s_fake.probed_addresses[0] == 0x3c && s_fake.probed_addresses[1] == 0x3d);
    assert(s_fake.device_config.device_address == 0x3d);
    uint8_t address = 0;
    assert(tg_display_get_address(&address) == ESP_OK && address == 0x3d);
    assert(tg_display_deinit() == ESP_OK);
}

static void test_probe_error_aborts(void)
{
    reset_fake();
    s_fake.probe_errors[0] = ESP_ERR_TIMEOUT;
    assert(tg_display_init() == ESP_ERR_TIMEOUT);
    assert(s_fake.probe_calls == 1 && s_fake.probed_addresses[0] == 0x3c);
    assert(s_fake.remove_calls == 0 && s_fake.delete_calls == 1);
    assert(tg_display_deinit() == ESP_ERR_INVALID_STATE);
}

static void test_init_failure_rolls_back(void)
{
    reset_fake();
    s_fake.fail_transmit_at = 3; /* First page data, after the device is ready. */
    assert(tg_display_init() == ESP_ERR_TIMEOUT);
    assert(s_fake.remove_calls == 1 && s_fake.delete_calls == 1);
    assert(!s_device.active && !s_bus.active);
    assert(tg_display_flush() == ESP_ERR_INVALID_STATE);
    assert(tg_display_deinit() == ESP_ERR_INVALID_STATE);
    assert(tg_display_init() == ESP_OK);
    assert(tg_display_deinit() == ESP_OK);
}

static void test_failed_device_removal_keeps_handles(void)
{
    reset_fake();
    s_fake.fail_transmit_at = 1;
    s_fake.remove_error = ESP_ERR_INVALID_STATE;
    assert(tg_display_init() == ESP_ERR_TIMEOUT);
    assert(s_fake.remove_calls == 1 && s_fake.delete_calls == 0);
    assert(tg_display_deinit() == ESP_FAIL);
    assert(strstr(s_fake.last_error_log, "ESP_ERR_INVALID_STATE"));
    assert(s_device.active && s_bus.active);
    assert(s_fake.remove_calls == 2 && s_fake.delete_calls == 0);
    assert(tg_display_init() == ESP_ERR_INVALID_STATE);

    s_fake.remove_error = ESP_OK;
    assert(tg_display_deinit() == ESP_OK);
    assert(s_fake.remove_calls == 3 && s_fake.delete_calls == 1);
    assert(tg_display_deinit() == ESP_ERR_INVALID_STATE);
}

static void test_failed_bus_deletion_keeps_only_bus(void)
{
    reset_fake();
    assert(tg_display_init() == ESP_OK);
    s_fake.delete_error = ESP_ERR_INVALID_STATE;
    assert(tg_display_deinit() == ESP_FAIL);
    assert(strstr(s_fake.last_error_log, "ESP_ERR_INVALID_STATE"));
    assert(!s_device.active && s_bus.active);
    assert(tg_display_init() == ESP_ERR_INVALID_STATE);
    assert(tg_display_flush() == ESP_ERR_INVALID_STATE);

    s_fake.delete_error = ESP_OK;
    assert(tg_display_deinit() == ESP_OK);
    assert(s_fake.remove_calls == 1 && s_fake.delete_calls == 2);
    assert(tg_display_deinit() == ESP_ERR_INVALID_STATE);
}

int main(void)
{
    test_board3_defaults();
    test_probe_fallback();
    test_probe_error_aborts();
    test_init_failure_rolls_back();
    test_failed_device_removal_keeps_handles();
    test_failed_bus_deletion_keeps_only_bus();
    puts("OLED driver tests passed: Board3 defaults, probe, rollback, cleanup retry");
    return 0;
}
