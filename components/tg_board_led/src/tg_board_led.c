#include "tg_board_led.h"
#include "driver/gpio.h"

static bool s_initialized;
static bool s_on;

esp_err_t tg_board_led_init(void)
{
    if (s_initialized) return ESP_ERR_INVALID_STATE;

    /* Preload the inactive level before enabling the active-low output. */
    esp_err_t err = gpio_set_level(GPIO_NUM_6, 1);
    if (err != ESP_OK) return err;

    const gpio_config_t config = {
        .pin_bit_mask = 1ULL << GPIO_NUM_6,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&config);
    if (err != ESP_OK) return err;

    s_on = false;
    s_initialized = true;
    return ESP_OK;
}

esp_err_t tg_board_led_set(bool on)
{
    if (!s_initialized) return ESP_ERR_INVALID_STATE;

    esp_err_t err = gpio_set_level(GPIO_NUM_6, on ? 0 : 1);
    if (err == ESP_OK) s_on = on;
    return err;
}

esp_err_t tg_board_led_is_on(bool *on)
{
    if (!on) return ESP_ERR_INVALID_ARG;
    if (!s_initialized) return ESP_ERR_INVALID_STATE;

    *on = s_on;
    return ESP_OK;
}

esp_err_t tg_board_led_deinit(void)
{
    esp_err_t err = tg_board_led_set(false);
    if (err != ESP_OK) return err;

    err = gpio_reset_pin(GPIO_NUM_6);
    if (err == ESP_OK) s_initialized = false;
    return err;
}
