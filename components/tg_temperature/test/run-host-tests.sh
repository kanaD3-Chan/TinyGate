#!/bin/sh
set -eu

test_dir=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
component=$(dirname -- "$test_dir")
build_dir=$(mktemp -d)
trap 'rm -rf -- "$build_dir"' EXIT

mkdir -p "$build_dir/include/driver"
for header in esp_err.h esp_log.h driver/temperature_sensor.h; do
    printf '#include "fake_sdk.h"\n' > "$build_dir/include/$header"
done

gcc -std=c11 -Wall -Wextra -Werror \
    -I"$component/include" -I"$test_dir" -I"$build_dir/include" \
    "$component/src/tg_temperature.c" "$test_dir/tg_temperature_test.c" \
    -o "$build_dir/tg_temperature_test"
"$build_dir/tg_temperature_test"
