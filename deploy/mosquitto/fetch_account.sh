#!/usr/bin/env bash
# On the Mac: copy the account of one board from the VPS to .local/<gateway>.env, mode 600.
# Usage: bash deploy/mosquitto/fetch_account.sh gateway-a
#
# The file gets its final name only when it is complete. Until then an older file stays as it is.
set -euo pipefail
umask 077
die() { echo "Stopped, .local was not changed: $1" >&2; exit 1; }

gateway=${1:-}
[[ $gateway =~ ^gateway-[a-z0-9-]{1,40}$ ]] || die 'name one board, for example gateway-a.'
cd "$(dirname "$0")/../.."
target=.local/$gateway.env
mkdir -p .local
[[ ! -d $target ]] || die "$target is a directory."
next=$(mktemp ".local/next.XXXXXX")
trap 'rm -f "$next"' EXIT

echo "Type the sudo password of the VPS user and press Enter. No prompt appears." >&2
# The terminal session mixes the sudo prompt and CR line ends into the output.
ssh -t kumi "sudo cat /opt/kumi-care/mosquitto/admin/$gateway.env" |
  tr -d '\r' | grep -E '^(MQTT|CARE)_[A-Z_]+=' > "$next" || die 'the VPS did not send the account.'
# Exactly these eight lines, so a shortened or mixed-up file is never used.
sed -E 's/^MQTT_PASSWORD=[0-9a-f]{64}$/MQTT_PASSWORD=complete/' "$next" | cmp -s - <(cat <<EOF
MQTT_HOST=kumi.kumiland.cloud
MQTT_PORT=8883
MQTT_CLIENT_ID=$gateway
MQTT_USERNAME=$gateway
MQTT_PASSWORD=complete
CARE_HOME_ID=main
CARE_GATEWAY_ID=$gateway
CARE_DEVICE_ID=front-door
EOF
) || die 'the account is incomplete or not the expected one.'
# Replaces a link instead of following it.
mv -f "$next" "$target"
echo "Saved $target."
