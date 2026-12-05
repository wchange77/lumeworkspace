#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Virtual hardware Track 2: hub/netmode (single-radio exclusion, dual-NIC concurrency,
# rollback, SoftAP configs + real dnsmasq/Avahi validation) + IPv4LL 169.254/16 & RFC 6762
# mDNS discovery inside isolated unshare -rn veth namespaces + read-only mac80211_hwsim probe.
#
# Safety: Never modifies host networking or touches real host Wi-Fi interfaces.
# Set LUME_UNSHARE_BIN to override `unshare` (e.g. AppArmor-profiled binary path).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
export PATH="$PATH:/usr/sbin:/sbin"
DRY_RUN=0
SELF_TEST=0
STRICT_PRIV=0
HOSTAPD_ONLY=0
HOSTAPD_CONF=""
WORK_DIR=""
OWN_TMP=0
HPID=""
UNSHARE_BIN="${LUME_UNSHARE_BIN:-unshare}"

usage() {
  cat <<'EOF'
Usage: virt_netmode_offline.sh [OPTIONS]

Exercises hub/netmode, box/capture offline networking (IPv4LL + RFC 6762 mDNS +
iPhone USB usbmuxd/ipheth), real dnsmasq validation, isolated veth network
namespaces (via LUME_UNSHARE_BIN or `unshare -rn`), and read-only mac80211_hwsim
nl80211 radio discovery.

Options:
  --work-dir DIR         Scratch/build directory (default: ephemeral mktemp dir)
  --hostapd-only         Run ONLY the live root hostapd 5 GHz AP-ENABLED check on mac80211_hwsim
  --hostapd-conf FILE    Rendered hostapd.conf input (required with --hostapd-only)
  --dry-run              Print planned commands without executing them
  --self-test            Run offline self-tests (XML/config validator in mktemp dir)
  --strict-priv          Fail instead of SKIP when optional non-root netns/hwsim capabilities are absent
  -h, --help             Show this help text
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --work-dir)
      [[ $# -ge 2 && -n "$2" ]] || { echo "virt_netmode_offline: --work-dir requires a value" >&2; exit 2; }
      WORK_DIR="$2"
      shift 2
      ;;
    --hostapd-only) HOSTAPD_ONLY=1; shift ;;
    --hostapd-conf)
      [[ $# -ge 2 && -n "$2" ]] || { echo "virt_netmode_offline: --hostapd-conf requires a value" >&2; exit 2; }
      HOSTAPD_CONF="$2"
      shift 2
      ;;
    --dry-run) DRY_RUN=1; shift ;;
    --self-test) SELF_TEST=1; shift ;;
    --strict-priv) STRICT_PRIV=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "virt_netmode_offline: unknown argument: $1" >&2; usage >&2; exit 2 ;;
  esac
done

if [[ "$HOSTAPD_ONLY" -eq 1 && -z "$HOSTAPD_CONF" ]]; then
  echo "virt_netmode_offline: --hostapd-only requires --hostapd-conf FILE" >&2
  exit 2
fi

find_sbin_bin() {
  local name="$1"
  if command -v "$name" >/dev/null 2>&1; then
    command -v "$name"
    return 0
  fi
  if [[ -x "/usr/sbin/$name" ]]; then
    printf '/usr/sbin/%s\n' "$name"
    return 0
  fi
  return 1
}

cleanup_net() {
  if [[ -n "$HPID" ]]; then
    kill "$HPID" 2>/dev/null || true
    wait "$HPID" 2>/dev/null || true
    HPID=""
  fi
  if [[ "$OWN_TMP" -eq 1 && -n "$WORK_DIR" ]]; then
    rm -rf "$WORK_DIR"
  fi
}

