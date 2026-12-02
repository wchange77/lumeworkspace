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
policy_file="$(realpath -- "$5")"
case "$LUME_STATE" in
  /|"$repo"|"$repo/"*) echo "Keep runtime state outside the source checkout" >&2; exit 2 ;;
esac
# Policy is deliberately operator-owned; do not silently expose an open relay
# to loopback, private/routed networks, or metadata endpoints.
if [[ ! -f "$policy_file" ]]; then
  echo "Supply a TURN policy file containing denied-peer-ip entries only" >&2
  exit 2
fi
policy=$(<"$policy_file")
if ! grep -q '^denied-peer-ip=' <<< "$policy" ||
    grep -Evq '^(#.*|[[:space:]]*|denied-peer-ip=[0-9a-fA-F:.]+(-[0-9a-fA-F:.]+)?)$' <<< "$policy"; then
  echo "Supply a TURN policy file containing denied-peer-ip entries only" >&2
  exit 2
fi

export LUME_UID="$(id -u)" LUME_GID="$(id -g)"
mkdir -p -- "$LUME_STATE"/{hub,signaling/certs,logs}
# Read access to the generated CA only; upstream TLS private keys are 0600.
chmod 755 -- "$LUME_STATE/signaling/certs"
set +x  # Never trace credential generation or reads, even with bash -x.
secret_file="$LUME_STATE/turn.env"
if [[ ! -e "$secret_file" && ! -L "$secret_file" ]]; then
  auth=$(openssl rand -hex 32)
  nonce=$(openssl rand -hex 32)
  (set -o noclobber
   printf 'COTURN_AUTH_SECRET=%s\nCOTURN_NONCE_SECRET=%s\n' "$auth" "$nonce" > "$secret_file")
fi
if [[ ! -f "$secret_file" || -L "$secret_file" || ! -O "$secret_file" || $(stat -c '%a' -- "$secret_file") != 600 ]]; then
  echo "TURN secret file must be owned by the launcher user with mode 0600" >&2
  exit 2
fi
auth= nonce=
while IFS= read -r line || [[ -n "$line" ]]; do
  case "$line" in
    COTURN_AUTH_SECRET=*) auth=${line#*=} ;;
    COTURN_NONCE_SECRET=*) nonce=${line#*=} ;;
    ''|\#*) ;;
    *) echo "Invalid TURN secret file" >&2; exit 2 ;;
  esac
done < "$secret_file"
secret_pattern='^[A-Za-z0-9_+./=-]{32,128}$'
if [[ ! "$auth" =~ $secret_pattern || ! "$nonce" =~ $secret_pattern || "$auth" == "$nonce" ]]; then
  echo "TURN auth and nonce secrets must be distinct, config-safe random strings" >&2
  exit 2
fi

write_private() {
  local dest=$1 tmp
  tmp=$(mktemp -- "$dest.XXXXXX")
  cat > "$tmp"
  mv -fT -- "$tmp" "$dest"
}
printf 'static-auth-secret=%s\nstateless-nonce-secret=%s\n%s\n' "$auth" "$nonce" "$policy" |
  write_private "$LUME_STATE/turnserver.conf"
printf '%s\n' "$auth" | write_private "$LUME_STATE/turn-auth"
unset auth nonce line COTURN_AUTH_SECRET COTURN_NONCE_SECRET
docker compose -p "lume-$1" "${files[@]}" config -q
exec docker compose -p "lume-$1" "${files[@]}" up -d --build
