#include "fake_sdk.h"
#include "tg_power.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

struct fake_adc { int unused; };
struct fake_calibration { int unused; };
static struct fake_adc adc_handle;
static struct fake_calibration calibration_handle;

gpio_dev_t GPIO;
static bool hold_level;
static unsigned hold_writes;
static unsigned irq_handlers_added;
static unsigned irq_handlers_removed;
static unsigned adc_mappings;
static unsigned adc_inits;
static unsigned adc_deletes;
static unsigned warnings;
static unsigned critical_depth;
static gpio_isr_t irq_handler;
static bool irq_enabled;
static esp_err_t irq_type_error;
static esp_err_t mapping_error;
static adc_unit_t mapped_unit = ADC_UNIT_1;
static esp_err_t calibration_error;
static esp_err_t read_error;
static esp_err_t conversion_error;
static int raw = 2048;
static int millivolts = 2200;

esp_err_t gpio_set_level(int pin, uint32_t level)
{
    assert(pin == GPIO_NUM_18 && level <= 1);
    ++hold_writes;
    hold_level = level != 0;
    return ESP_OK;
}

esp_err_t gpio_config(const gpio_config_t *config)
{
    assert(config->pull_up_en == GPIO_PULLUP_DISABLE);
    assert(config->pull_down_en == GPIO_PULLDOWN_DISABLE);
    assert(config->intr_type == GPIO_INTR_DISABLE);
    if (config->mode == GPIO_MODE_OUTPUT) {
        assert(config->pin_bit_mask == (1ULL << GPIO_NUM_18));
        assert(hold_level);
    } else {
        assert(config->mode == GPIO_MODE_INPUT);
        assert(config->pin_bit_mask == (1ULL << GPIO_NUM_14));
    }
    return ESP_OK;
}

esp_err_t gpio_install_isr_service(int flags)
{
    assert(flags == 0);
    return ESP_ERR_INVALID_STATE; // A different driver installed the shared service.
}

esp_err_t gpio_isr_handler_add(int pin, gpio_isr_t handler, void *arg)
{
    assert(pin == GPIO_NUM_14 && !irq_handler && arg == NULL);
    irq_handler = handler;
    ++irq_handlers_added;
    return ESP_OK;
}

esp_err_t gpio_isr_handler_remove(int pin)
{
    assert(pin == GPIO_NUM_14 && irq_handler);
    irq_enabled = false;
    irq_handler = NULL;
    ++irq_handlers_removed;
    return ESP_OK;
}

esp_err_t gpio_set_intr_type(int pin, int type)
{
    assert(pin == GPIO_NUM_14 && type == GPIO_INTR_ANYEDGE && irq_handler);
    irq_enabled = irq_type_error == ESP_OK;
    return irq_type_error;
}

int gpio_get_level(int pin)
{
    assert(pin == GPIO_NUM_14 && critical_depth == 1);
    return GPIO.level;
}

int gpio_ll_get_level(gpio_dev_t *gpio, uint32_t pin)
{
    assert(gpio == &GPIO && pin == GPIO_NUM_14 && critical_depth == 1);
    return gpio->level;
}

void portENTER_CRITICAL(portMUX_TYPE *lock)
{
    assert(lock && critical_depth == 0);
    critical_depth = 1;
}

void portEXIT_CRITICAL(portMUX_TYPE *lock)
{
    assert(lock && critical_depth == 1);
    critical_depth = 0;
}

esp_err_t adc_oneshot_io_to_channel(int gpio, adc_unit_t *unit, adc_channel_t *channel)
{
    assert(gpio == 4); // Simulated board revision configured with GPIO4.
    ++adc_mappings;
    *unit = mapped_unit;
    *channel = ADC_CHANNEL_4;
    return mapping_error;
}

esp_err_t adc_oneshot_new_unit(const adc_oneshot_unit_init_cfg_t *config, adc_oneshot_unit_handle_t *out)
{
    assert(config->unit_id == ADC_UNIT_1 && hold_level);
    ++adc_inits;
    *out = &adc_handle;
    return ESP_OK;
}

esp_err_t adc_oneshot_config_channel(adc_oneshot_unit_handle_t adc, int channel,
                                      const adc_oneshot_chan_cfg_t *config)
{
    assert(adc == &adc_handle && channel == ADC_CHANNEL_4);
    assert(config->atten == ADC_ATTEN_DB_12 && config->bitwidth == ADC_BITWIDTH_12);
    return ESP_OK;
}

esp_err_t adc_cali_create_scheme_curve_fitting(const adc_cali_curve_fitting_config_t *config,
                                              adc_cali_handle_t *out)
{
    assert(config->unit_id == ADC_UNIT_1 && config->chan == ADC_CHANNEL_4);
    assert(config->atten == ADC_ATTEN_DB_12 && config->bitwidth == ADC_BITWIDTH_12);
    if (calibration_error == ESP_OK) {
        *out = &calibration_handle;
    }
    return calibration_error;
}

