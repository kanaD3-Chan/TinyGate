#!/bin/sh
set -eu

test_dir=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
component_dir=$(dirname -- "$test_dir")
build_dir=$(mktemp -d)
trap 'rm -rf -- "$build_dir"' EXIT
trap 'exit 1' HUP INT TERM

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror \
    -I"$component_dir/include" -I"$test_dir/mock_sdk" \
    "$component_dir/src/tg_board_led.c" "$test_dir/tg_board_led_test.c" \
    -o "$build_dir/tg_board_led_test"
"$build_dir/tg_board_led_test"
