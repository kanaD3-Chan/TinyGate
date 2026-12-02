#include "tg_wifi.h"
#include "wifi_internal.h"

#include <string.h>
#include "nvs.h"
#include "nvs_flash.h"

static bool valid(const char *ssid, const char *password)
{
    if (!ssid || !password) return false;
    size_t ssid_length = wifi_string_length(ssid, 33);
    size_t password_length = wifi_string_length(password, 64);
    return ssid_length > 0 && ssid_length <= 32 && password_length <= 63 &&
           (password_length == 0 || password_length >= 8);
}

esp_err_t tg_wifi_save_credentials(const char *ssid, const char *password)
{
    if (!valid(ssid, password)) return ESP_ERR_INVALID_ARG;
    if (!tg_wifi_credentials_writable()) return ESP_ERR_INVALID_STATE;
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) return err;

    nvs_handle_t handle;
    err = nvs_open("tg_wifi", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;

    tg_wifi_credentials_t config = { .version = 1 };
    memcpy(config.ssid, ssid, strlen(ssid));
    memcpy(config.password, password, strlen(password));
    err = nvs_set_blob(handle, "credentials", &config, sizeof(config));
    wifi_clear_secret(&config, sizeof(config));
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

esp_err_t tg_wifi_load_credentials(tg_wifi_credentials_t *config)
{
    if (!config) return ESP_ERR_INVALID_ARG;
    wifi_clear_secret(config, sizeof(*config));
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) return err;

    nvs_handle_t handle;
    err = nvs_open("tg_wifi", NVS_READONLY, &handle);
    if (err != ESP_OK) return err;

    size_t length = sizeof(*config);
    err = nvs_get_blob(handle, "credentials", config, &length);
    nvs_close(handle);
    if (err == ESP_OK &&
        (length != sizeof(*config) || config->version != 1 || config->ssid[32] != 0 ||
         config->password[63] != 0 || !valid(config->ssid, config->password))) {
        err = ESP_ERR_INVALID_RESPONSE;
    }
    if (err != ESP_OK) wifi_clear_secret(config, sizeof(*config));
    return err;
}

esp_err_t tg_wifi_forget_credentials(void)
{
    if (!tg_wifi_credentials_writable()) return ESP_ERR_INVALID_STATE;
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) return err;

    nvs_handle_t handle;
    err = nvs_open("tg_wifi", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;

    err = nvs_erase_key(handle, "credentials");
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}
