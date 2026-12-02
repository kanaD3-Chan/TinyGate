#include "tg_button.h"
#include "button_state.h"

#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define BOARD3_BUTTON_GPIO GPIO_NUM_7
#define MIN_DOUBLE_CLICK_MS 100
#define MAX_DOUBLE_CLICK_MS 1000

_Static_assert(sizeof(tg_button_config_t) == 12, "Legacy button configuration ABI");

static QueueHandle_t s_events;
static SemaphoreHandle_t s_stopped;
static TaskHandle_t s_task;
static gpio_num_t s_gpio;
static tg_button_state_t s_state;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static tg_button_status_t s_status;
static uint32_t s_double_click_ms;

static void emit(uint8_t kind, uint64_t now, uint32_t held)
{
    tg_button_event_t event = { .kind = kind, .timestamp_ms = now, .held_ms = held };
    if (xQueueSend(s_events, &event, 0) != pdTRUE) {
        portENTER_CRITICAL(&s_lock);
        if (s_status.dropped_events != UINT32_MAX) {
            ++s_status.dropped_events;
        }
        portEXIT_CRITICAL(&s_lock);
    }
}

static void sampling_task(void *arg)
{
    (void)arg;
    TickType_t interval = pdMS_TO_TICKS(10);
    if (interval == 0) {
        interval = 1;
    }
    while (!ulTaskNotifyTake(pdTRUE, interval)) {
        uint64_t now = (uint64_t)esp_timer_get_time() / 1000;
        portENTER_CRITICAL(&s_lock);
        uint32_t double_click_ms = s_double_click_ms;
        portEXIT_CRITICAL(&s_lock);
        if (tg_button_state_set_double_click(&s_state, double_click_ms) & TG_BTN_SHORT) {
            emit(TG_BUTTON_SHORT, now, s_state.short_held_ms);
        }

        uint8_t events = tg_button_state_sample(&s_state, gpio_get_level(s_gpio) == 0, now);
        portENTER_CRITICAL(&s_lock);
        s_status.pressed = s_state.stable;
        portEXIT_CRITICAL(&s_lock);

        if (events & TG_BTN_SHORT) {
            emit(TG_BUTTON_SHORT, now, s_state.short_held_ms);
        }
        if (events & TG_BTN_EDGE_PRESS) {
            emit(TG_BUTTON_PRESS, now, 0);
        }
        if (events & TG_BTN_LONG) {
            emit(TG_BUTTON_LONG, now, s_state.held_ms);
        }
        if (events & TG_BTN_DOUBLE) {
            emit(TG_BUTTON_DOUBLE, now, s_state.held_ms);
        }
        if (events & TG_BTN_EDGE_RELEASE) {
            emit(TG_BUTTON_RELEASE, now, s_state.held_ms);
        }
    }
    xSemaphoreGive(s_stopped);
    /* Caller deletes this task after acknowledgment, before releasing shared resources. */
    vTaskSuspend(NULL);
}

static bool valid_double_click(uint32_t double_click_ms)
{
    return double_click_ms == 0 ||
           (double_click_ms >= MIN_DOUBLE_CLICK_MS && double_click_ms <= MAX_DOUBLE_CLICK_MS);
}

static void release_resources(void)
{
    if (s_events) {
        vQueueDelete(s_events);
        s_events = NULL;
    }
    if (s_stopped) {
        vSemaphoreDelete(s_stopped);
        s_stopped = NULL;
    }
    portENTER_CRITICAL(&s_lock);
    s_status = (tg_button_status_t){0};
    s_double_click_ms = 0;
    portEXIT_CRITICAL(&s_lock);
}

