#!/bin/sh
set -eu

test_dir=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
component=$(dirname -- "$test_dir")
build_dir=$(mktemp -d)
trap 'rm -rf -- "$build_dir"' EXIT

mkdir -p "$build_dir/include/freertos" "$build_dir/include/host" \
    "$build_dir/include/nimble" "$build_dir/include/os"
for header in esp_err.h freertos/FreeRTOS.h freertos/task.h host/ble_hs.h \
    nimble/nimble_port.h nvs_flash.h os/os_mbuf.h; do
    printf '#include "fake_sdk.h"\n' > "$build_dir/include/$header"
done

gcc -std=c11 -Wall -Wextra -Werror \
    -I"$component/include" -I"$test_dir" -I"$build_dir/include" \
    "$component/src/tg_ble.c" "$component/src/tg_ble_gatt.c" \
    "$test_dir/fake_sdk.c" "$test_dir/tg_ble_test.c" -o "$build_dir/tg_ble_test"
"$build_dir/tg_ble_test"
for failure in create-cleanup stop port-deinit port-init; do
    "$build_dir/tg_ble_test" "$failure"
done
