#include "tg_power.h"

#include <stddef.h>

#include "driver/gpio.h"
#include "esp_attr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "hal/gpio_ll.h"

#define MAINS_DET_GPIO GPIO_NUM_14
#define PWR_HOLD_GPIO GPIO_NUM_18
#if defined(TG_POWER_ADC_GPIO) != defined(TG_POWER_DIVIDER_RATIO)
#error "VCAP sampling requires a configured ADC GPIO and divider ratio"
#endif

#ifdef TG_POWER_ADC_GPIO
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"

#define CAP_SENSE_ATTEN ADC_ATTEN_DB_12
#define CAP_SENSE_BITWIDTH ADC_BITWIDTH_12

enum { ADC_FULL_SCALE_MV = 3300, ADC_MAX_CODE = (1 << 12) - 1 };

static const char *const TAG = "TG-Power";
static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_calibration;
static adc_channel_t s_adc_channel;
#endif

static portMUX_TYPE s_mains_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_mains_lost;
static bool s_hold_ready;
static bool s_mains_ready;

static esp_err_t init_hold(void)
{
    // Set the output latch before enabling the pin to avoid driving it low.
    esp_err_t err = gpio_set_level(PWR_HOLD_GPIO, 1);
    if (err != ESP_OK) {
        return err;
    }
    const gpio_config_t config = {
        .pin_bit_mask = 1ULL << PWR_HOLD_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    return gpio_config(&config);
}

static void IRAM_ATTR mains_isr(void *arg)
{
    (void)arg;
    portENTER_CRITICAL_ISR(&s_mains_lock);
    // The shared GPIO ISR service may already have been installed as IRAM-safe.
    s_mains_lost = gpio_ll_get_level(&GPIO, MAINS_DET_GPIO) != 0;
    portEXIT_CRITICAL_ISR(&s_mains_lock);
}

static esp_err_t init_mains(void)
{
    const gpio_config_t config = {
        .pin_bit_mask = 1ULL << MAINS_DET_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&config);
    if (err != ESP_OK) {
        return err;
    }
    err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    err = gpio_isr_handler_add(MAINS_DET_GPIO, mains_isr, NULL);
    if (err != ESP_OK) {
        return err;
    }
    err = gpio_set_intr_type(MAINS_DET_GPIO, GPIO_INTR_ANYEDGE);
    if (err != ESP_OK) {
        gpio_isr_handler_remove(MAINS_DET_GPIO);
        return err;
    }

    // Serialize the initial sample with interrupts from either edge.
    portENTER_CRITICAL(&s_mains_lock);
    s_mains_lost = gpio_get_level(MAINS_DET_GPIO) != 0;
    portEXIT_CRITICAL(&s_mains_lock);
    return ESP_OK;
}

#ifdef TG_POWER_ADC_GPIO
static esp_err_t init_adc(void)
{
    adc_unit_t unit;
    adc_channel_t channel;
    esp_err_t err = adc_oneshot_io_to_channel(TG_POWER_ADC_GPIO, &unit, &channel);
    if (err != ESP_OK) {
        return err;
    }
    if (unit != ADC_UNIT_1) {
        return ESP_ERR_INVALID_ARG;
    }

    const adc_oneshot_unit_init_cfg_t unit_config = { .unit_id = unit };
    const adc_oneshot_chan_cfg_t channel_config = {
        .atten = CAP_SENSE_ATTEN,
        .bitwidth = CAP_SENSE_BITWIDTH,
    };
    const adc_cali_curve_fitting_config_t calibration_config = {
        .unit_id = unit,
        .chan = channel,
        .atten = CAP_SENSE_ATTEN,
        .bitwidth = CAP_SENSE_BITWIDTH,
    };
    adc_oneshot_unit_handle_t adc = NULL;
    adc_cali_handle_t calibration = NULL;
    err = adc_oneshot_new_unit(&unit_config, &adc);
    if (err != ESP_OK) {
        return err;
    }
    err = adc_oneshot_config_channel(adc, channel, &channel_config);
    if (err == ESP_OK) {
        err = adc_cali_create_scheme_curve_fitting(&calibration_config, &calibration);
        if (err == ESP_ERR_NOT_SUPPORTED) {
            ESP_LOGW(TAG, "ADC curve calibration unavailable. Using a linear estimate.");
            err = ESP_OK;
        }
    }
    if (err != ESP_OK) {
        adc_oneshot_del_unit(adc);
        return err;
    }
    s_adc = adc;
    s_calibration = calibration;
    s_adc_channel = channel;
    return ESP_OK;
}
#endif

esp_err_t tg_power_init(void)
{
    if (!s_hold_ready) {
        esp_err_t err = init_hold();
        if (err != ESP_OK) {
            return err;
        }
        s_hold_ready = true;
    }
    if (!s_mains_ready) {
        esp_err_t err = init_mains();
        if (err != ESP_OK) {
            return err;
        }
        s_mains_ready = true;
    }
#ifdef TG_POWER_ADC_GPIO
    if (!s_adc) {
        return init_adc();
    }
#endif
    return ESP_OK;
}

bool tg_power_mains_lost(void)
{
    portENTER_CRITICAL(&s_mains_lock);
    bool lost = s_mains_lost;
    portEXIT_CRITICAL(&s_mains_lock);
    return lost;
}

float tg_power_rail_voltage(void)
{
#ifdef TG_POWER_ADC_GPIO
    int raw;
    if (!s_adc || adc_oneshot_read(s_adc, s_adc_channel, &raw) != ESP_OK
        || raw < 0 || raw >= ADC_MAX_CODE) {
        return 0.0f;
    }

    float millivolts;
    if (s_calibration) {
        int calibrated_mv;
        if (adc_cali_raw_to_voltage(s_calibration, raw, &calibrated_mv) != ESP_OK
            || calibrated_mv < 0) {
            return 0.0f;
        }
        millivolts = (float)calibrated_mv;
    } else {
        millivolts = (float)raw * ADC_FULL_SCALE_MV / ADC_MAX_CODE;
    }
    return (millivolts / 1000.0f) * (float)TG_POWER_DIVIDER_RATIO;
#else
    return 0.0f;
#endif
}

esp_err_t tg_power_hold(bool hold)
{
    if (!s_hold_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    return gpio_set_level(PWR_HOLD_GPIO, hold);
}

void tg_power_shutdown(void)
{
    (void)tg_power_hold(false);
}
