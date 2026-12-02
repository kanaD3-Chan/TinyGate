#!/bin/sh
set -eu

test_dir=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
component_dir=$(dirname -- "$test_dir")
build_dir=$(mktemp -d "${TMPDIR:-/tmp}/tg-zigbee-tests.XXXXXX")
trap 'rm -rf -- "$build_dir"' EXIT
trap 'exit 1' HUP INT TERM

gcc -std=c11 -Wall -Wextra -Werror -I"$component_dir/src" \
    "$component_dir/src/zigbee_state.c" "$test_dir/zigbee_state_test.c" \
    -o "$build_dir/zigbee_state_test"
"$build_dir/zigbee_state_test"

# Route SDK includes to one mock header so the adapter can build on a bare host.
mkdir -p "$build_dir/include/freertos" "$build_dir/include/ezbee"
for header in esp_err.h sdkconfig.h freertos/FreeRTOS.h freertos/queue.h freertos/task.h \
              nvs_flash.h esp_log.h esp_timer.h esp_coexist.h esp_zigbee.h ezbee/zha.h; do
    ln -s "$test_dir/mock_sdk.h" "$build_dir/include/$header"
done

gcc -std=c11 -Wall -Wextra -Werror -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -I"$build_dir/include" -I"$component_dir/include" \
    "$component_dir/src/zigbee_state.c" "$test_dir/tg_zigbee_adapter_test.c" \
    -o "$build_dir/tg_zigbee_adapter_test"
"$build_dir/tg_zigbee_adapter_test"
