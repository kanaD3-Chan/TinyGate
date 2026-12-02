#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Use these APIs from one owning application task, outside ISR context. */

/* Assert GPIO18 and start tracking GPIO14. With a verified ADC pin and divider, also
 * initialize voltage sampling. Safe to retry without dropping hold. */
esp_err_t tg_power_init(void);

/* Latest external supply level. True indicates GPIO14 is high (mains lost). */
bool tg_power_mains_lost(void);

/* Capacitor terminal voltage in volts. Returns 0.0f if sampling is disabled,
 * not ready, failed, or saturated. */
float tg_power_rail_voltage(void);

/* Set GPIO18 high to keep the boost converter enabled, or low to release it.
 * Returns ESP_ERR_INVALID_STATE until the hold output is configured. */
esp_err_t tg_power_hold(bool hold);

/* Release GPIO18. External supply can still keep the boost converter on. */
void tg_power_shutdown(void);

#ifdef __cplusplus
}
#endif