static esp_err_t init(const tg_button_config_t *config, uint32_t double_click_ms)
{
    if (!config || !GPIO_IS_VALID_GPIO(config->gpio) ||
        config->debounce_ms < 10 || config->debounce_ms > 200 ||
        config->long_press_ms < config->debounce_ms || config->long_press_ms > 60000 ||
        !valid_double_click(double_click_ms)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_events || s_task) {
        return ESP_ERR_INVALID_STATE;
    }
    s_events = xQueueCreate(16, sizeof(tg_button_event_t));
    s_stopped = xSemaphoreCreateBinary();
    if (!s_events || !s_stopped) {
        release_resources();
        return ESP_ERR_NO_MEM;
    }

    s_gpio = config->gpio;
    const gpio_config_t gpio = {
        .pin_bit_mask = 1ULL << s_gpio,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = s_gpio == BOARD3_BUTTON_GPIO ? GPIO_PULLUP_DISABLE : GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&gpio);
    if (err != ESP_OK) {
        release_resources();
        return err;
    }
    tg_button_state_init(&s_state, gpio_get_level(s_gpio) == 0,
                         (uint64_t)esp_timer_get_time() / 1000, config->debounce_ms,
                         config->long_press_ms, double_click_ms);
    portENTER_CRITICAL(&s_lock);
    s_status = (tg_button_status_t){ .initialized = true, .pressed = s_state.stable };
    s_double_click_ms = double_click_ms;
    portEXIT_CRITICAL(&s_lock);
    if (xTaskCreate(sampling_task, "tg_button", 2048, NULL, 3, &s_task) == pdPASS) {
        return ESP_OK;
    }
    (void)gpio_reset_pin(s_gpio);
    release_resources();
    return ESP_ERR_NO_MEM;
}

esp_err_t tg_button_init(void)
{
    const tg_button_config_t config = {
        .gpio = BOARD3_BUTTON_GPIO,
        .debounce_ms = 30,
        .long_press_ms = 1000,
    };
    return tg_button_init_with_config(&config);
}

esp_err_t tg_button_init_with_config(const tg_button_config_t *config)
{
    return init(config, 0);
}

esp_err_t tg_button_init_v2(const tg_button_config_v2_t *config)
{
    if (!config) {
        return ESP_ERR_INVALID_ARG;
    }
    return init(&config->base, config->double_click_ms);
}

esp_err_t tg_button_set_double_click(uint32_t double_click_ms)
{
    if (!valid_double_click(double_click_ms)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_events) {
        return ESP_ERR_INVALID_STATE;
    }
    portENTER_CRITICAL(&s_lock);
    s_double_click_ms = double_click_ms;
    portEXIT_CRITICAL(&s_lock);
    return ESP_OK;
}

static TickType_t wait_ticks(uint32_t timeout_ms)
{
    if (timeout_ms == UINT32_MAX) {
        return portMAX_DELAY;
    }
    uint64_t ticks = ((uint64_t)timeout_ms * configTICK_RATE_HZ + 999u) / 1000u;
    return ticks < portMAX_DELAY ? (TickType_t)ticks : portMAX_DELAY - 1;
}

esp_err_t tg_button_wait_event(tg_button_event_t *event, uint32_t timeout_ms)
{
    if (!event) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_events) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xQueueReceive(s_events, event, wait_ticks(timeout_ms)) == pdTRUE) {
        return ESP_OK;
    }
    return timeout_ms == 0 ? ESP_ERR_NOT_FOUND : ESP_ERR_TIMEOUT;
}

esp_err_t tg_button_poll_event(tg_button_event_t *event)
{
    return tg_button_wait_event(event, 0);
}

esp_err_t tg_button_get_status(tg_button_status_t *status)
{
    if (!status) {
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&s_lock);
    *status = s_status;
    portEXIT_CRITICAL(&s_lock);
    return ESP_OK;
}

esp_err_t tg_button_deinit(void)
{
    if (!s_task) {
        return ESP_ERR_INVALID_STATE;
    }
    xTaskNotifyGive(s_task);
    if (xSemaphoreTake(s_stopped, pdMS_TO_TICKS(500)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    vTaskDelete(s_task);
    s_task = NULL;
    (void)gpio_reset_pin(s_gpio);
    release_resources();
    return ESP_OK;
}
