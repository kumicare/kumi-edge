#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
board=${1:?esp32 or esp32s3}
[[ $board == esp32 || $board == esp32s3 ]] || exit 2
jobs=${CI_BUILD_JOBS:-1}
[[ $jobs =~ ^[1-9][0-9]*$ ]] || {
    echo "Invalid CI_BUILD_JOBS: $jobs" >&2
    exit 2
}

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

build_one() {
    local app=$1
    echo "Building $app ($board)"
    pio run -d "$app" -e "$board"
    local bin="$app/.pio/build/$board/firmware.bin"
    test -s "$bin"
    test "$(wc -c < "$bin")" -le 1048576
}

if ((${#apps[@]} == 0)); then
    echo "No apps found to build" >&2
    exit 1
fi

# Build the first app sequentially so PlatformIO populates or verifies
# its shared packages before any parallel invocations run.
build_one "${apps[0]}"

rest=("${apps[@]:1}")
if ((${#rest[@]} == 0)); then
    exit 0
fi

if ((jobs == 1)); then
    for app in "${rest[@]}"; do
        build_one "$app"
    done
    exit 0
fi

logdir=$(mktemp -d)
trap 'rm -rf "$logdir"' EXIT
failed=0
idx=0
total=${#rest[@]}

while ((idx < total)); do
    pids=()
    logs=()
    batch_apps=()
    for ((slot = 0; slot < jobs && idx < total; slot++, idx++)); do
        app=${rest[$idx]}
        log="$logdir/$idx.log"
        (build_one "$app") >"$log" 2>&1 &
        pids+=("$!")
        logs+=("$log")
        batch_apps+=("$app")
    done
    for ((i = 0; i < ${#pids[@]}; i++)); do
        status=0
        if wait "${pids[$i]}"; then
            status=0
        else
            status=$?
            failed=1
        fi
        echo "--- ${batch_apps[$i]} ($board) exit=$status ---"
        cat "${logs[$i]}"
    done
done

exit "$failed"
