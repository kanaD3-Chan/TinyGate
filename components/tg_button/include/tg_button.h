#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TG_BUTTON_PRESS 1
#define TG_BUTTON_RELEASE 2
#define TG_BUTTON_SHORT 3
#define TG_BUTTON_LONG 4
#define TG_BUTTON_DOUBLE 5 /* Only emitted when explicitly enabled. */

typedef struct {
    int32_t gpio;
    uint32_t debounce_ms;
    uint32_t long_press_ms;
} tg_button_config_t;

typedef struct {
    tg_button_config_t base;
    uint32_t double_click_ms; /* 0 disables, otherwise 100..1000 ms. */
} tg_button_config_v2_t;

typedef struct {
    uint8_t kind;
    uint64_t timestamp_ms; /* Monotonic uptime, not wall-clock time. */
    uint32_t held_ms;      /* DOUBLE reports the duration of the second press. */
} tg_button_event_t;

typedef struct {
    bool initialized;
    bool pressed;         /* Debounced logical state. */
    uint32_t dropped_events;
} tg_button_status_t;

/* One application task owns the driver and serializes all calls, including
 * waiting and deinit. Do not call from an ISR. Exclusive GPIO ownership.
 * Board3 default: GPIO7 with external pull-up, 30 ms debounce and 1000 ms long
 * press. Explicit GPIO9 configurations retain the internal pull-up and BOOT
 * restrictions. Startup-held input is suppressed until a debounced release.
 * The original init APIs leave double-click disabled. */
esp_err_t tg_button_init(void);
esp_err_t tg_button_init_with_config(const tg_button_config_t *config);
esp_err_t tg_button_init_v2(const tg_button_config_v2_t *config);

/* Apply the new window on the next sample. Changing it emits a pending single
 * click as SHORT. Previously queued events remain available in FIFO order. */
esp_err_t tg_button_set_double_click(uint32_t double_click_ms);

/* Both calls consume the same FIFO. Zero timeout means nonblocking
 * (ESP_ERR_NOT_FOUND when empty). UINT32_MAX waits without timeout. Other
 * timeouts return ESP_ERR_TIMEOUT if no event arrived. */
esp_err_t tg_button_poll_event(tg_button_event_t *event);
esp_err_t tg_button_wait_event(tg_button_event_t *event, uint32_t timeout_ms);

esp_err_t tg_button_get_status(tg_button_status_t *status);
esp_err_t tg_button_deinit(void); /* Bounded wait for sampling task, then free. */

#ifdef __cplusplus
}
#endif
