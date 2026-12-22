#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
board=${1:?esp32 or esp32s3}
[[ $board == esp32 || $board == esp32s3 ]] || exit 2

# A probe build alone never links the application components.
shopt -s nullglob
apps=(firmware/ble_probe tests/*/idf_app)
for module in firmware/components/*/; do
    name=$(basename "$module")
    if [[ $name == connectivity && -f ${module}connectivity.hpp && ! -d tests/connectivity/idf_app ]]; then
        apps+=(tests/ci_connectivity)
    elif [[ ! -f tests/$name/idf_app/platformio.ini ]]; then
        echo "Missing ESP-IDF compile harness for $name" >&2
        exit 1
    fi
done
for app in "${apps[@]}"; do
    echo "Building $app ($board)"
    pio run -d "$app" -e "$board"
    bin="$app/.pio/build/$board/firmware.bin"
    test -s "$bin"
    test "$(wc -c < "$bin")" -le 1048576
done
