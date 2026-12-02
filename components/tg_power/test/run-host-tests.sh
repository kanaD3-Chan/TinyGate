#!/bin/sh
set -eu

test_dir=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
component=$(dirname -- "$test_dir")
build_dir=$(mktemp -d)
trap 'rm -rf -- "$build_dir"' EXIT

for stub in driver/gpio.h esp_adc/adc_cali.h esp_adc/adc_cali_scheme.h \
    esp_adc/adc_oneshot.h esp_attr.h esp_err.h esp_log.h freertos/FreeRTOS.h \
    freertos/portmacro.h hal/gpio_ll.h; do
    mkdir -p "$build_dir/include/$(dirname -- "$stub")"
    printf '#include "fake_sdk.h"\n' > "$build_dir/include/$stub"
done

build_test()
{
    output=$1
    shift
    "${CC:-cc}" -std=c11 -Wall -Wextra -Werror "$@" \
        -I"$component/include" -I"$test_dir" -I"$build_dir/include" \
        "$component/src/tg_power.c" "$test_dir/tg_power_test.c" -lm -o "$build_dir/$output"
}

build_test gpio
"$build_dir/gpio" default
"$build_dir/gpio" interrupt-retry

build_test adc -DTG_POWER_ADC_GPIO=4 -DTG_POWER_DIVIDER_RATIO=2.0
"$build_dir/adc" calibrated
"$build_dir/adc" fallback
"$build_dir/adc" adc-gpio-mapping
"$build_dir/adc" adc-retry