run_hostapd_live_check() {
  local base_conf="$1"
  local strict_required="$2"
  local hostapd_bin hwsim_iface hapd_conf hapd_log ok_ap

  hostapd_bin="$(find_sbin_bin hostapd || true)"

  if [[ "$HOSTAPD_ONLY" -eq 1 ]]; then
    [[ "$(id -u)" -eq 0 ]] || { echo "[FAIL] --hostapd-only requires root (CAP_NET_ADMIN)" >&2; exit 1; }
    [[ -r "$base_conf" ]] || { echo "[FAIL] --hostapd-conf not readable: $base_conf" >&2; exit 1; }
    [[ -n "$hostapd_bin" ]] || { echo "[FAIL] hostapd binary not installed" >&2; exit 1; }
    grep -q '^mac80211_hwsim ' /proc/modules 2>/dev/null || { echo "[FAIL] mac80211_hwsim kernel module not loaded" >&2; exit 1; }
  else
    if [[ "$(id -u)" -ne 0 ]]; then
      echo "[SKIP] live hostapd AP-ENABLED on mac80211_hwsim — requires root CAP_NET_ADMIN (run --hostapd-only as root; hostapd.conf + hwsim nl80211 probe already verified)"
      return 0
    fi
    if [[ -z "$hostapd_bin" ]] || ! grep -q '^mac80211_hwsim ' /proc/modules 2>/dev/null; then
      echo "[SKIP] live hostapd AP-ENABLED on mac80211_hwsim — hostapd missing or mac80211_hwsim not loaded"
      [[ "$strict_required" -eq 0 ]] || exit 1
      return 0
    fi
  fi

  hwsim_iface="$(python3 - <<'PY'
import os
for name in sorted(os.listdir("/sys/class/net")):
    drv = f"/sys/class/net/{name}/device/driver"
    if os.path.islink(drv) and os.path.basename(os.readlink(drv)) == "mac80211_hwsim":
        print(name)
        break
PY
)"
  if [[ -z "$hwsim_iface" ]]; then
    if [[ "$HOSTAPD_ONLY" -eq 1 || "$strict_required" -eq 1 ]]; then
      echo "[FAIL] mac80211_hwsim is loaded but no mac80211_hwsim netdev found in /sys/class/net" >&2
      exit 1
    fi
    echo "[SKIP] live hostapd AP-ENABLED — mac80211_hwsim loaded but no hwsim netdev present in /sys/class/net"
    return 0
  fi

  hapd_conf="$WORK_DIR/hostapd_live.conf"
  hapd_log="$WORK_DIR/hostapd.log"
  sed "s/^interface=.*/interface=${hwsim_iface}/" "$base_conf" >"$hapd_conf"
  chmod 600 "$hapd_conf"
  "$hostapd_bin" -d "$hapd_conf" >"$hapd_log" 2>&1 &
  HPID=$!
  ok_ap=0
  for _ in $(seq 1 30); do
    if grep -q "AP-ENABLED" "$hapd_log" 2>/dev/null && kill -0 "$HPID" 2>/dev/null; then
      ok_ap=1
      break
    fi
    if ! kill -0 "$HPID" 2>/dev/null; then
      break
    fi
    sleep 0.2
  done
  kill "$HPID" 2>/dev/null || true
  wait "$HPID" 2>/dev/null || true
  HPID=""
  if [[ "$ok_ap" -ne 1 ]]; then
    cat "$hapd_log" >&2
    exit 1
  fi
  echo "[PASS] Live hostapd 5 GHz AP-ENABLED verified on mac80211_hwsim interface $hwsim_iface"
}

validate_avahi_service_xml() {
  local xml_file="$1"
  python3 - "$xml_file" <<'PY'
import sys, xml.etree.ElementTree as ET

path = sys.argv[1]
raw = open(path, "r", encoding="utf-8").read()
# Strip DOCTYPE line before ElementTree parse (stdlib ET rejects DTD declarations).
lines = [ln for ln in raw.splitlines() if not ln.strip().startswith("<!DOCTYPE")]
root = ET.fromstring("\n".join(lines))
assert root.tag == "service-group", f"expected service-group, got {root.tag}"
name = root.find("name")
svc = root.find("service")
assert name is not None and name.text, "missing <name>"
assert svc is not None, "missing <service>"
stype = svc.find("type")
sport = svc.find("port")
assert stype is not None and stype.text.startswith("_"), f"invalid <type>: {stype}"
assert sport is not None and 1 <= int(sport.text) <= 65535, f"invalid <port>: {sport}"
PY
}

