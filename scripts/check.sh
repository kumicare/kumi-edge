#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -f "$tmp/door" "$tmp/analysis.plist"; rmdir "$tmp"' EXIT
python -m unittest discover -s tests
(cd legacy/python-bridge && python -m unittest discover -s tests)
clang-format --dry-run --Werror $(git ls-files -- 'firmware/*.cpp' 'firmware/*.hpp' 'tests/*.cpp')
clang++ -std=c++17 -Wall -Wextra -Werror tests/door_ad_test.cpp -o "$tmp/door"
"$tmp/door"
clang++ --analyze -std=c++17 tests/door_ad_test.cpp -o "$tmp/analysis.plist"
python - "$tmp/analysis.plist" <<'PY'
import plistlib, sys
with open(sys.argv[1], "rb") as result:
    if plistlib.load(result)["diagnostics"]:
        sys.exit("Clang analyzer findings")
PY