esp_err_t adc_oneshot_del_unit(adc_oneshot_unit_handle_t adc)
{
    assert(adc == &adc_handle);
    ++adc_deletes;
    return ESP_OK;
}

esp_err_t adc_oneshot_read(adc_oneshot_unit_handle_t adc, int channel, int *sample)
{
    assert(adc == &adc_handle && channel == ADC_CHANNEL_4 && critical_depth == 0);
    *sample = raw;
    return read_error;
}

esp_err_t adc_cali_raw_to_voltage(adc_cali_handle_t calibration, int sample, int *mv)
{
    assert(calibration == &calibration_handle && sample == raw);
    *mv = millivolts;
    return conversion_error;
}

void fake_log_warning(const char *tag, const char *message)
{
    assert(tag && message);
    ++warnings;
}

static void set_mains_input(bool high)
{
    assert(irq_enabled && irq_handler);
    GPIO.level = high;
    irq_handler(NULL);
}

static void test_default(void)
{
    assert(tg_power_hold(false) == ESP_ERR_INVALID_STATE);
    tg_power_shutdown();
    assert(hold_writes == 0 && tg_power_rail_voltage() == 0.0f);

    GPIO.level = true;
    assert(tg_power_init() == ESP_OK && hold_level);
    assert(tg_power_mains_lost());
    set_mains_input(false);
    assert(!tg_power_mains_lost());
    set_mains_input(true);
    assert(tg_power_mains_lost());
    assert(adc_mappings == 0 && adc_inits == 0 && tg_power_rail_voltage() == 0.0f);

    tg_power_shutdown();
    assert(!hold_level);
    assert(tg_power_init() == ESP_OK && !hold_level);
    assert(hold_writes == 2 && irq_handlers_added == 1);
    assert(tg_power_hold(true) == ESP_OK && hold_level);
}

static void test_interrupt_retry(void)
{
    irq_type_error = ESP_FAIL;
    assert(tg_power_init() == ESP_FAIL && hold_level);
    assert(!irq_handler && irq_handlers_removed == 1);
    irq_type_error = ESP_OK;
    assert(tg_power_init() == ESP_OK);
    assert(hold_writes == 1 && irq_handlers_added == 2);
}

static void test_calibrated(void)
{
    assert(tg_power_init() == ESP_OK && adc_inits == 1);
    assert(fabsf(tg_power_rail_voltage() - 4.4f) < 0.001f);
    read_error = ESP_FAIL;
    assert(tg_power_rail_voltage() == 0.0f);
    read_error = ESP_OK;
    conversion_error = ESP_FAIL;
    assert(tg_power_rail_voltage() == 0.0f);
    conversion_error = ESP_OK;
    raw = 4095;
    assert(tg_power_rail_voltage() == 0.0f);
}

static void test_fallback(void)
{
    calibration_error = ESP_ERR_NOT_SUPPORTED;
    assert(tg_power_init() == ESP_OK && warnings == 1);
    assert(fabsf(tg_power_rail_voltage() - 3.301f) < 0.002f);
    assert(tg_power_init() == ESP_OK && adc_inits == 1);
}

static void test_adc_gpio_mapping(void)
{
    mapping_error = ESP_FAIL;
    assert(tg_power_init() == ESP_FAIL && hold_level);
    assert(adc_mappings == 1 && adc_inits == 0);
    assert(tg_power_rail_voltage() == 0.0f);

    mapping_error = ESP_OK;
    mapped_unit = ADC_UNIT_2;
    assert(tg_power_init() == ESP_ERR_INVALID_ARG && adc_inits == 0);

    mapped_unit = ADC_UNIT_1;
    assert(tg_power_init() == ESP_OK && adc_mappings == 3 && adc_inits == 1);
    assert(irq_handlers_added == 1 && hold_writes == 1);
}

static void test_adc_retry(void)
{
    calibration_error = ESP_ERR_NO_MEM;
    assert(tg_power_init() == ESP_ERR_NO_MEM && hold_level);
    assert(adc_deletes == 1 && tg_power_rail_voltage() == 0.0f);
    calibration_error = ESP_OK;
    assert(tg_power_init() == ESP_OK);
    assert(adc_inits == 2 && irq_handlers_added == 1 && hold_writes == 1);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    if (strcmp(argv[1], "default") == 0) {
        test_default();
    } else if (strcmp(argv[1], "interrupt-retry") == 0) {
        test_interrupt_retry();
    } else if (strcmp(argv[1], "calibrated") == 0) {
        test_calibrated();
    } else if (strcmp(argv[1], "fallback") == 0) {
        test_fallback();
    } else if (strcmp(argv[1], "adc-gpio-mapping") == 0) {
        test_adc_gpio_mapping();
    } else if (strcmp(argv[1], "adc-retry") == 0) {
        test_adc_retry();
    } else {
        return 2;
    }
    printf("PASS %s\n", argv[1]);
    return 0;
}