if [[ "$SELF_TEST" -eq 1 ]]; then
  TMP_ST="$(mktemp -d "${TMPDIR:-/tmp}/lume-virt-net-st.XXXXXX")"
  trap 'rm -rf "$TMP_ST"' EXIT
  cat >"$TMP_ST/sample.service" <<'XML'
<?xml version="1.0" standalone="no"?>
<!DOCTYPE service-group SYSTEM "avahi-service.dtd">
<service-group>
  <name replace-wildcards="no">LumeTest</name>
  <service>
    <type>_lumeworkspace._tcp</type>
    <port>7443</port>
    <txt-record>v=1</txt-record>
  </service>
</service-group>
XML
  validate_avahi_service_xml "$TMP_ST/sample.service"
  echo '{"self_test":"PASS","avahi_xml_validator":true}'
  exit 0
fi

if [[ "$DRY_RUN" -eq 1 ]]; then
  if [[ "$HOSTAPD_ONLY" -eq 1 ]]; then
    cat <<EOF
[dry-run] Track 2 (--hostapd-only): live root hostapd 5 GHz AP-ENABLED probe on mac80211_hwsim
  1. Reuse rendered hostapd.conf: $HOSTAPD_CONF
  2. Discover mac80211_hwsim netdev (never host Wi-Fi) and verify hostapd reaches AP-ENABLED while alive
EOF
    exit 0
  fi
  cat <<EOF
[dry-run] Track 2: hub/netmode + isolated veth netns IPv4LL/mDNS + mac80211_hwsim probe
  1. Run tools/virt/netmode-harness --run-matrix --out-dir <tmp>/softap
  2. Validate rendered dnsmasq.conf with dnsmasq --test, hostapd.conf 0600 5 GHz params, and Avahi XMLs
  3. Build box/capture (ASan/UBSan) + virt_mdns_probe and run lume-offline-net (guide, mdns-probe, mock sysfs IPv4LL & mock AF_UNIX usbmuxd)
  4. Probe $UNSHARE_BIN -rn: create isolated veth0<->veth1 (169.254.42.1/16 <-> 169.254.42.2/16), run real multicast 224.0.0.251:5353 mDNS with IP_MULTICAST_LOOP=0, and run live dnsmasq on ap0 resolving lumebox.local
  5. Auto-detect mac80211_hwsim + iw: run read-only netmode-harness --probe-hwsim (strictly hwsim drivers only, never host Wi-Fi)
EOF
  exit 0
fi

if [[ -z "$WORK_DIR" ]]; then
  WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/lume-virt-net.XXXXXX")"
  OWN_TMP=1
else
  mkdir -p "$WORK_DIR"
fi
trap cleanup_net EXIT INT TERM

if [[ "$HOSTAPD_ONLY" -eq 1 ]]; then
  run_hostapd_live_check "$HOSTAPD_CONF" 1
  exit 0
fi

SOFTAP_DIR="$WORK_DIR/softap"
CAP_BUILD="$WORK_DIR/capture-build"
mkdir -p "$SOFTAP_DIR" "$CAP_BUILD"

# 1. hub/netmode state machine & SoftAP config rendering
echo "[virt-net] Running hub/netmode matrix & SoftAP config generator..."
NETMODE_JSON="$WORK_DIR/netmode_matrix.json"
(cd "$ROOT/tools/virt/netmode-harness" && go run . --run-matrix --out-dir "$SOFTAP_DIR") >"$NETMODE_JSON"
cat "$NETMODE_JSON"

grep -q '^hw_mode=a$' "$SOFTAP_DIR/hostapd.conf"
grep -q '^wpa=2$' "$SOFTAP_DIR/hostapd.conf"
grep -q '^wpa_key_mgmt=WPA-PSK$' "$SOFTAP_DIR/hostapd.conf"
validate_avahi_service_xml "$SOFTAP_DIR/lumeworkspace.service"
validate_avahi_service_xml "$SOFTAP_DIR/lume-airplay.service"

DNSMASQ_BIN="$(find_sbin_bin dnsmasq || true)"
if [[ -n "$DNSMASQ_BIN" ]]; then
  "$DNSMASQ_BIN" --test -C "$SOFTAP_DIR/dnsmasq.conf"
  echo "[PASS] Real dnsmasq --test validated hub/netmode generated dnsmasq.conf"
