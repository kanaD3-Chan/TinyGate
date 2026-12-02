#include "tg_temperature.h"
#include <stdbool.h>
#include <stddef.h>
#include "driver/temperature_sensor.h"
#include "esp_log.h"

/* A non-NULL handle owns the installed stage, including after rollback fails. */
static temperature_sensor_handle_t s_sensor;
static bool s_enabled;

static esp_err_t owned_error(esp_err_t err)
{
    return err == ESP_ERR_INVALID_STATE ? ESP_FAIL : err;
}

esp_err_t tg_temperature_init(int min_celsius, int max_celsius)
{
    if (s_sensor) return ESP_ERR_INVALID_STATE;
    if (min_celsius >= max_celsius) return ESP_ERR_INVALID_ARG;
    temperature_sensor_config_t config = TEMPERATURE_SENSOR_CONFIG_DEFAULT(min_celsius, max_celsius);
    temperature_sensor_handle_t sensor = NULL;
    esp_err_t err = temperature_sensor_install(&config, &sensor);
    if (err != ESP_OK) return err;
    s_sensor = sensor;
    err = temperature_sensor_enable(sensor);
    if (err != ESP_OK) {
        // Retry a failed rollback through deinit, with only the installed stage.
        esp_err_t cleanup = tg_temperature_deinit();
        if (cleanup != ESP_OK) {
            ESP_LOGE("tg_temperature", "enable rollback: %s", esp_err_to_name(cleanup));
        }
        return owned_error(err);
    }
    s_enabled = true;
    return ESP_OK;
}

esp_err_t tg_temperature_read(float *celsius)
{
    if (!celsius) return ESP_ERR_INVALID_ARG;
    if (!s_sensor || !s_enabled) return ESP_ERR_INVALID_STATE;
    return owned_error(temperature_sensor_get_celsius(s_sensor, celsius));
}

esp_err_t tg_temperature_deinit(void)
{
    if (!s_sensor) return ESP_ERR_INVALID_STATE;
    if (s_enabled) {
        esp_err_t err = temperature_sensor_disable(s_sensor);
        if (err != ESP_OK) return owned_error(err);
        s_enabled = false;
    }
    esp_err_t err = temperature_sensor_uninstall(s_sensor);
    if (err == ESP_OK) s_sensor = NULL;
    return owned_error(err);
}
