# Sourced before a README block. Replaces the commands that need the VPS, so that the block
# itself runs unchanged. HELPER is a root shell on a volume that stands for the VPS disk.
# BROKER and CENTER stand for the kumi-care-mosquitto and kumi-center containers.
root=/opt/kumi-care/mosquitto

on_vps() { command docker exec --workdir "$root" "$HELPER" "$@"; }
cd() { test "$1" = "$root"; }
cp() { on_vps cp "$@"; }
mv() { on_vps mv "$@"; }
sed() { on_vps sed "$@"; }
grep() { if [[ ${*: -1} == admin/* ]]; then on_vps grep "$@"; else command grep "$@"; fi; }
ls() { on_vps ls "$@"; }
find() { on_vps find "$@"; }
install() { on_vps install "$@"; }
test() { if [[ $1 == -[es] ]]; then on_vps test "$@"; else builtin test "$@"; fi; }
ss() { [ -z "${SS_FAILS:-}" ] || return 1; command docker exec "$BROKER" netstat -lnt; }
python3() {
  [ -z "${CHECK_FAILS:-}" ] && [ "$1 $2" = "-I $root/gateway_account.py" ] || return 1
  on_vps test -s "$2" && "$PYTHON" "$TESTS/vps_account.py" "${@:3}"
}

start_broker() {
  command docker start "$BROKER" >/dev/null
  # Docker cannot publish a loopback listener, so a forwarder inside the container does.
  command docker exec --detach "$BROKER" nc -lk -p 9884 -e nc 127.0.0.1 8884
}

create_broker() {
  # As compose.yaml, except for the network. Subpaths resolve at every start, like bind mounts.
  mount="type=volume,source=$VOLUME,volume-nocopy"
  command docker create --pull=never --name "$BROKER" --user 1883:1883 --read-only --cap-drop ALL \
    --security-opt no-new-privileges:true \
    --publish 127.0.0.1::8883 --publish 127.0.0.1::9884 \
    --mount "$mount,volume-subpath=config,target=/mosquitto/config,readonly" \
    --mount "$mount,volume-subpath=certs,target=/mosquitto/certs,readonly" \
    --mount "$mount,volume-subpath=data,target=/mosquitto/data" "$IMAGE" >/dev/null
}

docker() {
  case "$*" in
    'compose stop') [ -n "${STOP_FAILS:-}" ] || command docker stop "$BROKER" ;;
    # Compose leaves a running container alone when compose.yaml did not change.
    'compose up -d') [ "$(command docker inspect -f '{{.State.Running}}' "$BROKER")" = true ] || start_broker ;;
    'compose up -d --force-recreate') command docker rm --force "$BROKER" >/dev/null; create_broker; start_broker ;;
    'stop kumi-center') command docker stop "$CENTER" ;;
    "ps --format {{.Names}}")
      names=$(command docker ps --format '{{.Names}}')
      names=${names//$BROKER/kumi-care-mosquitto}
      echo "${names//$CENTER/kumi-center}" ;;
    'exec kumi-care-mosquitto '*) command docker exec "$BROKER" "${@:3}" ;;
    *) echo "vps.sh does not know: docker $*" >&2; return 1 ;;
  esac
}
