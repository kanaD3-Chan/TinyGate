#!/bin/sh
set -eu

test_dir=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
component=$(dirname -- "$test_dir")
build_dir=$(mktemp -d)
trap 'rm -rf -- "$build_dir"' EXIT

mkdir -p "$build_dir/include/freertos"
for header in esp_err.h esp_event.h esp_log.h esp_netif.h esp_wifi.h esp_wifi_default.h \
    freertos/FreeRTOS.h freertos/task.h nvs_flash.h nvs.h; do
    printf '#include "fake_sdk.h"\n' > "$build_dir/include/$header"
done

gcc -std=c11 -Wall -Wextra -Werror \
    -I"$component/include" -I"$test_dir" -I"$build_dir/include" \
    "$component/src/tg_wifi.c" "$component/src/wifi_credentials.c" \
    "$test_dir/fake_sdk.c" "$test_dir/tg_wifi_test.c" -o "$build_dir/tg_wifi_test"
"$build_dir/tg_wifi_test"
