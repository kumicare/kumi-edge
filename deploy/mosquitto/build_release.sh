#!/usr/bin/env bash
# Pack the broker files into .local/kumi-broker.tar and print its SHA-256.
# The hash is typed on the VPS, so a file that was changed there is noticed.
set -euo pipefail
cd "$(dirname "$0")/../.."
mkdir -p .local
stage=$(mktemp -d .local/broker.XXXXXX)
trap 'rm -r "${stage:?}"' EXIT
(cd deploy/mosquitto && cp acl mosquitto.conf compose.yaml gateway_account.py install.sh "../../$stage")
COPYFILE_DISABLE=1 tar --no-xattrs -C "$stage" -cf .local/kumi-broker.tar .
if command -v sha256sum >/dev/null; then sum=sha256sum; else sum='shasum -a 256'; fi
$sum .local/kumi-broker.tar
