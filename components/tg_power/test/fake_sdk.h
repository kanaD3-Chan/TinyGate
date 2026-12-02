#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef int esp_err_t;
enum {
    ESP_OK = 0,
    ESP_FAIL = -1,
    ESP_ERR_NO_MEM = 0x101,
    ESP_ERR_INVALID_ARG = 0x102,
    ESP_ERR_INVALID_STATE = 0x103,
    ESP_ERR_NOT_SUPPORTED = 0x106,
};

enum {
    GPIO_NUM_14 = 14,
    GPIO_NUM_18 = 18,
    GPIO_MODE_INPUT = 1,
    GPIO_MODE_OUTPUT = 2,
    GPIO_PULLUP_DISABLE = 0,
    GPIO_PULLDOWN_DISABLE = 0,
    GPIO_INTR_DISABLE = 0,
    GPIO_INTR_ANYEDGE = 3,
};

typedef struct {
    uint64_t pin_bit_mask;
    int mode;
    int pull_up_en;
    int pull_down_en;
    int intr_type;
} gpio_config_t;

typedef struct { bool level; } gpio_dev_t;
extern gpio_dev_t GPIO;
typedef void (*gpio_isr_t)(void *arg);

esp_err_t gpio_set_level(int pin, uint32_t level);
esp_err_t gpio_config(const gpio_config_t *config);
esp_err_t gpio_install_isr_service(int flags);
esp_err_t gpio_isr_handler_add(int pin, gpio_isr_t handler, void *arg);
esp_err_t gpio_isr_handler_remove(int pin);
esp_err_t gpio_set_intr_type(int pin, int type);
int gpio_get_level(int pin);
int gpio_ll_get_level(gpio_dev_t *gpio, uint32_t pin);

typedef enum { ADC_UNIT_1 = 0, ADC_UNIT_2 } adc_unit_t;
typedef enum { ADC_CHANNEL_4 = 4, ADC_CHANNEL_6 = 6 } adc_channel_t;
enum { ADC_ATTEN_DB_12 = 3, ADC_BITWIDTH_12 = 12 };
typedef struct fake_adc *adc_oneshot_unit_handle_t;
typedef struct fake_calibration *adc_cali_handle_t;
typedef struct { int unit_id; } adc_oneshot_unit_init_cfg_t;
typedef struct { int atten; int bitwidth; } adc_oneshot_chan_cfg_t;
typedef struct { int unit_id; int chan; int atten; int bitwidth; } adc_cali_curve_fitting_config_t;

esp_err_t adc_oneshot_io_to_channel(int gpio, adc_unit_t *unit, adc_channel_t *channel);
esp_err_t adc_oneshot_new_unit(const adc_oneshot_unit_init_cfg_t *config, adc_oneshot_unit_handle_t *out);
esp_err_t adc_oneshot_config_channel(adc_oneshot_unit_handle_t adc, int channel, const adc_oneshot_chan_cfg_t *config);
esp_err_t adc_cali_create_scheme_curve_fitting(const adc_cali_curve_fitting_config_t *config, adc_cali_handle_t *out);
esp_err_t adc_oneshot_del_unit(adc_oneshot_unit_handle_t adc);
esp_err_t adc_oneshot_read(adc_oneshot_unit_handle_t adc, int channel, int *raw);
esp_err_t adc_cali_raw_to_voltage(adc_cali_handle_t calibration, int raw, int *mv);

typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL_ISR(lock) portENTER_CRITICAL(lock)
#define portEXIT_CRITICAL_ISR(lock) portEXIT_CRITICAL(lock)
void portENTER_CRITICAL(portMUX_TYPE *lock);
void portEXIT_CRITICAL(portMUX_TYPE *lock);

#define IRAM_ATTR
void fake_log_warning(const char *tag, const char *message);
#define ESP_LOGW(tag, ...) fake_log_warning(tag, __VA_ARGS__)
