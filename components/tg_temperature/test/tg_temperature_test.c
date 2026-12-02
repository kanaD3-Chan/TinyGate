#include "tg_temperature.h"
#include "fake_sdk.h"

#include <assert.h>
#include <stdio.h>

enum step { INSTALL, ENABLE, DISABLE, UNINSTALL, READ, STEP_COUNT };
static struct fake_sensor { bool installed, enabled; } sensor;
static esp_err_t fail[STEP_COUNT];
static unsigned calls[STEP_COUNT];

void test_log(const char *tag, const char *message, ...)
{
    assert(tag && message);
}

const char *esp_err_to_name(esp_err_t error)
{
    assert(error != ESP_OK);
    return "injected error";
}

static esp_err_t call(enum step step)
{
    ++calls[step];
    esp_err_t error = fail[step];
    fail[step] = ESP_OK;
    return error;
}

esp_err_t temperature_sensor_install(const temperature_sensor_config_t *config,
                                     temperature_sensor_handle_t *handle)
{
    assert(!sensor.installed && config->range_min == -10 && config->range_max == 80);
    esp_err_t error = call(INSTALL);
    if (error == ESP_OK) {
        *handle = &sensor;
        sensor.installed = true;
    }
    return error;
}

esp_err_t temperature_sensor_enable(temperature_sensor_handle_t handle)
{
    assert(handle == &sensor && sensor.installed && !sensor.enabled);
    esp_err_t error = call(ENABLE);
    if (error == ESP_OK) sensor.enabled = true;
    return error;
}

esp_err_t temperature_sensor_disable(temperature_sensor_handle_t handle)
{
    assert(handle == &sensor && sensor.installed && sensor.enabled);
    esp_err_t error = call(DISABLE);
    if (error == ESP_OK) sensor.enabled = false;
    return error;
}

esp_err_t temperature_sensor_uninstall(temperature_sensor_handle_t handle)
{
    assert(handle == &sensor && sensor.installed && !sensor.enabled);
    esp_err_t error = call(UNINSTALL);
    if (error == ESP_OK) sensor.installed = false;
    return error;
}

esp_err_t temperature_sensor_get_celsius(temperature_sensor_handle_t handle, float *out)
{
    assert(handle == &sensor && sensor.installed && sensor.enabled && out);
    esp_err_t error = call(READ);
    if (error == ESP_OK) *out = 42.5f;
    return error;
}

int main(void)
{
    float celsius;
    assert(tg_temperature_read(NULL) == ESP_ERR_INVALID_ARG);
    assert(tg_temperature_read(&celsius) == ESP_ERR_INVALID_STATE);
    assert(tg_temperature_deinit() == ESP_ERR_INVALID_STATE);
    assert(tg_temperature_init(80, -10) == ESP_ERR_INVALID_ARG);
    assert(tg_temperature_init(80, 80) == ESP_ERR_INVALID_ARG);
    assert(calls[INSTALL] == 0);

    fail[INSTALL] = ESP_ERR_NO_MEM;
    assert(tg_temperature_init(-10, 80) == ESP_ERR_NO_MEM);
    assert(calls[ENABLE] == 0 && calls[UNINSTALL] == 0);
    fail[ENABLE] = ESP_ERR_INVALID_STATE;
    assert(tg_temperature_init(-10, 80) == ESP_FAIL);
    assert(calls[UNINSTALL] == 1 && calls[DISABLE] == 0);
    assert(tg_temperature_deinit() == ESP_ERR_INVALID_STATE);

    fail[ENABLE] = ESP_FAIL;
    fail[UNINSTALL] = ESP_ERR_INVALID_STATE;
    assert(tg_temperature_init(-10, 80) == ESP_FAIL);
    assert(tg_temperature_init(-10, 80) == ESP_ERR_INVALID_STATE);
    assert(tg_temperature_read(&celsius) == ESP_ERR_INVALID_STATE);
    assert(calls[UNINSTALL] == 2 && calls[DISABLE] == 0);
    assert(tg_temperature_deinit() == ESP_OK);
    assert(calls[UNINSTALL] == 3 && calls[DISABLE] == 0);

    assert(tg_temperature_init(-10, 80) == ESP_OK);
    assert(tg_temperature_read(&celsius) == ESP_OK && celsius == 42.5f);
    fail[READ] = ESP_ERR_INVALID_STATE;
    assert(tg_temperature_read(&celsius) == ESP_FAIL);
    fail[DISABLE] = ESP_ERR_INVALID_STATE;
    assert(tg_temperature_deinit() == ESP_FAIL);
    assert(calls[DISABLE] == 1 && calls[UNINSTALL] == 3);
    fail[UNINSTALL] = ESP_ERR_INVALID_STATE;
    assert(tg_temperature_deinit() == ESP_FAIL);
    assert(calls[DISABLE] == 2 && calls[UNINSTALL] == 4);
    assert(tg_temperature_read(&celsius) == ESP_ERR_INVALID_STATE);
    assert(tg_temperature_deinit() == ESP_OK);
    assert(calls[DISABLE] == 2 && calls[UNINSTALL] == 5);
    assert(tg_temperature_deinit() == ESP_ERR_INVALID_STATE);
    assert(tg_temperature_init(-10, 80) == ESP_OK);
    assert(tg_temperature_deinit() == ESP_OK);

    puts("tg_temperature host tests passed");
    return 0;
}
