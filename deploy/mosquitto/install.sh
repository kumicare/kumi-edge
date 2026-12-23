#!/usr/bin/env bash
# Run it only from the root-only directory that README.md creates.
# Never prints generated passwords. First install only; refuses overwrite.
# Does not start the broker: README.md gives the required order.
set -euo pipefail
umask 077

die() { echo "Stopped, nothing was changed: $1" >&2; exit 1; }
# Root owns the path and every directory above it, and nobody else may write. This also refuses
# links, because the mode of a link is always 777.
trusted() {
  local path=$1
  while [[ $(stat -c %u "$path") == 0 && $((0$(stat -c %a "$path") & 022)) == 0 ]]; do
    if [[ $path == / ]]; then return 0; fi
    path=$(dirname "$path")
  done
  return 1
}

[[ $EUID -eq 0 ]] || die 'run this installer with sudo.'
source_dir=$(cd -- "$(dirname -- "$0")" && pwd -P)
root=/opt/kumi-care/mosquitto
trusted "$source_dir" || die "somebody else can change $source_dir."
[[ -z $(find "$source_dir" \( ! -user root -o -perm /022 \) -print -quit) ]] ||
  die "somebody else can change a file in $source_dir, or it is a link."
for file in acl mosquitto.conf compose.yaml gateway_account.py; do
  [[ -s $source_dir/$file ]] || die "$file is missing."
done
client_dir=/home/che/.config/kumi-care
[[ ! -e "$root" && ! -e "$client_dir" ]] || {
  echo 'Existing deployment/client files found; refusing to overwrite.' >&2; exit 1;
}
[[ $(id -u che) -eq 1000 ]] || { echo 'Unexpected service operator.' >&2; exit 1; }
if ss -lntH | awk '{print $4}' | grep -Eq ':888[34]$'; then
  echo 'Port 8883 or 8884 is already occupied.' >&2; exit 1
fi
apt-get update
DEBIAN_FRONTEND=noninteractive apt-get install -y docker.io docker-compose-v2 openssl
systemctl enable --now docker
# Resolve the maintained 2.x image once, then run by immutable digest.
docker pull eclipse-mosquitto:2
image=$(docker image inspect --format '{{index .RepoDigests 0}}' eclipse-mosquitto:2)
[[ "$image" == eclipse-mosquitto@sha256:* ]] || { echo 'Image digest resolution failed.' >&2; exit 1; }
install -d -m 750 "$root" "$root/config" "$root/certs" "$root/data"
install -d -m 700 "$root/ca" "$root/admin"
install -m 644 "$source_dir/compose.yaml" "$source_dir/gateway_account.py" "$root"
install -m 640 "$source_dir/mosquitto.conf" "$root/config/mosquitto.conf"
install -m 640 "$source_dir/acl" "$root/config/acl"
printf 'MOSQUITTO_IMAGE=%s\n' "$image" > "$root/.env"

openssl req -x509 -newkey rsa:3072 -nodes -sha256 -days 3650 \
  -subj '/CN=Kumi Care MQTT CA' \
  -addext 'basicConstraints=critical,CA:TRUE' \
  -addext 'keyUsage=critical,keyCertSign,cRLSign' \
  -keyout "$root/ca/ca.key" -out "$root/ca/ca.crt" 2>/dev/null
openssl req -newkey rsa:3072 -nodes -sha256 \
  -subj '/CN=kumi.kumiland.cloud' \
  -keyout "$root/certs/server.key" -out "$root/ca/server.csr" 2>/dev/null
cat > "$root/ca/server.ext" <<'EXT'
subjectAltName=DNS:kumi.kumiland.cloud
basicConstraints=critical,CA:FALSE
keyUsage=critical,digitalSignature,keyEncipherment
extendedKeyUsage=serverAuth
EXT
openssl x509 -req -in "$root/ca/server.csr" -CA "$root/ca/ca.crt" \
  -CAkey "$root/ca/ca.key" -CAcreateserial -days 365 -sha256 \
  -extfile "$root/ca/server.ext" -out "$root/certs/server.crt" 2>/dev/null
openssl verify -CAfile "$root/ca/ca.crt" -verify_hostname kumi.kumiland.cloud "$root/certs/server.crt"

# Secrets are written directly to files, never shell arguments or output.
# -I: without it, Python would import modules from the current directory.
python3 -I - "$root" <<'PY'
import pathlib, secrets, sys
root = pathlib.Path(sys.argv[1])
subscriber = secrets.token_hex(32)
(root / 'config/passwords').write_text(f'care-backend:{subscriber}\n')
# 8884 is the loopback listener; kumi-center must resolve the name to 127.0.0.1.
(root / 'admin/backend.env').write_text(f'MQTT_HOST=kumi.kumiland.cloud\nMQTT_PORT=8884\nMQTT_USERNAME=care-backend\nMQTT_PASSWORD={subscriber}\n')
PY
# Convert plaintext password file to salted hashes before starting the broker.
docker run --rm --network none --user 0:0 \
  --entrypoint mosquitto_passwd -v "$root/config:/work" "$image" -U /work/passwords
chown -R 1883:1883 "$root/config" "$root/certs" "$root/data"
chmod 640 "$root/config/"* "$root/certs/"*
python3 -I "$root/gateway_account.py" add gateway-a
python3 -I "$root/gateway_account.py" add gateway-b
cd "$root"
docker compose config --quiet
# Docker host networking does not bypass UFW. Do not enable/reset an inactive
# firewall (which could disturb existing SSH/LINE); add only the required rule.
if command -v ufw >/dev/null && ufw status | grep -q '^Status: active'; then
  ufw allow 8883/tcp comment 'Kumi Care authenticated TLS MQTT'
fi
# The public certificate for clients. che writes it, because che could turn any part of that path
# into a link and make root write elsewhere. Nothing that runs as root reads it.
runuser -u che -- sh -c 'umask 077; mkdir -p "$1" && cat > "$1/ca.crt" && chmod 644 "$1/ca.crt"' \
  sh "$client_dir" < "$root/ca/ca.crt" || echo "Warning: could not write $client_dir/ca.crt." >&2
systemctl is-active caddy
printf '\nInstalled, not started. Credentials: %s/admin (root only).\n' "$root"
printf 'Next: follow README.md to start and check the broker. Server certificate expires in 365 days.\n'
