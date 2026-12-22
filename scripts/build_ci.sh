#!/usr/bin/env bash
# build_ci.sh BOARD        build every app for one board
# build_ci.sh BOARD APP    build one app
# build_ci.sh --list       print every app as a JSON array
set -euo pipefail
cd "$(dirname "$0")/.."
target=${1:?--list, esp32 or esp32s3}
[[ $target == --list || $target == esp32 || $target == esp32s3 ]] || exit 2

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

if [[ $target == --list ]]; then
    (($# == 1)) || exit 2
    python3 -c 'import json, sys; print(json.dumps(sys.argv[1:]))' "${apps[@]}"
    exit 0
fi

if (($# > 1)); then
    known=false
    for app in "${apps[@]}"; do
        [[ $app == "$2" ]] && known=true
    done
    [[ $known == true ]] || {
        echo "Unknown app: $2" >&2
        exit 2
    }
    apps=("$2")
fi

for app in "${apps[@]}"; do
    echo "Building $app ($target)"
    pio run -d "$app" -e "$target"
    bin="$app/.pio/build/$target/firmware.bin"
    test -s "$bin"
    test "$(wc -c < "$bin")" -le 1048576
done
