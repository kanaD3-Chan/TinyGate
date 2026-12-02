#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "driver/gpio.h"
#include "tg_board_led.h"

static struct {
    char calls[32];
    bool output_enabled;
    uint32_t level;
    esp_err_t level_error;
    esp_err_t config_error;
    esp_err_t reset_error;
} s_gpio;

static void record_call(const char *call)
{
    assert(strlen(s_gpio.calls) + strlen(call) < sizeof(s_gpio.calls));
    strcat(s_gpio.calls, call);
}

static void assert_calls(const char *expected)
{
    assert(strcmp(s_gpio.calls, expected) == 0);
    s_gpio.calls[0] = '\0';
}

esp_err_t gpio_set_level(gpio_num_t pin, uint32_t level)
{
    assert(pin == GPIO_NUM_6 && level <= 1);
    record_call(level ? "high " : "low ");
    if (s_gpio.level_error == ESP_OK) s_gpio.level = level;
    return s_gpio.level_error;
}

esp_err_t gpio_config(const gpio_config_t *config)
{
    record_call("config ");
    assert(!s_gpio.output_enabled && s_gpio.level == 1);
    assert(config->pin_bit_mask == (1ULL << 6));
    assert(config->mode == GPIO_MODE_OUTPUT);
    assert(config->pull_up_en == GPIO_PULLUP_DISABLE);
    assert(config->pull_down_en == GPIO_PULLDOWN_DISABLE);
    assert(config->intr_type == GPIO_INTR_DISABLE);
    if (s_gpio.config_error == ESP_OK) s_gpio.output_enabled = true;
    return s_gpio.config_error;
}

esp_err_t gpio_reset_pin(gpio_num_t pin)
{
    record_call("reset ");
    assert(pin == GPIO_NUM_6 && s_gpio.output_enabled && s_gpio.level == 1);
    if (s_gpio.reset_error == ESP_OK) s_gpio.output_enabled = false;
    return s_gpio.reset_error;
}

static void assert_led_state(bool expected)
{
    bool on = !expected;
    assert(tg_board_led_is_on(&on) == ESP_OK && on == expected);
}

static void assert_uninitialized(void)
{
    bool on = true;
    assert(tg_board_led_is_on(NULL) == ESP_ERR_INVALID_ARG);
    assert(tg_board_led_is_on(&on) == ESP_ERR_INVALID_STATE && on);
    assert(tg_board_led_set(true) == ESP_ERR_INVALID_STATE);
    assert(tg_board_led_deinit() == ESP_ERR_INVALID_STATE);
    assert_calls("");
}

static void test_init_failures_allow_retry(void)
{
    assert_uninitialized();
    s_gpio.level_error = ESP_FAIL;
    assert(tg_board_led_init() == ESP_FAIL);
    assert_calls("high ");
    assert_uninitialized();

    s_gpio.level_error = ESP_OK;
    s_gpio.config_error = ESP_ERR_INVALID_ARG;
    assert(tg_board_led_init() == ESP_ERR_INVALID_ARG);
    assert_calls("high config ");
    assert_uninitialized();

    s_gpio.config_error = ESP_OK;
    assert(tg_board_led_init() == ESP_OK);
    assert_calls("high config ");
    assert_led_state(false);
    assert(tg_board_led_deinit() == ESP_OK);
    assert_calls("high reset ");
}

static void test_active_low_and_failed_set(void)
{
    assert(tg_board_led_init() == ESP_OK);
    assert(tg_board_led_init() == ESP_ERR_INVALID_STATE);
    assert(tg_board_led_is_on(NULL) == ESP_ERR_INVALID_ARG);
    assert_led_state(false);
    assert_calls("high config ");

    assert(tg_board_led_set(true) == ESP_OK);
    assert_led_state(true);
    assert_calls("low ");

    s_gpio.level_error = ESP_FAIL;
    assert(tg_board_led_set(false) == ESP_FAIL);
    assert_led_state(true);
    assert(s_gpio.level == 0);
    assert_calls("high ");

    s_gpio.level_error = ESP_OK;
    assert(tg_board_led_set(false) == ESP_OK);
    assert_led_state(false);
    assert_calls("high ");

    assert(tg_board_led_deinit() == ESP_OK);
    assert_calls("high reset ");
    assert_uninitialized();
}

static void test_failed_deinit_retains_ownership(void)
{
    assert(tg_board_led_init() == ESP_OK);
    assert(tg_board_led_set(true) == ESP_OK);
    assert_calls("high config low ");

    s_gpio.level_error = ESP_FAIL;
    assert(tg_board_led_deinit() == ESP_FAIL);
    assert(tg_board_led_init() == ESP_ERR_INVALID_STATE);
    assert_led_state(true);
    assert_calls("high ");

    s_gpio.level_error = ESP_OK;
    s_gpio.reset_error = ESP_FAIL;
    assert(tg_board_led_deinit() == ESP_FAIL);
    assert(tg_board_led_init() == ESP_ERR_INVALID_STATE);
    assert_led_state(false); /* Off was driven successfully before reset failed. */
    assert(s_gpio.output_enabled);
    assert_calls("high reset ");

    s_gpio.reset_error = ESP_OK;
    assert(tg_board_led_deinit() == ESP_OK);
    assert_calls("high reset ");
    assert_uninitialized();

    assert(tg_board_led_init() == ESP_OK);
    assert_led_state(false);
    assert_calls("high config ");
    assert(tg_board_led_deinit() == ESP_OK);
    assert_calls("high reset ");
}

int main(void)
{
    test_init_failures_allow_retry();
    test_active_low_and_failed_set();
    test_failed_deinit_retains_ownership();
    puts("Board3 LED tests passed: GPIO order, polarity, state, cleanup retry");
    return 0;
}