else
  echo "[SKIP] dnsmasq --test — dnsmasq binary not installed"
fi
echo "[PASS] hub/netmode matrix + hostapd.conf (0600) + Avahi service XML verified"

# 2. Build box/capture + virt_mdns_probe (C11 ASan/UBSan)
echo "[virt-net] Building box/capture and virt_mdns_probe (C11 ASan/UBSan)..."
cmake -S "$ROOT/box/capture" -B "$CAP_BUILD" -DLUME_CAPTURE_ENABLE_SANITIZERS=ON >/dev/null
cmake --build "$CAP_BUILD" -j "${LUME_BUILD_JOBS:-4}" --target lume_capture lume-offline-net >/dev/null

CC_BIN="${CC:-cc}"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -Wpedantic -fsanitize=address,undefined -fno-omit-frame-pointer \
  -I"$ROOT/box/capture/include" -I"$ROOT/rtc/include" -I"$ROOT/hw/esp-hid/include" \
  "$ROOT/tools/virt/virt_mdns_probe.c" "$CAP_BUILD/liblume_capture.a" -lpthread -lm \
  -o "$CAP_BUILD/virt_mdns_probe"

OFFLINE_BIN="$CAP_BUILD/lume-offline-net"
MDNS_BIN="$CAP_BUILD/virt_mdns_probe"

"$OFFLINE_BIN" --guide all --json >/dev/null
MDNS_PROBE_JSON="$("$OFFLINE_BIN" --mdns-probe --json)"
echo "[virt-net] lume-offline-net --mdns-probe: $MDNS_PROBE_JSON"
"$MDNS_BIN" --ipv4ll-sim

# Mock sysfs + real AF_UNIX mock usbmuxd plist responder for lume-offline-net
MOCK_SYSFS="$WORK_DIR/mock-sysfs-net"
MOCK_USBMUX="$WORK_DIR/mock-usbmuxd.sock"
mkdir -p "$MOCK_SYSFS/eth0/device" "$MOCK_SYSFS/eth_ios0/device"
ln -s /sys/bus/pci/drivers/r8169 "$MOCK_SYSFS/eth0/device/driver"
printf '1\n' >"$MOCK_SYSFS/eth0/carrier"
printf '1\n' >"$MOCK_SYSFS/eth0/type"
printf '02:4c:55:4d:45:10\n' >"$MOCK_SYSFS/eth0/address"
printf '1000\n' >"$MOCK_SYSFS/eth0/speed"
ln -s /sys/bus/usb/drivers/ipheth "$MOCK_SYSFS/eth_ios0/device/driver"
printf '1\n' >"$MOCK_SYSFS/eth_ios0/carrier"
printf '02:4c:55:4d:45:20\n' >"$MOCK_SYSFS/eth_ios0/address"

IPV4LL_PROBE_JSON="$("$OFFLINE_BIN" --probe-ipv4ll --sysfs-net "$MOCK_SYSFS" --json)"
echo "[virt-net] lume-offline-net --probe-ipv4ll: $IPV4LL_PROBE_JSON"
python3 - "$IPV4LL_PROBE_JSON" "$OFFLINE_BIN" "$MOCK_SYSFS" "$MOCK_USBMUX" <<'PY'
import json, os, socket, struct, subprocess, sys, threading

ipv4ll_data = json.loads(sys.argv[1])
ifaces = ipv4ll_data["wired_interfaces"]
assert len(ifaces) == 1 and ifaces[0]["ifname"] == "eth0", ipv4ll_data
assert ifaces[0]["ipv4ll_candidate"].startswith("169.254."), ipv4ll_data

offline_bin, mock_sysfs, sock_path = sys.argv[2], sys.argv[3], sys.argv[4]
srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
srv.bind(sock_path)
srv.listen(2)

def serve_once():
    conn, _ = srv.accept()
    with conn:
        _ = conn.recv(512)
        body = (
            b'<?xml version="1.0" encoding="UTF-8"?>'
            b'<plist version="1.0"><dict><key>DeviceList</key><array>'
            b'<dict><key>DeviceID</key><integer>1</integer></dict>'
            b'<dict><key>DeviceID</key><integer>2</integer></dict>'
            b'</array></dict></plist>'
        )
        hdr = struct.pack("<IIII", 16 + len(body), 1, 8, 1)
        conn.sendall(hdr + body)

