#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Board3 U4 on GPIO6. One application task owns the driver and serializes
 * all calls, including status queries and cleanup. Never call from an ISR.
 * set(), is_on() and deinit() require a successful init(). */

/* Initializes the output with U4 off. Returns ESP_ERR_INVALID_STATE if owned. */
esp_err_t tg_board_led_init(void);

esp_err_t tg_board_led_set(bool on);
/* Reports the last successfully driven logical state. NULL always returns ESP_ERR_INVALID_ARG. */
esp_err_t tg_board_led_is_on(bool *on);
/* Drives U4 off, then resets GPIO6. A GPIO error retains ownership for retry. */
esp_err_t tg_board_led_deinit(void);

#ifdef __cplusplus
}
#endif
