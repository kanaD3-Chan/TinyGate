#!/bin/sh
set -eu

test_dir=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
component_dir=$(dirname -- "$test_dir")
repo_dir=$(CDPATH='' cd -- "$component_dir/../.." && pwd)
build_dir=$(mktemp -d)
trap 'rm -rf -- "$build_dir"' EXIT
trap 'exit 1' HUP INT TERM

# Use the production Kconfig defaults so a regression changes the tested config.
awk '
    $1 == "config" { symbol = $2 }
    $1 == "default" && symbol ~ /^TG_DISPLAY_/ {
        print "#define CONFIG_" symbol " " $2
    }
' "$component_dir/Kconfig" > "$build_dir/sdkconfig.h"

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror \
    -I"$build_dir" -I"$test_dir/mock_sdk" \
    -I"$component_dir/include" -I"$component_dir/src" \
    "$component_dir/src/tg_display.c" "$component_dir/src/display_canvas.c" \
    "$test_dir/tg_display_test.c" -o "$build_dir/tg_display_test"
"$build_dir/tg_display_test"

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I"$component_dir/src" \
    "$component_dir/src/display_canvas.c" "$repo_dir/tests/display_canvas_test.c" \
    -o "$build_dir/display_canvas_test"
"$build_dir/display_canvas_test"