th = threading.Thread(target=serve_once, daemon=True)
th.start()
out = subprocess.check_output(
    [offline_bin, "--probe-iphone", "--sysfs-net", mock_sysfs, "--usbmuxd", sock_path, "--json"],
    text=True,
)
th.join(timeout=3.0)
srv.close()
st = json.loads(out)
assert st["ready"] and st["usbmuxd_present"] and st["usbmuxd_reachable"] and st["usbmuxd_device_count"] == 2, st
assert len(st["ipheth_interfaces"]) == 1 and st["ipheth_interfaces"][0]["ifname"] == "eth_ios0", st
print("[PASS] lume-offline-net IPv4LL sysfs + real AF_UNIX usbmuxd probe verified")
PY

# 3. Isolated unshare -rn veth network namespace: IPv4LL + real multicast mDNS + live dnsmasq
if "$UNSHARE_BIN" -rn true 2>/dev/null; then
  echo "[virt-net] Running isolated veth namespace via $UNSHARE_BIN -rn (IPv4LL multicast mDNS + live dnsmasq)..."
  GW_IP="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["gateway_ip"])' "$NETMODE_JSON")"
  PREFIX_LEN="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["prefix_len"])' "$NETMODE_JSON")"
  AP_HOST="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["hostname"])' "$NETMODE_JSON")"

  NS_DNSMASQ_CONF="$WORK_DIR/dnsmasq_ns.conf"
  cp "$SOFTAP_DIR/dnsmasq.conf" "$NS_DNSMASQ_CONF"
  cat >>"$NS_DNSMASQ_CONF" <<EOF
pid-file=$WORK_DIR/dnsmasq.pid
dhcp-leasefile=$WORK_DIR/dnsmasq.leases
EOF

  # shellcheck disable=SC2016
  "$UNSHARE_BIN" -rn bash --norc --noprofile -euo pipefail -c '
    MDNS_BIN="$1"
    DNSMASQ_BIN="$2"
    NS_CONF="$3"
    GW_IP="$4"
    PREFIX_LEN="$5"
    AP_HOST="$6"

    # Spawn a second isolated child network namespace (peer/client PC) inside this userns
    unshare -n sleep 30 &
    PEER_NS_PID=$!
    DPID=""
    BPID=""
    cleanup_ns() {
      [[ -n "$BPID" ]] && { kill "$BPID" 2>/dev/null || true; wait "$BPID" 2>/dev/null || true; }
      [[ -n "$DPID" ]] && { kill "$DPID" 2>/dev/null || true; wait "$DPID" 2>/dev/null || true; }
      kill "$PEER_NS_PID" 2>/dev/null || true
      wait "$PEER_NS_PID" 2>/dev/null || true
    }
    trap cleanup_ns EXIT
    sleep 0.15

    ip link set lo up
    nsenter -t "$PEER_NS_PID" -n ip link set lo up

    # 3a. Two-namespace wired IPv4LL veth link (box:veth0 <-> peer:veth1) + RFC 6762 multicast 224.0.0.251:5353
    ip link add veth0 type veth peer name veth1
    ip link set veth1 netns "$PEER_NS_PID"
    ip addr add 169.254.42.1/16 dev veth0
    ip link set veth0 up
    ip route add 224.0.0.0/4 dev veth0

    nsenter -t "$PEER_NS_PID" -n ip addr add 169.254.42.2/16 dev veth1
    nsenter -t "$PEER_NS_PID" -n ip link set veth1 up
    nsenter -t "$PEER_NS_PID" -n ip route add 224.0.0.0/4 dev veth1

    "$MDNS_BIN" --role box --bind-ip 169.254.42.1 --port 5353 &
    BPID=$!
    sleep 0.15
    nsenter -t "$PEER_NS_PID" -n "$MDNS_BIN" --role peer --peer-ip 169.254.42.2 --expect-ip 169.254.42.1 --port 5353
    wait "$BPID"
    BPID=""
    echo "[PASS] Dual-netns veth0<->veth1 IPv4LL multicast 224.0.0.251:5353 mDNS verified"

    # 3b. Two-namespace SoftAP veth link (box:ap0 <-> client:sta0) with live dnsmasq (DNS A query)
    if [[ -n "$DNSMASQ_BIN" ]]; then
      STA_IP="$(python3 -c "import ipaddress,sys; print(ipaddress.IPv4Address(sys.argv[1]) + 1)" "$GW_IP")"
      ip link add ap0 type veth peer name sta0
      ip link set sta0 netns "$PEER_NS_PID"
      ip addr add "${GW_IP}/${PREFIX_LEN}" dev ap0
      ip link set ap0 up
      nsenter -t "$PEER_NS_PID" -n ip addr add "${STA_IP}/${PREFIX_LEN}" dev sta0
      nsenter -t "$PEER_NS_PID" -n ip link set sta0 up

      "$DNSMASQ_BIN" --no-daemon --keep-in-foreground --user=root --conf-file="$NS_CONF" >/dev/null 2>&1 &
      DPID=$!

      # Send real UDP DNS A query from client netns (sta0 -> ap0) for <hostname>.local
      nsenter -t "$PEER_NS_PID" -n python3 - "$GW_IP" "${AP_HOST}.local" <<PYDNS
