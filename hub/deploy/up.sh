#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
set -euo pipefail
umask 077
if [[ $# != 5 ]]; then
  echo "Usage: bash deploy/up.sh public|box|relay EXTERNAL_IP LOCAL_TURN_IP STATE_DIR TURN_POLICY_FILE" >&2
  exit 2
fi

here=$(cd -- "$(dirname -- "$0")" && pwd)
repo=$(cd -- "$here/../.." && pwd)
files=(-f "$here/compose.yaml")
case "$1" in
  public) ;;
  box) files+=(-f "$here/box.yaml") ;;
  relay) files+=(-f "$here/relay.yaml") ;;
  *) echo "Unknown deployment mode" >&2; exit 2 ;;
esac
export EXTERNAL_IP="$2" INTERNAL_IP="$3"
for address in "$EXTERNAL_IP" "$INTERNAL_IP"; do
  if ! [[ "$address" =~ ^([0-9]{1,3}\.){3}[0-9]{1,3}$ ]]; then
    echo "Expected IPv4 addresses" >&2
    exit 2
  fi
done
export LUME_STATE="$(realpath -m -- "$4")"
export LUME_TURN_POLICY="$(realpath -- "$5")"
case "$LUME_STATE" in
  /|"$repo"|"$repo/"*) echo "Keep runtime state outside the source checkout" >&2; exit 2 ;;
esac
# Policy is deliberately operator-owned; do not silently expose an open relay
# to loopback, private/routed networks, or metadata endpoints.
if [[ ! -f "$LUME_TURN_POLICY" ]] ||
    ! grep -q '^denied-peer-ip=' "$LUME_TURN_POLICY" ||
    grep -Evq '^(#.*|[[:space:]]*|denied-peer-ip=[0-9a-fA-F:.]+(-[0-9a-fA-F:.]+)?)$' "$LUME_TURN_POLICY"; then
  echo "Supply a TURN policy file containing denied-peer-ip entries only" >&2
  exit 2
fi

export LUME_UID="$(id -u)" LUME_GID="$(id -g)"
mkdir -p -- "$LUME_STATE"/{hub,signaling/certs,logs}
# Read access to the generated CA only; upstream TLS private keys are 0600.
chmod 755 -- "$LUME_STATE/signaling/certs"
secret_file="$LUME_STATE/turn.env"
if [[ ! -e "$secret_file" ]]; then
  (set -o noclobber
   printf 'COTURN_AUTH_SECRET=%s\nCOTURN_NONCE_SECRET=%s\n' "$(openssl rand -hex 32)" "$(openssl rand -hex 32)" > "$secret_file")
fi
docker compose --env-file "$secret_file" -p "lume-$1" "${files[@]}" config -q
exec docker compose --env-file "$secret_file" -p "lume-$1" "${files[@]}" up -d --build