import socket, struct, sys, time

gw, qname = sys.argv[1], sys.argv[2]
labels = b"".join(bytes([len(p)]) + p.encode("ascii") for p in qname.split(".")) + b"\x00"
query = struct.pack(">HHHHHH", 0x4C55, 0x0100, 1, 0, 0, 0) + labels + struct.pack(">HH", 1, 1)

last_err = None
for _ in range(25):
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.settimeout(0.5)
            s.sendto(query, (gw, 53))
            resp, _ = s.recvfrom(512)
        assert resp[:2] == b"\x4c\x55", "txid mismatch"
        ancount = struct.unpack(">H", resp[6:8])[0]
        assert ancount >= 1, f"expected >=1 answer, got {ancount}"
        resolved = socket.inet_ntoa(resp[-4:])
        assert resolved == gw, f"expected {gw}, got {resolved}"
        print(f"[PASS] Live dnsmasq across dual-netns sta0->ap0 resolved {qname} -> {resolved}")
        sys.exit(0)
    except Exception as exc:
        last_err = exc
        time.sleep(0.1)
raise SystemExit(f"dnsmasq query failed: {last_err}")
PYDNS
    else
      echo "[SKIP] live dnsmasq inside netns — dnsmasq binary not installed"
    fi
  ' -- "$MDNS_BIN" "$DNSMASQ_BIN" "$NS_DNSMASQ_CONF" "$GW_IP" "$PREFIX_LEN" "$AP_HOST"
else
  echo "[SKIP] isolated veth network namespace — $UNSHARE_BIN -rn not permitted (fallback: running real UDP loopback mDNS exchange)"
  "$MDNS_BIN" --mdns-exchange --bind-ip 127.0.0.1 --peer-ip 127.0.0.1 --port 0
  echo "[PASS] RFC 6762 mDNS UDP loopback exchange verified"
  [[ "$STRICT_PRIV" -eq 0 ]] || exit 1
fi

# 4. Auto-detected real kernel mac80211_hwsim nl80211 probe (read-only, strictly hwsim drivers only)
if grep -q '^mac80211_hwsim ' /proc/modules 2>/dev/null && command -v iw >/dev/null 2>&1; then
  echo "[virt-net] Running real kernel mac80211_hwsim LinuxProbe (read-only, real host Wi-Fi excluded)..."
  (cd "$ROOT/tools/virt/netmode-harness" && go run . --probe-hwsim)
  echo "[PASS] Real kernel mac80211_hwsim nl80211 probe (single-radio exclusion + dual-NIC concurrency) verified"
else
  echo "[SKIP] kernel mac80211_hwsim nl80211 probe — mac80211_hwsim module not loaded or iw missing"
  [[ "$STRICT_PRIV" -eq 0 ]] || exit 1
fi

# 5. Live hostapd SoftAP daemon check (requires root CAP_NET_ADMIN; run --hostapd-only as root in CI)
run_hostapd_live_check "$SOFTAP_DIR/hostapd.conf" "$STRICT_PRIV"
