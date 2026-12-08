#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Phase 2 Android emulator exit gate for box/scrcpy:
#   Boot headless phone emulator (and optional box emulator, max 2 total) with
#   -no-window -gpu swiftshader_indirect -> verify scrcpy-server SHA-256 ->
#   lock phone main display -> run lume-scrcpy (--new-display --start-app --uhid
#   --screen-off) -> verify virtual display + launched app + Display 0 locked/off
#   + valid LAU1 H.264 stream (+ optional decoded non-black/non-green frame) ->
#   send Contract 3 input.release_all + source.evict -> clean teardown.

set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "${SCRIPT_DIR}/../.." && pwd)"
PIN_FILE="${REPO_ROOT}/box/scrcpy/SCRCPY_SERVER_PIN.txt"

SDK_DIR="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-}}"
AVD_HOME="${ANDROID_AVD_HOME:-}"
PHONE_AVD="lume-phone-api32"
BOX_AVD=""
SYSTEM_IMAGE="system-images;android-32;google_apis;x86_64"
DEVICE_PROFILE="pixel_4"
PHONE_SERIAL=""
BOX_SERIAL=""
PHONE_PORT="5562"
BOX_PORT="5560"
BOX_APK=""
SCRCPY_BIN=""
SCRCPY_SERVER=""
START_APP="com.android.settings"
NEW_DISPLAY="1280x720/240"
TILE_ID="1"
LAU1_PORT="15005"
FORWARD_PORT="27195"
MEMORY_MB="2048"
CORES="4"
BOOT_TIMEOUT="240"
STREAM_TIMEOUT="30"
MIN_FRAMES="5"
LOCK_MODE="sleep"
MAX_EMULATORS="2"
MAX_SESSION_ATTEMPTS="6"
CREATE_AVD="0"
DRY_RUN="0"
SELF_TEST="0"

usage() {
  cat <<'EOF'
Usage: emu_scrcpy_gate.sh --scrcpy-bin <path> --scrcpy-server <path> [options]
       emu_scrcpy_gate.sh --self-test

Options:
  --sdk <dir>              Android SDK root (default: $ANDROID_HOME or $ANDROID_SDK_ROOT)
  --avd-home <dir>         AVD storage directory (default: $ANDROID_AVD_HOME)
  --phone-avd <name>       Phone AVD name to boot (default: lume-phone-api32)
  --phone-serial <id>      Reuse an already-booted phone ADB serial instead of booting --phone-avd
  --box-avd <name>         Optional second (box) AVD to boot concurrently (total <= --max-emulators)
  --box-serial <id>        Reuse an already-booted box ADB serial
  --box-apk <path>         Optional box APK to deploy and verify alive on the box emulator
  --system-image <pkg>     System image for --create-avd (default: system-images;android-32;google_apis;x86_64)
  --phone-port <even>      Phone emulator console port 5554..5584 (default: 5562)
  --box-port <even>        Box emulator console port 5554..5584 (default: 5560)
  --scrcpy-bin <path>      Path to built box/scrcpy lume-scrcpy binary
  --scrcpy-server <path>   Path to pinned scrcpy-server JAR (SHA-256 verified against SCRCPY_SERVER_PIN.txt)
  --start-app <pkg>        Android app package to launch on virtual display (default: com.android.settings)
  --new-display <spec>     Virtual display spec WxH/DPI (default: 1280x720/240)
  --tile-id <n>            Contract 3 tile_id (default: 1)
  --lau1-port <port>       Local TCP port for LAU1 frame verifier (default: 15005)
  --forward-port <port>    ADB forward port for scrcpy tunnel (default: 27195)
  --lock-mode <mode>       How to lock Display 0: sleep | pin (default: sleep)
  --memory-mb <mb>         Per-emulator RAM in MiB (default: 2048)
  --cores <n>              Per-emulator vCPU count 1..8 (default: 4)
  --boot-timeout <sec>     Max boot wait seconds (default: 240)
  --stream-timeout <sec>   Seconds to wait for LAU1 frames + live checks (default: 30)
  --min-frames <n>         Minimum LAU1 video frames required (default: 5)
  --max-emulators <n>      Refuse to exceed N running emulators total (default: 2)
  --max-session-attempts <n>
                           Bounded virtual-display session retries on Android 12 ColorFade
                           black-overlay race (1..10, default: 6)
  --create-avd             Create missing AVD(s) with swiftshader_indirect config
  --dry-run                Validate inputs and print planned gate steps without launching QEMU
  --self-test              Run offline self-tests for LAU1/display/lockscreen/PNG parsers
  --help                   Show this help text and exit
EOF
}

die() {
  printf '[emu_scrcpy_gate] ERROR: %s\n' "$*" >&2
  exit 1
}

is_uint() {
  [[ "$1" =~ ^[0-9]+$ ]]
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --sdk) [[ $# -ge 2 ]] || die "--sdk requires a value"; SDK_DIR="$2"; shift 2 ;;
    --avd-home) [[ $# -ge 2 ]] || die "--avd-home requires a value"; AVD_HOME="$2"; shift 2 ;;
    --phone-avd) [[ $# -ge 2 ]] || die "--phone-avd requires a value"; PHONE_AVD="$2"; shift 2 ;;
    --phone-serial) [[ $# -ge 2 ]] || die "--phone-serial requires a value"; PHONE_SERIAL="$2"; shift 2 ;;
    --box-avd) [[ $# -ge 2 ]] || die "--box-avd requires a value"; BOX_AVD="$2"; shift 2 ;;
    --box-serial) [[ $# -ge 2 ]] || die "--box-serial requires a value"; BOX_SERIAL="$2"; shift 2 ;;
    --box-apk) [[ $# -ge 2 ]] || die "--box-apk requires a value"; BOX_APK="$2"; shift 2 ;;
    --system-image) [[ $# -ge 2 ]] || die "--system-image requires a value"; SYSTEM_IMAGE="$2"; shift 2 ;;
    --phone-port) [[ $# -ge 2 ]] || die "--phone-port requires a value"; PHONE_PORT="$2"; shift 2 ;;
    --box-port) [[ $# -ge 2 ]] || die "--box-port requires a value"; BOX_PORT="$2"; shift 2 ;;
    --scrcpy-bin) [[ $# -ge 2 ]] || die "--scrcpy-bin requires a value"; SCRCPY_BIN="$2"; shift 2 ;;
    --scrcpy-server) [[ $# -ge 2 ]] || die "--scrcpy-server requires a value"; SCRCPY_SERVER="$2"; shift 2 ;;
    --start-app) [[ $# -ge 2 ]] || die "--start-app requires a value"; START_APP="$2"; shift 2 ;;
    --new-display) [[ $# -ge 2 ]] || die "--new-display requires a value"; NEW_DISPLAY="$2"; shift 2 ;;
    --tile-id) [[ $# -ge 2 ]] || die "--tile-id requires a value"; TILE_ID="$2"; shift 2 ;;
    --lau1-port) [[ $# -ge 2 ]] || die "--lau1-port requires a value"; LAU1_PORT="$2"; shift 2 ;;
    --forward-port) [[ $# -ge 2 ]] || die "--forward-port requires a value"; FORWARD_PORT="$2"; shift 2 ;;
    --lock-mode) [[ $# -ge 2 ]] || die "--lock-mode requires a value"; LOCK_MODE="$2"; shift 2 ;;
    --memory-mb) [[ $# -ge 2 ]] || die "--memory-mb requires a value"; MEMORY_MB="$2"; shift 2 ;;
    --cores) [[ $# -ge 2 ]] || die "--cores requires a value"; CORES="$2"; shift 2 ;;
    --boot-timeout) [[ $# -ge 2 ]] || die "--boot-timeout requires a value"; BOOT_TIMEOUT="$2"; shift 2 ;;
    --stream-timeout) [[ $# -ge 2 ]] || die "--stream-timeout requires a value"; STREAM_TIMEOUT="$2"; shift 2 ;;
    --min-frames) [[ $# -ge 2 ]] || die "--min-frames requires a value"; MIN_FRAMES="$2"; shift 2 ;;
    --max-emulators) [[ $# -ge 2 ]] || die "--max-emulators requires a value"; MAX_EMULATORS="$2"; shift 2 ;;
    --max-session-attempts) [[ $# -ge 2 ]] || die "--max-session-attempts requires a value"; MAX_SESSION_ATTEMPTS="$2"; shift 2 ;;
    --create-avd) CREATE_AVD="1"; shift ;;
    --dry-run) DRY_RUN="1"; shift ;;
    --self-test) SELF_TEST="1"; shift ;;
    --help|-h) usage; exit 0 ;;
    *) die "unknown option: $1 (use --help)" ;;
  esac
done

run_gate_python_helper() {
  python3 - "$@" <<'PY'
import json
import re
import socket
import struct
import sys
import time
import zlib
from pathlib import Path

PNG_SIG = b"\x89PNG\r\n\x1a\n"
LAU1_HDR_FMT = "!4sBBBBIIQQIHHHH"
LAU1_HDR_SIZE = 44


def parse_lau1_header(raw: bytes) -> dict:
    if len(raw) != LAU1_HDR_SIZE:
        raise ValueError(f"bad LAU1 header size: {len(raw)}")
    magic, ver, ptype, codec, flags, tile_id, stream_id, seq, ts_us, au_len, fi, fc, fs, rsv = struct.unpack(
        LAU1_HDR_FMT, raw
    )
    if magic != b"LAU1":
        raise ValueError(f"bad LAU1 magic: {magic!r}")
    if ver != 1 or ptype != 1:
        raise ValueError(f"unexpected LAU1 version={ver} type={ptype}")
    if codec not in (1, 2):
        raise ValueError(f"unexpected LAU1 codec={codec}")
    if au_len == 0 or au_len > 1024 * 1024:
        raise ValueError(f"invalid LAU1 au_len={au_len}")
    return {
        "version": ver,
        "type": ptype,
        "codec": codec,
        "flags": flags,
        "irap": bool(flags & 1),
        "tile_id": tile_id,
        "stream_id": stream_id,
        "seq": seq,
        "ts_us": ts_us,
        "au_len": au_len,
        "frag_index": fi,
        "frag_count": fc,
        "frag_size": fs,
        "reserved": rsv,
    }


def find_virtual_display_id(display_txt: str):
    virt_ids = []
    for m in re.finditer(
        r"DisplayViewport\{[^}]*type=VIRTUAL[^}]*isActive=true[^}]*displayId=([1-9][0-9]*)[^}]*uniqueId='[^']*scrcpy[^']*'",
        display_txt,
    ):
        virt_ids.append(int(m.group(1)))
    if not virt_ids:
        for m in re.finditer(r'DisplayInfo\{"scrcpy",\s*displayId\s+([1-9][0-9]*)', display_txt):
            virt_ids.append(int(m.group(1)))
    return virt_ids[0] if virt_ids else None


def check_vd_colorfade(display_txt: str, vd_id: int) -> dict:
    """Detect Android 12 DisplayPowerController[vd_id] ColorFade black curtain race.

    On API 32, scrcpy-server creates virtual displays without VIRTUAL_DISPLAY_FLAG_OWN_DISPLAY_GROUP
    (gated on SDK_INT >= 33), so DisplayPowerController[vd_id] inherits DisplayGroup 0's policy=OFF
    while Display 0 is asleep. When ColorFade.prepare() wins the screenshot race against SurfaceFlinger
    setup, Android attaches an opaque black ColorFade BLAST layer (z=1073741825, mColorFadePrepared=true,
    mColorFadeLevel=0.0) over the virtual display for its entire lifetime.
    """
    blocks = re.split(r"(?m)^[ \t]*Display Power Controller:\s*$", display_txt)[1:]
    for blk in blocks:
        # In Android 12 dumpsys display, subsections like "Display Power State:" and
        # "Color Fade State:" can appear at column 0 inside a Display Power Controller block.
        # Bound the last DPC block only at unrelated top-level DisplayManagerService sections.
        m_end = re.search(
            r"(?m)^(?:Display Devices:|Logical Displays:|Display Groups:|Display Mode Director:|PersistentDataStore:|DisplayManagerService)",
            blk,
        )
        sec = blk[: m_end.start()] if m_end else blk
        m_id = re.search(r"\bmDisplayId=(\d+)\b", sec)
        if not m_id or int(m_id.group(1)) != vd_id:
            continue
        m_prep = re.search(r"\bmColorFadePrepared=(true|false)\b", sec)
        m_lvl = re.search(r"\bmColorFadeLevel=([0-9]+(?:\.[0-9]+)?)\b", sec)
        m_st = re.search(r"\bmScreenState=([A-Z_]+)\b", sec)
        m_pol = re.search(r"\bmPowerRequest=[^\n]*\bpolicy=([A-Z_]+)\b", sec)
        prepared = (m_prep.group(1) == "true") if m_prep else False
        level = float(m_lvl.group(1)) if m_lvl else None
        screen_state = m_st.group(1) if m_st else ""
        policy = m_pol.group(1) if m_pol else ""
        obscured = prepared and (
            screen_state == "OFF"
            or policy == "OFF"
            or (level is not None and level <= 0.01)
        )
        return {
            "dpc_found": True,
            "colorfade_prepared": prepared,
            "colorfade_level": level,
            "screen_state": screen_state,
            "policy": policy,
            "colorfade_obscured": obscured,
        }
    return {
        "dpc_found": False,
        "colorfade_prepared": False,
        "colorfade_level": None,
        "screen_state": "",
        "policy": "",
        "colorfade_obscured": False,
    }


def check_vd_window(display_txt: str, windows_txt: str, target_pkg: str) -> dict:
    vd_id = find_virtual_display_id(display_txt)
    if vd_id is None:
        return {
            "virtual_display_id": None,
            "app_window_found": False,
            "app_window_drawn": False,
            "window_header": "",
            "vd_colorfade_prepared": False,
            "vd_colorfade_level": None,
            "vd_colorfade_obscured": False,
        }
    cf = check_vd_colorfade(display_txt, vd_id)
    blocks = re.split(r"(?m)^\s*Window #\d+\s+", windows_txt)[1:]
    vd_pat = re.compile(rf"\bmDisplayId={vd_id}\b")
    pkg_pat = re.compile(rf"\bpackage={re.escape(target_pkg)}\b")
    found = False
    drawn = False
    chosen_hdr = ""
    for blk in blocks:
        hdr = blk.splitlines()[0].strip() if blk.splitlines() else ""
        if "Splash Screen" in hdr or "FallbackHome" in hdr:
            continue
        if not vd_pat.search(blk):
            continue
        if not (pkg_pat.search(blk) or f"{target_pkg}/" in hdr):
            continue
        found = True
        chosen_hdr = hdr
        has_drawn = bool(re.search(r"\bmDrawState=HAS_DRAWN\b", blk))
        not_hidden = bool(re.search(r"\bmLastHidden=false\b", blk))
        has_surface = bool(re.search(r"\bmHasSurface=true\b", blk))
        if has_drawn and not_hidden and has_surface:
            drawn = True
            break
    return {
        "virtual_display_id": vd_id,
        "app_window_found": found,
        "app_window_drawn": drawn,
        "window_header": chosen_hdr,
        "vd_colorfade_prepared": cf["colorfade_prepared"],
        "vd_colorfade_level": cf["colorfade_level"],
        "vd_colorfade_obscured": cf["colorfade_obscured"],
    }


def build_ffmpeg_select_expr(total_frames: int, max_samples: int = 60, tail_frames: int = 8) -> str:
    n = max(1, int(total_frames))
    stride = max(1, (n + max_samples - 1) // max_samples)
    tail_start = max(0, n - max(1, int(tail_frames)))
    return f"select='eq(n,0)+gte(n,{tail_start})+not(mod(n,{stride}))'"


def analyze_dumps(
    display_txt: str,
    activities_txt: str,
    policy_txt: str,
    power_txt: str,
    target_pkg: str,
    lock_mode: str = "sleep",
) -> dict:
    # 1. Confirm a scrcpy virtual display with displayId > 0 is active
    virtual_display_id = find_virtual_display_id(display_txt)

    # 2. Confirm Display 0 main screen is OFF / asleep / keyguard-locked.
    # Match single-line DisplayInfo across nested braces (modes [...], HdrCapabilities{...})
    # and handle both Android 12 (`displayId 0",`) and Android 13+ (`displayId 0,`) formatting.
    d0_viewport_inactive = bool(
        re.search(r"DisplayViewport\{[^}]*type=INTERNAL[^}]*isActive=false[^}]*displayId=0\b", display_txt)
    )
    d0_state_off = bool(
        re.search(r'DisplayInfo\{"Built-in Screen",\s*displayId\s+0"?\b[^\n]*\bstate\s+OFF\b', display_txt)
    )
    screen_off_policy = bool(re.search(r"\bscreenState=SCREEN_STATE_OFF\b", policy_txt))
    wake_asleep = bool(re.search(r"\bmWakefulness=Asleep\b", power_txt))
    keyguard_showing = bool(
        re.search(r"\b(?:showing=true|isKeyguardShowing=true|mShowingLockscreen=true)\b", policy_txt + "\n" + activities_txt)
    )
    if lock_mode == "pin":
        main_display_locked_or_off = keyguard_showing and (
            screen_off_policy or wake_asleep or d0_state_off or d0_viewport_inactive
        )
    else:
        main_display_locked_or_off = (
            screen_off_policy or wake_asleep or d0_state_off or d0_viewport_inactive or keyguard_showing
        )

    # 3. Check whether target_pkg (excluding Android Direct-Boot black FallbackHome placeholder)
    #    is present on the virtual display section of dumpsys activity activities
    app_on_virtual_display = False
    if virtual_display_id is not None:
        sec_re = re.compile(
            rf"Display #{virtual_display_id}\b(.*?)(?=\nDisplay #[0-9]+\b|\Z)",
            re.DOTALL,
        )
        m = sec_re.search(activities_txt)
        if m:
            sec_filtered = re.sub(r"[^\s]*FallbackHome[^\s]*", "", m.group(1))
            if target_pkg in sec_filtered:
                app_on_virtual_display = True

    return {
        "lock_mode": lock_mode,
        "virtual_display_id": virtual_display_id,
        "virtual_display_active": virtual_display_id is not None,
        "main_display_locked_or_off": main_display_locked_or_off,
        "main_display_signals": {
            "d0_viewport_inactive": d0_viewport_inactive,
            "d0_state_off": d0_state_off,
            "screen_off_policy": screen_off_policy,
            "wake_asleep": wake_asleep,
            "keyguard_showing": keyguard_showing,
        },
        "app_on_virtual_display": app_on_virtual_display,
        "ok": (virtual_display_id is not None) and main_display_locked_or_off and app_on_virtual_display,
    }


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    return a if pa <= pb and pa <= pc else (b if pb <= pc else c)


def classify_png_file(path: Path) -> dict:
    data = path.read_bytes()
    if len(data) < 8 or data[:8] != PNG_SIG:
        raise ValueError("not a PNG")
    pos = 8
    w = h = ct = 0
    idat = []
    while pos + 8 <= len(data):
        ln, tp = struct.unpack(">I4s", data[pos : pos + 8])
        pos += 8
        if pos + ln + 4 > len(data):
            raise ValueError("truncated PNG chunk")
        ch = data[pos : pos + ln]
        pos += ln + 4
        if tp == b"IHDR":
            w, h, bd, ct, comp, filt, inter = struct.unpack(">IIBBBBB", ch)
            if bd != 8 or comp != 0 or filt != 0 or inter != 0 or ct not in (2, 6):
                raise ValueError("unsupported PNG format")
        elif tp == b"IDAT":
            idat.append(ch)
        elif tp == b"IEND":
            break
    bpp = 3 if ct == 2 else 4
    stride = w * bpp
    raw = zlib.decompress(b"".join(idat))
    prev = bytearray(stride)
    pixels = []
    sy = max(1, h // 140)
    sx = max(1, w // 140)
    idx = 0
    for y in range(h):
        ft = raw[idx]
        idx += 1
        row = bytearray(raw[idx : idx + stride])
        idx += stride
        if ft == 1:
            for i in range(bpp, stride):
                row[i] = (row[i] + row[i - bpp]) & 0xFF
        elif ft == 2:
            for i in range(stride):
                row[i] = (row[i] + prev[i]) & 0xFF
        elif ft == 3:
            for i in range(stride):
                left = row[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + ((left + prev[i]) >> 1)) & 0xFF
        elif ft == 4:
            for i in range(stride):
                left = row[i - bpp] if i >= bpp else 0
                up = prev[i]
                ul = prev[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + _paeth(left, up, ul)) & 0xFF
        prev = row
        if y % sy == 0:
            for x in range(0, w, sx):
                o = x * bpp
                pixels.append((row[o], row[o + 1], row[o + 2]))
    n = len(pixels)
    mr = sum(p[0] for p in pixels) / n
    mg = sum(p[1] for p in pixels) / n
    mb = sum(p[2] for p in pixels) / n
    luma = 0.299 * mr + 0.587 * mg + 0.114 * mb
    blk = sum(1 for r, g, b in pixels if r <= 12 and g <= 12 and b <= 12) / n
    grn = sum(1 for r, g, b in pixels if g >= 80 and g > r + 40 and g > b + 40) / n
    if blk >= 0.98 or luma < 8.0:
        verdict, ok = "all_black", False
    elif grn >= 0.85:
        verdict, ok = "pure_green", False
    else:
        verdict, ok = "valid_frame", True
    return {
        "ok": ok,
        "verdict": verdict,
        "width": w,
        "height": h,
        "mean_rgb": [round(mr, 2), round(mg, 2), round(mb, 2)],
        "mean_luma": round(luma, 2),
        "black_ratio": round(blk, 4),
        "green_ratio": round(grn, 4),
    }


def classify_png_dir(dir_path: Path):
    pngs = sorted(p for p in dir_path.glob("*.png") if p.is_file() and p.stat().st_size > 0)
    if not pngs:
        return {"ok": False, "verdict": "no_decoded_frames", "decoded_frames": 0, "valid_frames": 0}
    valid_frames = 0
    best = None
    best_name = ""
    fallback = None
    fallback_name = ""
    for p in pngs:
        res = classify_png_file(p)
        if res["ok"]:
            valid_frames += 1
            if best is None or res["mean_luma"] > best["mean_luma"]:
                best = res
                best_name = p.name
        elif fallback is None or res["mean_luma"] > fallback["mean_luma"]:
            fallback = res
            fallback_name = p.name
    chosen = dict(best if best is not None else fallback)
    chosen["decoded_frames"] = len(pngs)
    chosen["valid_frames"] = valid_frames
    chosen["selected_frame"] = best_name if best is not None else fallback_name
    chosen["ok"] = valid_frames > 0
    return chosen


def _make_test_png(w: int, h: int, rgb):
    raw = bytearray()
    r, g, b = rgb
    for _ in range(h):
        raw.append(0)
        for _ in range(w):
            raw.extend((r, g, b))

    def _chunk(ctype: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(ctype + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + ctype + data + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + _chunk(b"IHDR", ihdr) + _chunk(b"IDAT", zlib.compress(bytes(raw))) + _chunk(b"IEND", b"")


def recv_exact(sock: socket.socket, n: int):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            return None
        buf.extend(chunk)
    return bytes(buf)


mode = sys.argv[1]
if mode == "self-test":
    # 1. Valid & invalid LAU1 header parsing
    hdr_bytes = struct.pack(LAU1_HDR_FMT, b"LAU1", 1, 1, 1, 1, 1, 0x12345678, 1, 100000, 512, 0, 1, 0, 0)
    parsed = parse_lau1_header(hdr_bytes)
    assert parsed["irap"] and parsed["tile_id"] == 1 and parsed["au_len"] == 512
    bad_rejected = False
    try:
        parse_lau1_header(b"BAD!" + hdr_bytes[4:])
    except ValueError:
        bad_rejected = True
    assert bad_rejected

    # 2. Virtual display + locked main display parser (test both Android 13+ clean DisplayInfo and Android 12 nested-brace quote quirk)
    disp_ok = (
        "mViewports=[DisplayViewport{type=INTERNAL, valid=true, isActive=false, displayId=0}, "
        "DisplayViewport{type=VIRTUAL, valid=true, isActive=true, displayId=2, uniqueId='virtual:com.android.shell,2000,scrcpy,0'}]\n"
        'mBaseDisplayInfo=DisplayInfo{"Built-in Screen", displayId 0, modes [{id=1, width=720, height=1280}], hdrCapabilities HdrCapabilities{}, state OFF, type INTERNAL}\n'
    )
    disp_api32 = (
        "mViewports=[DisplayViewport{type=INTERNAL, valid=true, isActive=false, displayId=0}, "
        "DisplayViewport{type=VIRTUAL, valid=true, isActive=true, displayId=2, uniqueId='virtual:com.android.shell,2000,scrcpy,0'}]\n"
        'mBaseDisplayInfo=DisplayInfo{"Built-in Screen", displayId 0", modes [{id=1, width=720, height=1280}], state OFF, type INTERNAL}\n'
    )
    act_ok = (
        "Display #0 (activities from top to bottom):\n"
        "Display #2 (activities from top to bottom):\n"
        "  ResumedActivity: ActivityRecord{abc u0 com.android.settings/.Settings t7}\n"
    )
    pol_ok = "showing=true\nscreenState=SCREEN_STATE_OFF\n"
    pwr_ok = "mWakefulness=Asleep\n"
    dres = analyze_dumps(disp_ok, act_ok, pol_ok, pwr_ok, "com.android.settings", lock_mode="pin")
    assert dres["ok"] and dres["virtual_display_id"] == 2 and dres["app_on_virtual_display"]
    assert dres["main_display_locked_or_off"] and dres["main_display_signals"]["d0_state_off"]
    dres_api32 = analyze_dumps(disp_api32, act_ok, pol_ok, pwr_ok, "com.android.settings", lock_mode="sleep")
    assert dres_api32["ok"] and dres_api32["main_display_signals"]["d0_state_off"]

    # Negative control 1: no virtual display + screen awake/unlocked must fail
    dres_bad = analyze_dumps(
        "mViewports=[DisplayViewport{type=INTERNAL, valid=true, isActive=true, displayId=0}]\n",
        "Display #0:\n",
        "showing=false\nscreenState=SCREEN_STATE_ON\n",
        "mWakefulness=Awake\n",
        "com.android.settings",
        lock_mode="sleep",
    )
    assert not dres_bad["ok"] and not dres_bad["virtual_display_active"] and not dres_bad["main_display_locked_or_off"]

    # Negative control 2: virtual display active + screen off, but target app NOT on virtual display
    dres_no_app = analyze_dumps(
        disp_ok,
        "Display #0:\nDisplay #2:\n  ResumedActivity: ActivityRecord{abc u0 com.example.other/.Main t7}\n",
        pol_ok,
        pwr_ok,
        "com.android.settings",
        lock_mode="sleep",
    )
    assert not dres_no_app["ok"] and not dres_no_app["app_on_virtual_display"]

    # Negative control 3: lock_mode="pin" with screen off/asleep but keyguard_showing=false must fail
    dres_pin_no_kg = analyze_dumps(
        disp_ok,
        act_ok,
        "showing=false\nscreenState=SCREEN_STATE_OFF\n",
        pwr_ok,
        "com.android.settings",
        lock_mode="pin",
    )
    assert not dres_pin_no_kg["ok"] and not dres_pin_no_kg["main_display_locked_or_off"]

    # Negative control 4: Direct-Boot black FallbackHome placeholder must not satisfy target_pkg
    dres_fallback_home = analyze_dumps(
        disp_ok,
        "Display #0:\nDisplay #2:\n  ResumedActivity: ActivityRecord{abc u0 com.android.settings/.FallbackHome t7}\n",
        pol_ok,
        pwr_ok,
        "com.android.settings",
        lock_mode="sleep",
    )
    assert not dres_fallback_home["ok"] and not dres_fallback_home["app_on_virtual_display"]

    # 3. Virtual-display window draw-state checker (distinguishes Splash Screen / DRAW_PENDING vs HAS_DRAWN)
    win_pending = (
        "  Window #12 Window{4567e0 u0 Splash Screen com.android.settings}:\n"
        "    mDisplayId=2 package=com.android.settings mHasSurface=true\n"
        "      mDrawState=HAS_DRAWN mLastHidden=false\n"
        "  Window #13 Window{b44b275 u0 com.android.settings/com.android.settings.Settings}:\n"
        "    mDisplayId=2 package=com.android.settings mHasSurface=true\n"
        "      mDrawState=DRAW_PENDING mLastHidden=true\n"
    )
    win_drawn = (
        "  Window #12 Window{b44b275 u0 com.android.settings/com.android.settings.Settings}:\n"
        "    mDisplayId=2 package=com.android.settings mHasSurface=true\n"
        "      mDrawState=HAS_DRAWN mLastHidden=false\n"
    )
    vdw_pending = check_vd_window(disp_ok, win_pending, "com.android.settings")
    vdw_drawn = check_vd_window(disp_ok, win_drawn, "com.android.settings")
    assert vdw_pending["virtual_display_id"] == 2 and vdw_pending["app_window_found"] and not vdw_pending["app_window_drawn"]
    assert vdw_drawn["virtual_display_id"] == 2 and vdw_drawn["app_window_found"] and vdw_drawn["app_window_drawn"]
    assert not vdw_drawn["vd_colorfade_obscured"]

    # 3b. Android 12 DisplayPowerController ColorFade overlay detector must distinguish Display 0
    #     (always ColorFade-prepared while asleep) from Virtual Display 2 (clean vs obscured).
    dpc_d0_black_vd2_clean = (
        disp_ok
        + "Display Power Controllers: size=2\n"
        + "Display Power Controller:\n"
        + "  mDisplayId=0\n"
        + "  mPowerRequest=policy=OFF\n"
        + "Display Power State:\n"
        + "  mScreenState=OFF\n"
        + "  mColorFadePrepared=true\n"
        + "  mColorFadeLevel=0.0\n"
        + "Display Power Controller:\n"
        + "  mDisplayId=2\n"
        + "  mPowerRequest=policy=OFF\n"
        + "Display Power State:\n"
        + "  mScreenState=OFF\n"
        + "  mColorFadePrepared=false\n"
        + "  mColorFadeLevel=0.0\n"
        + "Logical Displays: size=2\n"
    )
    dpc_d0_black_vd2_obscured = dpc_d0_black_vd2_clean.replace(
        "mColorFadePrepared=false", "mColorFadePrepared=true"
    )
    vdw_cf_clean = check_vd_window(dpc_d0_black_vd2_clean, win_drawn, "com.android.settings")
    vdw_cf_obscured = check_vd_window(dpc_d0_black_vd2_obscured, win_drawn, "com.android.settings")
    assert not vdw_cf_clean["vd_colorfade_obscured"] and not vdw_cf_clean["vd_colorfade_prepared"]
    assert vdw_cf_obscured["vd_colorfade_obscured"] and vdw_cf_obscured["vd_colorfade_prepared"]
    assert vdw_cf_obscured["vd_colorfade_level"] == 0.0

    # 4. Whole-stream ffmpeg select expression covers late-rendered tail frames beyond frame 120
    sel_expr = build_ffmpeg_select_expr(200)
    assert "gte(n,192)" in sel_expr and "not(mod(n,4))" in sel_expr

    # 5. Multi-frame PNG directory classifier: trailing black teardown frame must not mask valid UI frames,
    #    while all-black + pure-green streams must still fail.
    import tempfile
    with tempfile.TemporaryDirectory() as td:
        d_ok = Path(td) / "ok_frames"
        d_ok.mkdir()
        (d_ok / "frame_0001.png").write_bytes(_make_test_png(16, 16, (140, 140, 150)))
        (d_ok / "frame_0002.png").write_bytes(_make_test_png(16, 16, (0, 0, 0)))
        dir_ok = classify_png_dir(d_ok)
        assert dir_ok["ok"] and dir_ok["decoded_frames"] == 2 and dir_ok["valid_frames"] == 1
        assert dir_ok["selected_frame"] == "frame_0001.png"

        d_bad = Path(td) / "bad_frames"
        d_bad.mkdir()
        (d_bad / "frame_0001.png").write_bytes(_make_test_png(16, 16, (0, 0, 0)))
        (d_bad / "frame_0002.png").write_bytes(_make_test_png(16, 16, (0, 180, 0)))
        dir_bad = classify_png_dir(d_bad)
        assert (not dir_bad["ok"]) and dir_bad["decoded_frames"] == 2 and dir_bad["valid_frames"] == 0

    print(json.dumps({
        "self_test": "PASS",
        "bad_lau1_rejected": bad_rejected,
        "positive_dump_check": dres,
        "pin_without_keyguard_rejected": not dres_pin_no_kg["ok"],
        "fallback_home_rejected": not dres_fallback_home["ok"],
        "vd_window_pending_not_drawn": vdw_pending["app_window_found"] and not vdw_pending["app_window_drawn"],
        "vd_window_has_drawn": vdw_drawn["app_window_drawn"],
        "vd_colorfade_clean_not_obscured": not vdw_cf_clean["vd_colorfade_obscured"],
        "vd_colorfade_obscured_detected": vdw_cf_obscured["vd_colorfade_obscured"],
        "ffmpeg_tail_select_expr": sel_expr,
        "negative_dump_rejected": (not dres_bad["ok"]) and (not dres_no_app["ok"]) and (not dres_pin_no_kg["ok"]),
        "trailing_black_tolerated": dir_ok["ok"] and dir_ok["valid_frames"] == 1,
        "all_bad_frames_rejected": not dir_bad["ok"],
    }, sort_keys=True))
    sys.exit(0)

elif mode == "lau1-server":
    port = int(sys.argv[2])
    expected_tile = int(sys.argv[3])
    out_h264 = Path(sys.argv[4])
    out_meta = Path(sys.argv[5])
    ready_file = Path(sys.argv[6])
    stop_file = Path(sys.argv[7])
    timeout_sec = float(sys.argv[8])

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", port))
    srv.listen(1)
    ready_file.write_text("ready\n", encoding="utf-8")
    srv.settimeout(timeout_sec)

    frames = 0
    iraps = 0
    total_bytes = 0
    codecs = set()
    tiles = set()
    last_seq = 0
    error = ""
    try:
        conn, _ = srv.accept()
        conn.settimeout(1.0)
        with out_h264.open("wb") as fh:
            deadline = time.monotonic() + timeout_sec
            while time.monotonic() < deadline and not stop_file.exists():
                try:
                    raw_hdr = recv_exact(conn, LAU1_HDR_SIZE)
                except socket.timeout:
                    continue
                if raw_hdr is None:
                    break
                hdr = parse_lau1_header(raw_hdr)
                if hdr["tile_id"] != expected_tile:
                    raise ValueError(f"unexpected tile_id={hdr['tile_id']} != {expected_tile}")
                if hdr["seq"] <= last_seq:
                    raise ValueError(f"non-monotonic LAU1 seq={hdr['seq']} <= {last_seq}")
                payload = recv_exact(conn, hdr["au_len"])
                if payload is None:
                    break
                fh.write(payload)
                fh.flush()
                frames += 1
                if hdr["irap"]:
                    iraps += 1
                total_bytes += hdr["au_len"]
                codecs.add(hdr["codec"])
                tiles.add(hdr["tile_id"])
                last_seq = hdr["seq"]
        conn.close()
    except Exception as exc:
        error = str(exc)
    finally:
        srv.close()

    out_meta.write_text(
        json.dumps({
            "frames": frames,
            "iraps": iraps,
            "total_bytes": total_bytes,
            "codecs": sorted(codecs),
            "tiles": sorted(tiles),
            "last_seq": last_seq,
            "error": error,
        }, sort_keys=True) + "\n",
        encoding="utf-8",
    )
    sys.exit(0 if not error else 1)

elif mode == "analyze-dumps":
    disp = Path(sys.argv[2]).read_text(encoding="utf-8", errors="replace")
    acts = Path(sys.argv[3]).read_text(encoding="utf-8", errors="replace")
    pol = Path(sys.argv[4]).read_text(encoding="utf-8", errors="replace")
    pwr = Path(sys.argv[5]).read_text(encoding="utf-8", errors="replace")
    pkg = sys.argv[6]
    lmode = sys.argv[7] if len(sys.argv) > 7 else "sleep"
    res = analyze_dumps(disp, acts, pol, pwr, pkg, lock_mode=lmode)
    print(json.dumps(res, sort_keys=True))
    sys.exit(0 if res["ok"] else 1)

elif mode == "check-vd-window":
    disp = Path(sys.argv[2]).read_text(encoding="utf-8", errors="replace")
    wins = Path(sys.argv[3]).read_text(encoding="utf-8", errors="replace")
    pkg = sys.argv[4]
    res = check_vd_window(disp, wins, pkg)
    print(json.dumps(res, sort_keys=True))
    sys.exit(0 if (res["app_window_drawn"] and not res["vd_colorfade_obscured"]) else 1)

elif mode == "ffmpeg-select":
    total = int(sys.argv[2])
    print(build_ffmpeg_select_expr(total))
    sys.exit(0)

elif mode == "classify-png":
    res = classify_png_file(Path(sys.argv[2]))
    print(json.dumps(res, sort_keys=True))
    sys.exit(0 if res["ok"] else 1)

elif mode == "classify-png-dir":
    res = classify_png_dir(Path(sys.argv[2]))
    print(json.dumps(res, sort_keys=True))
    sys.exit(0 if res["ok"] else 1)

else:
    raise SystemExit(f"unknown helper mode: {mode}")
PY
}

if [[ "$SELF_TEST" == "1" ]]; then
  command -v python3 >/dev/null 2>&1 || die "python3 is required for --self-test"
  printf '[emu_scrcpy_gate] Running offline LAU1 + display/lockscreen parser self-test...\n'
  run_gate_python_helper self-test
  printf '[emu_scrcpy_gate] SELF-TEST PASSED.\n'
  exit 0
fi

# Strict allowlist validation
[[ "$PHONE_AVD" =~ ^[A-Za-z0-9][A-Za-z0-9._-]*$ ]] || die "invalid --phone-avd: $PHONE_AVD"
if [[ -n "$BOX_AVD" ]]; then
  [[ "$BOX_AVD" =~ ^[A-Za-z0-9][A-Za-z0-9._-]*$ ]] || die "invalid --box-avd: $BOX_AVD"
fi
if [[ -n "$PHONE_SERIAL" ]]; then
  [[ "$PHONE_SERIAL" =~ ^[A-Za-z0-9][A-Za-z0-9._:@-]*$ ]] || die "invalid --phone-serial: $PHONE_SERIAL"
fi
if [[ -n "$BOX_SERIAL" ]]; then
  [[ "$BOX_SERIAL" =~ ^[A-Za-z0-9][A-Za-z0-9._:@-]*$ ]] || die "invalid --box-serial: $BOX_SERIAL"
fi
[[ "$SYSTEM_IMAGE" =~ ^system-images\;[A-Za-z0-9._-]+\;[A-Za-z0-9._-]+\;[A-Za-z0-9._-]+$ ]] || \
  die "invalid --system-image: $SYSTEM_IMAGE"
[[ "$START_APP" =~ ^[A-Za-z0-9_]+(\.[A-Za-z0-9_]+)+$ ]] || die "invalid --start-app package: $START_APP"
[[ "$NEW_DISPLAY" =~ ^[0-9]{2,4}x[0-9]{2,4}(/[0-9]{2,3})?$ ]] || die "invalid --new-display spec: $NEW_DISPLAY"
case "$LOCK_MODE" in
  sleep|pin) ;;
  *) die "invalid --lock-mode (expected sleep or pin): $LOCK_MODE" ;;
esac
for pair in "phone-port:${PHONE_PORT}" "box-port:${BOX_PORT}"; do
  lbl="${pair%%:*}"
  val="${pair#*:}"
  is_uint "$val" || die "--${lbl} must be an even integer in 5554..5584 (got: $val)"
  if (( val < 5554 || val > 5584 || (val % 2) != 0 )); then
    die "--${lbl} must be an even integer in 5554..5584 (got: $val)"
  fi
done
if [[ -z "$PHONE_SERIAL" && -z "$BOX_SERIAL" && -n "$BOX_AVD" && "$PHONE_PORT" == "$BOX_PORT" ]]; then
  die "--phone-port and --box-port must differ when booting two emulators"
fi
for pair in "tile-id:${TILE_ID}:1:65535" "lau1-port:${LAU1_PORT}:1024:65535" "forward-port:${FORWARD_PORT}:1024:65535" \
            "memory-mb:${MEMORY_MB}:512:16384" "cores:${CORES}:1:8" "boot-timeout:${BOOT_TIMEOUT}:10:900" \
            "stream-timeout:${STREAM_TIMEOUT}:3:120" "min-frames:${MIN_FRAMES}:1:1000" \
            "max-emulators:${MAX_EMULATORS}:1:4" "max-session-attempts:${MAX_SESSION_ATTEMPTS}:1:10"; do
  IFS=: read -r lbl val lo hi <<< "$pair"
  is_uint "$val" || die "--${lbl} must be an integer in ${lo}..${hi} (got: $val)"
  if (( val < lo || val > hi )); then
    die "--${lbl} must be in ${lo}..${hi} (got: $val)"
  fi
done
if [[ -n "$BOX_APK" ]]; then
  [[ -f "$BOX_APK" && -r "$BOX_APK" ]] || die "--box-apk not readable: $BOX_APK"
fi
[[ -n "$SCRCPY_BIN" ]] || die "--scrcpy-bin is required (build box/scrcpy first)"
[[ -n "$SCRCPY_SERVER" ]] || die "--scrcpy-server is required (see box/scrcpy/SCRCPY_SERVER_PIN.txt)"
[[ -f "$PIN_FILE" ]] || die "missing scrcpy pin file: $PIN_FILE"

EXPECTED_PIN_SHA="$(awk -F= '$1 == "SCRCPY_SERVER_SHA256" { print $2; exit }' "$PIN_FILE" | tr -d '\r[:space:]')"
EXPECTED_PIN_VER="$(awk -F= '$1 == "SCRCPY_SERVER_VERSION" { print $2; exit }' "$PIN_FILE" | tr -d '\r[:space:]')"
[[ "$EXPECTED_PIN_SHA" =~ ^[0-9a-f]{64}$ ]] || die "invalid SCRCPY_SERVER_SHA256 in $PIN_FILE"
[[ -n "$EXPECTED_PIN_VER" ]] || die "missing SCRCPY_SERVER_VERSION in $PIN_FILE"

TARGET_PHONE_SERIAL="${PHONE_SERIAL:-emulator-${PHONE_PORT}}"
TARGET_BOX_SERIAL=""
if [[ -n "$BOX_SERIAL" ]]; then
  TARGET_BOX_SERIAL="$BOX_SERIAL"
elif [[ -n "$BOX_AVD" ]]; then
  TARGET_BOX_SERIAL="emulator-${BOX_PORT}"
fi

if [[ "$DRY_RUN" == "1" ]]; then
  [[ -f "$SCRCPY_BIN" ]] || die "--scrcpy-bin file not found: $SCRCPY_BIN"
  [[ -f "$SCRCPY_SERVER" ]] || die "--scrcpy-server file not found: $SCRCPY_SERVER"
  SDK_PLAN="${SDK_DIR:-<ANDROID_HOME>}"
  AVD_PLAN="${AVD_HOME:-<ANDROID_AVD_HOME>}"
  printf '[emu_scrcpy_gate] DRY-RUN plan: phone=%s box=%s start_app=%s new_display=%s lock_mode=%s avd_home=%s\n' \
    "$TARGET_PHONE_SERIAL" "${TARGET_BOX_SERIAL:-none}" "$START_APP" "$NEW_DISPLAY" "$LOCK_MODE" "$AVD_PLAN"
  if [[ -z "$PHONE_SERIAL" ]]; then
    printf '[dry-run] env -u DISPLAY %s/emulator/emulator -avd %s -port %s -no-window -gpu swiftshader_indirect -no-boot-anim -no-snapshot -no-metrics -memory %s -cores %s\n' \
      "$SDK_PLAN" "$PHONE_AVD" "$PHONE_PORT" "$MEMORY_MB" "$CORES"
  fi
  if [[ -n "$BOX_AVD" && -z "$BOX_SERIAL" ]]; then
    printf '[dry-run] env -u DISPLAY %s/emulator/emulator -avd %s -port %s -no-window -gpu swiftshader_indirect -no-boot-anim -no-snapshot -no-metrics -memory %s -cores %s\n' \
      "$SDK_PLAN" "$BOX_AVD" "$BOX_PORT" "$MEMORY_MB" "$CORES"
  fi
  printf '[dry-run] verify sha256(%q) == %s (v%s) and adb -s %s push -> /data/local/tmp/scrcpy-server\n' \
    "$SCRCPY_SERVER" "$EXPECTED_PIN_SHA" "$EXPECTED_PIN_VER" "$TARGET_PHONE_SERIAL"
  printf '[dry-run] %q --list-devices && %q --list-apps --serial %s\n' \
    "$SCRCPY_BIN" "$SCRCPY_BIN" "$TARGET_PHONE_SERIAL"
  if [[ "$LOCK_MODE" == "pin" ]]; then
    printf '[dry-run] adb -s %s shell locksettings set-pin 1234 && adb -s %s shell input keyevent KEYCODE_SLEEP\n' \
      "$TARGET_PHONE_SERIAL" "$TARGET_PHONE_SERIAL"
  else
    printf '[dry-run] adb -s %s shell input keyevent KEYCODE_SLEEP  # lock/turn off main Display 0\n' \
      "$TARGET_PHONE_SERIAL"
  fi
  printf '[dry-run] start LAU1 TCP verifier on 127.0.0.1:%s (tile_id=%s, min_frames=%s)\n' \
    "$LAU1_PORT" "$TILE_ID" "$MIN_FRAMES"
  printf '[dry-run] %q --new-display %s --start-app %s --serial %s --tile-id %s --lau1-host 127.0.0.1 --lau1-port %s --forward-port %s --server-version %s --uhid --screen-off\n' \
    "$SCRCPY_BIN" "$NEW_DISPLAY" "$START_APP" "$TARGET_PHONE_SERIAL" "$TILE_ID" "$LAU1_PORT" "$FORWARD_PORT" "$EXPECTED_PIN_VER"
  printf '[dry-run] assert dumpsys display (VIRTUAL scrcpy displayId > 0, no ColorFade black overlay; max_session_attempts=%s) + Display 0 locked/OFF + %s launched + LAU1 H.264 frames decoded non-black/non-green\n' \
    "$MAX_SESSION_ATTEMPTS" "$START_APP"
  printf '[dry-run] send Contract 3 input.release_all + source.evict -> verify adapter.heartbeat stopped -> teardown emulator(s)\n'
  printf '[emu_scrcpy_gate] DRY-RUN summary: {"box_serial":"%s","dry_run":true,"gpu":"swiftshader_indirect","lock_mode":"%s","new_display":"%s","phone_serial":"%s","start_app":"%s"}\n' \
    "${TARGET_BOX_SERIAL:-}" "$LOCK_MODE" "$NEW_DISPLAY" "$TARGET_PHONE_SERIAL" "$START_APP"
  exit 0
fi

# Live prerequisites
[[ -x "$SCRCPY_BIN" ]] || die "--scrcpy-bin not executable: $SCRCPY_BIN"
[[ -f "$SCRCPY_SERVER" && -r "$SCRCPY_SERVER" ]] || die "--scrcpy-server not readable: $SCRCPY_SERVER"
command -v python3 >/dev/null 2>&1 || die "python3 is required"

# Verify pinned scrcpy-server SHA-256 before pushing to phone emulator
ACTUAL_SHA="$(python3 -c 'import hashlib, pathlib, sys; print(hashlib.sha256(pathlib.Path(sys.argv[1]).read_bytes()).hexdigest())' "$SCRCPY_SERVER")"
if [[ "$ACTUAL_SHA" != "$EXPECTED_PIN_SHA" ]]; then
  die "scrcpy-server SHA-256 mismatch: got ${ACTUAL_SHA}, expected ${EXPECTED_PIN_SHA} (from ${PIN_FILE})"
fi

NEED_BOOT=0
[[ -z "$PHONE_SERIAL" ]] && NEED_BOOT=$(( NEED_BOOT + 1 ))
[[ -n "$BOX_AVD" && -z "$BOX_SERIAL" ]] && NEED_BOOT=$(( NEED_BOOT + 1 ))

ADB_BIN=""
EMU_BIN=""
AVDMANAGER_BIN=""
if [[ -n "$SDK_DIR" ]]; then
  [[ -x "${SDK_DIR}/platform-tools/adb" ]] && ADB_BIN="${SDK_DIR}/platform-tools/adb"
  [[ -x "${SDK_DIR}/emulator/emulator" ]] && EMU_BIN="${SDK_DIR}/emulator/emulator"
  [[ -x "${SDK_DIR}/cmdline-tools/latest/bin/avdmanager" ]] && AVDMANAGER_BIN="${SDK_DIR}/cmdline-tools/latest/bin/avdmanager"
fi
if [[ -z "$ADB_BIN" ]]; then
  ADB_BIN="$(command -v adb || true)"
fi
[[ -n "$ADB_BIN" && -x "$ADB_BIN" ]] || die "adb binary not found"

if (( NEED_BOOT > 0 )); then
  [[ -n "$SDK_DIR" && -d "$SDK_DIR" ]] || die "Android SDK directory not found; pass --sdk or set ANDROID_HOME"
  [[ -n "$AVD_HOME" ]] || die "AVD home not set; pass --avd-home or set ANDROID_AVD_HOME"
  [[ -x "$EMU_BIN" ]] || die "emulator binary not executable: $EMU_BIN"
  if [[ "$(uname -s)" == "Linux" ]]; then
    [[ -r /dev/kvm && -w /dev/kvm ]] || die "/dev/kvm is not readable/writable by current user"
  fi
  export ANDROID_HOME="$SDK_DIR"
  export ANDROID_SDK_ROOT="$SDK_DIR"
  export ANDROID_AVD_HOME="$AVD_HOME"
  mkdir -p -- "$AVD_HOME"
fi

"$ADB_BIN" start-server >/dev/null
RUNNING_EMUS="$("$ADB_BIN" devices | awk '$1 ~ /^emulator-[0-9]+$/ && $2 != "offline" { c++ } END { print c+0 }')"
if (( RUNNING_EMUS + NEED_BOOT > MAX_EMULATORS )); then
  die "refusing to boot ${NEED_BOOT} emulator(s): ${RUNNING_EMUS} already running (limit --max-emulators ${MAX_EMULATORS})"
fi

RUN_TMP="$(mktemp -d)"
CURRENT_STOP_FILE=""
PHONE_PID=""
BOX_PID=""
SCRCPY_PID=""
RX_PID=""
PIN_SET="0"
STARTED_PHONE="0"
STARTED_BOX="0"

teardown_emu() {
  local serial="$1"
  local pid="$2"
  [[ -n "$pid" ]] || return 0
  printf '[emu_scrcpy_gate] Tearing down %s (pid=%s)...\n' "$serial" "$pid" >&2
  "$ADB_BIN" -s "$serial" emu kill >/dev/null 2>&1 || true
  for _ in 1 2 3 4 5 6 7 8 9 10; do
    kill -0 "$pid" 2>/dev/null || break
    sleep 1
  done
  if kill -0 "$pid" 2>/dev/null; then
    kill "$pid" >/dev/null 2>&1 || true
    sleep 1
    kill -9 "$pid" >/dev/null 2>&1 || true
  fi
  wait "$pid" >/dev/null 2>&1 || true
}

cleanup() {
  local rc=$?
  exec 3>&- 2>/dev/null || true
  if [[ -n "$CURRENT_STOP_FILE" ]]; then
    touch "$CURRENT_STOP_FILE" >/dev/null 2>&1 || true
  fi
  if [[ -n "$SCRCPY_PID" ]]; then
    kill "$SCRCPY_PID" >/dev/null 2>&1 || true
    wait "$SCRCPY_PID" >/dev/null 2>&1 || true
  fi
  if [[ -n "$RX_PID" ]]; then
    kill "$RX_PID" >/dev/null 2>&1 || true
    wait "$RX_PID" >/dev/null 2>&1 || true
  fi
  "$ADB_BIN" -s "$TARGET_PHONE_SERIAL" forward --remove "tcp:${FORWARD_PORT}" >/dev/null 2>&1 || true
  if [[ "$PIN_SET" == "1" ]]; then
    "$ADB_BIN" -s "$TARGET_PHONE_SERIAL" shell locksettings clear --old 1234 >/dev/null 2>&1 || true
  fi
  if [[ "$STARTED_PHONE" == "1" ]]; then
    teardown_emu "$TARGET_PHONE_SERIAL" "$PHONE_PID"
  fi
  if [[ "$STARTED_BOX" == "1" ]]; then
    teardown_emu "$TARGET_BOX_SERIAL" "$BOX_PID"
  fi
  rm -rf "$RUN_TMP"
  exit "$rc"
}
trap cleanup EXIT INT TERM

ensure_avd() {
  local name="$1"
  local width="$2"
  local height="$3"
  local dpi="$4"
  if [[ -d "${AVD_HOME}/${name}.avd" ]]; then
    return 0
  fi
  [[ "$CREATE_AVD" == "1" ]] || die "AVD ${name} not found under ${AVD_HOME}; pass --create-avd"
  [[ -x "$AVDMANAGER_BIN" ]] || die "avdmanager not executable: $AVDMANAGER_BIN"
  printf '[emu_scrcpy_gate] Creating AVD %s (%sx%s/%s)...\n' "$name" "$width" "$height" "$dpi"
  printf 'no\n' | "$AVDMANAGER_BIN" create avd --force --name "$name" --package "$SYSTEM_IMAGE" --device "$DEVICE_PROFILE"
  python3 - "${AVD_HOME}/${name}.avd/config.ini" "$width" "$height" "$dpi" "$MEMORY_MB" <<'PY'
import sys
from pathlib import Path
cfg, w, h, dpi, mem = Path(sys.argv[1]), sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5]
drop = ("hw.lcd.width=", "hw.lcd.height=", "hw.lcd.density=", "skin.name=", "skin.path=",
        "hw.keyboard=", "hw.dPad=", "hw.ramSize=", "disk.dataPartition.size=", "hw.gpu.enabled=", "hw.gpu.mode=")
lines = [l for l in cfg.read_text(encoding="utf-8").splitlines() if not l.startswith(drop)]
lines.extend([
    f"hw.lcd.width={w}", f"hw.lcd.height={h}", f"hw.lcd.density={dpi}", f"skin.name={w}x{h}",
    "hw.keyboard=yes", "hw.dPad=yes", f"hw.ramSize={mem}", "disk.dataPartition.size=4096M",
    "hw.gpu.enabled=yes", "hw.gpu.mode=swiftshader_indirect",
])
cfg.write_text("\n".join(lines) + "\n", encoding="utf-8")
PY
}

wait_emu_boot() {
  local serial="$1"
  local pid="$2"
  local logf="$3"
  local target_pkg="${4:-}"
  for (( i = 1; i <= BOOT_TIMEOUT; i++ )); do
    if ! kill -0 "$pid" 2>/dev/null; then
      printf '[emu_scrcpy_gate] ERROR: %s exited prematurely; log tail:\n' "$serial" >&2
      tail -n 30 "$logf" >&2 || true
      exit 1
    fi
    local st
    st="$("$ADB_BIN" -s "$serial" shell getprop sys.boot_completed 2>/dev/null | tr -d '\r[:space:]' || true)"
    if [[ "$st" == "1" ]]; then
      printf '[emu_scrcpy_gate] %s booted in %ss.\n' "$serial" "$i"
      break
    fi
    sleep 1
  done
  local boot_done
  boot_done="$("$ADB_BIN" -s "$serial" shell getprop sys.boot_completed 2>/dev/null | tr -d '\r[:space:]' || true)"
  if [[ "$boot_done" != "1" ]]; then
    printf '[emu_scrcpy_gate] ERROR: %s boot timeout (%ss); log tail:\n' "$serial" "$BOOT_TIMEOUT" >&2
    tail -n 30 "$logf" >&2 || true
    exit 1
  fi

  # Cold-boot settle: sys.boot_completed=1 fires while User 0 is still RUNNING_LOCKED
  # with Direct-Boot com.android.settings/.FallbackHome (pure black) on Display 0.
  # Wait up to 30s for User 0 CE unlock + Launcher handoff before putting Display 0 to sleep.
  local s
  for (( s = 0; s <= 30; s++ )); do
    if ! kill -0 "$pid" 2>/dev/null; then
      printf '[emu_scrcpy_gate] ERROR: %s exited during post-boot settle; log tail:\n' "$serial" >&2
      tail -n 30 "$logf" >&2 || true
      exit 1
    fi
    local usr_out act_out pkg_ok
    usr_out="$("$ADB_BIN" -s "$serial" shell dumpsys user 2>/dev/null | tr -d '\r' || true)"
    act_out="$("$ADB_BIN" -s "$serial" shell dumpsys activity activities 2>/dev/null | tr -d '\r' || true)"
    pkg_ok="1"
    if [[ -n "$target_pkg" ]]; then
      local pm_out
      pm_out="$("$ADB_BIN" -s "$serial" shell pm path "$target_pkg" 2>/dev/null | tr -d '\r' || true)"
      if [[ "$pm_out" != *package:* ]]; then
        pkg_ok="0"
      fi
    fi
    local unlocked="0"
    if [[ "$usr_out" == *RUNNING_UNLOCKED* ]]; then
      unlocked="1"
    fi
    local resumed_lines
    resumed_lines="$(printf '%s\n' "$act_out" | grep -E 'topResumedActivity=|ResumedActivity:' || true)"
    if [[ "$unlocked" == "1" && "$pkg_ok" == "1" && -n "$resumed_lines" && "$resumed_lines" != *"FallbackHome"* ]]; then
      printf '[emu_scrcpy_gate] %s post-boot settled in %ss (user unlocked, FallbackHome cleared).\n' "$serial" "$s"
      return 0
    fi
    sleep 1
  done
  printf '[emu_scrcpy_gate] WARN: %s post-boot settle reached 30s bound; continuing.\n' "$serial" >&2
  return 0
}

# Boot phone emulator (and optional box emulator concurrently)
if [[ -z "$PHONE_SERIAL" ]]; then
  ensure_avd "$PHONE_AVD" 720 1280 320
  printf '[emu_scrcpy_gate] Booting phone emulator %s on %s (-no-window -gpu swiftshader_indirect)...\n' "$PHONE_AVD" "$TARGET_PHONE_SERIAL"
  env -u DISPLAY "$EMU_BIN" -avd "$PHONE_AVD" -port "$PHONE_PORT" \
    -no-window -gpu swiftshader_indirect -no-boot-anim -no-snapshot -no-metrics \
    -memory "$MEMORY_MB" -cores "$CORES" >"${RUN_TMP}/phone.log" 2>&1 &
  PHONE_PID=$!
  STARTED_PHONE="1"
fi

if [[ -n "$BOX_AVD" && -z "$BOX_SERIAL" ]]; then
  ensure_avd "$BOX_AVD" 1280 720 240
  printf '[emu_scrcpy_gate] Booting box emulator %s on %s (-no-window -gpu swiftshader_indirect)...\n' "$BOX_AVD" "$TARGET_BOX_SERIAL"
  env -u DISPLAY "$EMU_BIN" -avd "$BOX_AVD" -port "$BOX_PORT" \
    -no-window -gpu swiftshader_indirect -no-boot-anim -no-snapshot -no-metrics \
    -memory "$MEMORY_MB" -cores "$CORES" >"${RUN_TMP}/box.log" 2>&1 &
  BOX_PID=$!
  STARTED_BOX="1"
fi

[[ "$STARTED_PHONE" == "1" ]] && wait_emu_boot "$TARGET_PHONE_SERIAL" "$PHONE_PID" "${RUN_TMP}/phone.log" "$START_APP"
[[ "$STARTED_BOX" == "1" ]] && wait_emu_boot "$TARGET_BOX_SERIAL" "$BOX_PID" "${RUN_TMP}/box.log" ""

# Optional box APK verification on second emulator
BOX_APP_PID=""
if [[ -n "$TARGET_BOX_SERIAL" && -n "$BOX_APK" ]]; then
  "$ADB_BIN" -s "$TARGET_BOX_SERIAL" shell wm dismiss-keyguard >/dev/null 2>&1 || true
  "$ADB_BIN" -s "$TARGET_BOX_SERIAL" install -r "$BOX_APK" >/dev/null
  "$ADB_BIN" -s "$TARGET_BOX_SERIAL" shell am start -W -n org.lumeworkspace.box/.MainActivity >/dev/null
  sleep 3
  BOX_APP_PID="$("$ADB_BIN" -s "$TARGET_BOX_SERIAL" shell "pidof org.lumeworkspace.box || true" | tr -d '\r[:space:]')"
  [[ -n "$BOX_APP_PID" ]] || die "box app org.lumeworkspace.box failed to stay alive on ${TARGET_BOX_SERIAL}"
  printf '[emu_scrcpy_gate] Box emulator %s running org.lumeworkspace.box (pid=%s).\n' "$TARGET_BOX_SERIAL" "$BOX_APP_PID"
fi

# Deploy pinned scrcpy-server to phone emulator
"$ADB_BIN" -s "$TARGET_PHONE_SERIAL" push "$SCRCPY_SERVER" /data/local/tmp/scrcpy-server >/dev/null

# Verify lume-scrcpy ADB discovery & app enumeration
DEVICES_OUT="$("$SCRCPY_BIN" --list-devices)"
printf '%s\n' "$DEVICES_OUT" | grep -q "\"serial\":\"${TARGET_PHONE_SERIAL}\"" || \
  die "lume-scrcpy --list-devices did not find ${TARGET_PHONE_SERIAL}: ${DEVICES_OUT}"
if [[ -n "$TARGET_BOX_SERIAL" ]]; then
  printf '%s\n' "$DEVICES_OUT" | grep -q "\"serial\":\"${TARGET_BOX_SERIAL}\"" || \
    die "lume-scrcpy --list-devices did not find ${TARGET_BOX_SERIAL}: ${DEVICES_OUT}"
fi
APPS_OUT="$("$SCRCPY_BIN" --list-apps --serial "$TARGET_PHONE_SERIAL" --server-version "$EXPECTED_PIN_VER")"
APP_COUNT="$(printf '%s\n' "$APPS_OUT" | grep -c '"package":' || true)"
(( APP_COUNT >= 1 )) || die "lume-scrcpy --list-apps returned no apps"
printf '[emu_scrcpy_gate] Discovery OK: %s app(s) listed on %s.\n' "$APP_COUNT" "$TARGET_PHONE_SERIAL"

# Lock the phone's main display before launching the off-screen virtual display app
if [[ "$LOCK_MODE" == "pin" ]]; then
  "$ADB_BIN" -s "$TARGET_PHONE_SERIAL" shell locksettings set-pin 1234 >/dev/null || \
    die "failed to set temporary PIN on ${TARGET_PHONE_SERIAL} for --lock-mode pin"
  PIN_SET="1"
else
  # Dismiss any residual first-boot swipe keyguard cleanly before putting Display 0 to sleep
  "$ADB_BIN" -s "$TARGET_PHONE_SERIAL" shell wm dismiss-keyguard >/dev/null 2>&1 || true
fi
"$ADB_BIN" -s "$TARGET_PHONE_SERIAL" shell input keyevent KEYCODE_SLEEP
sleep 2

# Capture + verify scrcpy virtual-display session with bounded retry for the Android 12 (API 32)
# DisplayPowerController ColorFade race (where scrcpy-server < API 33 shares DisplayGroup 0 and
# DisplayPowerController[vd] intermittently leaves an opaque black ColorFade BLAST layer at
# z=1073741825 over the virtual display while Display 0 is asleep).
MIN_DRAW_BYTES=8192
RESOLVED_COMP="$(
  "$ADB_BIN" -s "$TARGET_PHONE_SERIAL" shell cmd package resolve-activity --brief "$START_APP" 2>/dev/null \
    | tr -d '\r' | awk '/^[A-Za-z0-9_]+(\.[A-Za-z0-9_]+)+\/[A-Za-z0-9_.$]+$/ { comp = $0 } END { print comp }' || true
)"
RX_TIMEOUT=$(( STREAM_TIMEOUT * 2 + 15 ))
SESSION_ATTEMPTS=0
COLORFADE_RETRIES=0
DUMPS_JSON=""
LAU1_META=""
FRAME_JSON='{"skipped":"ffmpeg not installed"}'

for (( ATTEMPT = 1; ATTEMPT <= MAX_SESSION_ATTEMPTS; ATTEMPT++ )); do
  SESSION_ATTEMPTS="$ATTEMPT"
  ATTEMPT_TMP="${RUN_TMP}/attempt_${ATTEMPT}"
  mkdir -p -- "$ATTEMPT_TMP"

  # Ensure Display 0 remains asleep before retry attempts (lume-scrcpy restores physical display
  # power mode via SurfaceControl on exit; PowerManager normally stays Asleep, check defensively).
  if (( ATTEMPT > 1 )); then
    PWR_PRE="$("$ADB_BIN" -s "$TARGET_PHONE_SERIAL" shell dumpsys power 2>/dev/null | tr -d '\r' || true)"
    if [[ "$PWR_PRE" != *mWakefulness=Asleep* ]]; then
      "$ADB_BIN" -s "$TARGET_PHONE_SERIAL" shell input keyevent KEYCODE_SLEEP >/dev/null 2>&1 || true
      sleep 1
    fi
  fi

  H264_FILE="${ATTEMPT_TMP}/stream.h264"
  META_FILE="${ATTEMPT_TMP}/lau1_meta.json"
  READY_FILE="${ATTEMPT_TMP}/rx_ready"
  STOP_FILE="${ATTEMPT_TMP}/stop_rx"
  CURRENT_STOP_FILE="$STOP_FILE"
  BUS_FIFO="${ATTEMPT_TMP}/bus.in"
  BUS_OUT="${ATTEMPT_TMP}/bus.out"
  BUS_ERR="${ATTEMPT_TMP}/bus.err"
  PROBE_DISP="${ATTEMPT_TMP}/probe_display.txt"
  PROBE_WINS="${ATTEMPT_TMP}/probe_windows.txt"
  DISP_DUMP="${ATTEMPT_TMP}/display.txt"
  ACT_DUMP="${ATTEMPT_TMP}/activities.txt"
  POL_DUMP="${ATTEMPT_TMP}/policy.txt"
  PWR_DUMP="${ATTEMPT_TMP}/power.txt"
  mkfifo "$BUS_FIFO"

  "$ADB_BIN" -s "$TARGET_PHONE_SERIAL" forward --remove "tcp:${FORWARD_PORT}" >/dev/null 2>&1 || true
  run_gate_python_helper lau1-server "$LAU1_PORT" "$TILE_ID" "$H264_FILE" "$META_FILE" "$READY_FILE" "$STOP_FILE" "$RX_TIMEOUT" &
  RX_PID=$!
  for (( _i = 0; _i < 50; _i++ )); do
    [[ -f "$READY_FILE" ]] && break
    sleep 0.1
  done
  [[ -f "$READY_FILE" ]] || die "LAU1 TCP receiver failed to bind 127.0.0.1:${LAU1_PORT}"

  # Launch lume-scrcpy with open stdin FIFO for Contract 3 eviction
  exec 3<>"$BUS_FIFO"
  "$SCRCPY_BIN" \
    --new-display "$NEW_DISPLAY" \
    --start-app "$START_APP" \
    --serial "$TARGET_PHONE_SERIAL" \
    --tile-id "$TILE_ID" \
    --lau1-host 127.0.0.1 \
    --lau1-port "$LAU1_PORT" \
    --forward-port "$FORWARD_PORT" \
    --server-version "$EXPECTED_PIN_VER" \
    --uhid \
    --screen-off \
    <&3 >"$BUS_OUT" 2>"$BUS_ERR" &
  SCRCPY_PID=$!

  # Wait for virtual display + cold app draw (non-trivial H.264 bytes + HAS_DRAWN window)
  # while verifying DisplayPowerController[vd] has not covered the virtual display with an
  # opaque black ColorFade overlay. If cold-booted app stalls without ColorFade, actively
  # re-launch / nudge ONLY the virtual display (preserving Display 0 asleep/OFF).
  VD_WINDOW_JSON="{}"
  RETRY_COLORFADE="0"
  for (( _i = 1; _i <= STREAM_TIMEOUT; _i++ )); do
    if ! kill -0 "$SCRCPY_PID" 2>/dev/null; then
      printf '[emu_scrcpy_gate] ERROR: lume-scrcpy exited early; stderr:\n' >&2
      cat "$BUS_ERR" >&2 || true
      exit 1
    fi
    H264_SIZE=0
    if [[ -f "$H264_FILE" ]]; then
      H264_SIZE="$(wc -c < "$H264_FILE" | tr -d '[:space:]')"
    fi
    if (( _i >= 3 )); then
      "$ADB_BIN" -s "$TARGET_PHONE_SERIAL" shell dumpsys display 2>/dev/null | tr -d '\r' > "$PROBE_DISP" || true
      "$ADB_BIN" -s "$TARGET_PHONE_SERIAL" shell dumpsys window windows 2>/dev/null | tr -d '\r' > "$PROBE_WINS" || true
      VD_WINDOW_JSON="$(run_gate_python_helper check-vd-window "$PROBE_DISP" "$PROBE_WINS" "$START_APP" 2>/dev/null || true)"
      [[ -n "$VD_WINDOW_JSON" ]] || VD_WINDOW_JSON="{}"
      IFS=' ' read -r VD_ID APP_DRAWN VD_COLORFADE_OBSCURED <<<"$(
        python3 -c 'import json, sys
d = json.loads(sys.argv[1])
print(d.get("virtual_display_id") or 0, 1 if d.get("app_window_drawn") else 0, 1 if d.get("vd_colorfade_obscured") else 0)
' "$VD_WINDOW_JSON" 2>/dev/null || printf '0 0 0\n'
      )"
      if [[ "$VD_COLORFADE_OBSCURED" == "1" ]] && (( ATTEMPT < MAX_SESSION_ATTEMPTS )); then
        printf '[emu_scrcpy_gate] WARN: Android DisplayPowerController ColorFade overlay obscured virtual display %s (attempt %s/%s); evicting and retrying...\n' \
          "$VD_ID" "$ATTEMPT" "$MAX_SESSION_ATTEMPTS" >&2
        RETRY_COLORFADE="1"
        break
      fi
      # Wait until t>=4s so DisplayPowerController[vd] has settled its initial ColorFade decision
      if (( _i >= 4 && H264_SIZE >= MIN_DRAW_BYTES )) && [[ "$VD_COLORFADE_OBSCURED" == "0" ]] && { [[ "$APP_DRAWN" == "1" ]] || (( _i >= 10 && H264_SIZE >= 16384 )); }; then
        # Allow one brief beat so the newly drawn surface flushes into MediaCodec/LAU1
        sleep 1
        break
      fi
      if [[ "$VD_COLORFADE_OBSCURED" == "0" ]] && (( _i == 6 || _i == 12 || _i == 18 )) && [[ "$VD_ID" =~ ^[1-9][0-9]*$ ]]; then
        printf '[emu_scrcpy_gate] Cold-boot nudge at t=%ss (h264=%sB, drawn=%s) on virtual display %s...\n' \
          "$_i" "$H264_SIZE" "$APP_DRAWN" "$VD_ID"
        if [[ -n "$RESOLVED_COMP" ]]; then
          "$ADB_BIN" -s "$TARGET_PHONE_SERIAL" shell am start --display "$VD_ID" -n "$RESOLVED_COMP" >/dev/null 2>&1 || true
        fi
        "$ADB_BIN" -s "$TARGET_PHONE_SERIAL" shell input -d "$VD_ID" keyevent KEYCODE_DPAD_DOWN >/dev/null 2>&1 || true
      fi
    fi
    sleep 1
  done
  if ! kill -0 "$SCRCPY_PID" 2>/dev/null; then
    printf '[emu_scrcpy_gate] ERROR: lume-scrcpy exited early; stderr:\n' >&2
    cat "$BUS_ERR" >&2 || true
    exit 1
  fi

  if [[ "$RETRY_COLORFADE" != "1" ]]; then
    # Capture live phone display / activity / lockscreen / power state WHILE scrcpy virtual display is active
    "$ADB_BIN" -s "$TARGET_PHONE_SERIAL" shell dumpsys display | tr -d '\r' > "$DISP_DUMP"
    "$ADB_BIN" -s "$TARGET_PHONE_SERIAL" shell dumpsys activity activities | tr -d '\r' > "$ACT_DUMP"
    "$ADB_BIN" -s "$TARGET_PHONE_SERIAL" shell dumpsys window policy | tr -d '\r' > "$POL_DUMP"
    "$ADB_BIN" -s "$TARGET_PHONE_SERIAL" shell dumpsys power | tr -d '\r' > "$PWR_DUMP"

    # Verify box app is still alive if two-emulator mode is active
    if [[ -n "$BOX_APP_PID" ]]; then
      BOX_PID_NOW="$("$ADB_BIN" -s "$TARGET_BOX_SERIAL" shell "pidof org.lumeworkspace.box || true" | tr -d '\r[:space:]')"
      [[ -n "$BOX_PID_NOW" ]] || die "box app org.lumeworkspace.box died on ${TARGET_BOX_SERIAL} during concurrent scrcpy session"
    fi
  fi

  # Exercise Contract 3 anti-stuck-key release_all + source.evict for clean teardown
  printf '{"v":1,"type":"input.release_all","tile_id":%s}\n' "$TILE_ID" >&3
  sleep 0.2
  printf '{"v":1,"type":"source.evict","tile_id":%s,"reason":"operator_close"}\n' "$TILE_ID" >&3
  exec 3>&-

  # Wait for lume-scrcpy and LAU1 receiver to finish cleanly (bounded — never hang on wedged child)
  for (( _i = 0; _i < 30; _i++ )); do
    kill -0 "$SCRCPY_PID" 2>/dev/null || break
    sleep 0.2
  done
  if kill -0 "$SCRCPY_PID" 2>/dev/null; then
    die "lume-scrcpy did not exit within 6s after source.evict; stderr: $(cat "$BUS_ERR")"
  fi
  touch "$STOP_FILE"
  wait "$SCRCPY_PID" || die "lume-scrcpy exited non-zero; stderr: $(cat "$BUS_ERR")"
  SCRCPY_PID=""
  for (( _i = 0; _i < 25; _i++ )); do
    kill -0 "$RX_PID" 2>/dev/null || break
    sleep 0.2
  done
  if kill -0 "$RX_PID" 2>/dev/null; then
    die "LAU1 verifier did not exit within 5s after stop signal"
  fi
  if [[ "$RETRY_COLORFADE" == "1" ]]; then
    wait "$RX_PID" || true
  else
    wait "$RX_PID" || die "LAU1 verifier exited non-zero: $(cat "$META_FILE" 2>/dev/null || true)"
  fi
  RX_PID=""
  "$ADB_BIN" -s "$TARGET_PHONE_SERIAL" forward --remove "tcp:${FORWARD_PORT}" >/dev/null 2>&1 || true

  # Verify virtual display is removed cleanly after eviction on EVERY attempt (bounded async release wait)
  VD_CLEAN="0"
  for (( _i = 0; _i < 10; _i++ )); do
    POST_DISP="$("$ADB_BIN" -s "$TARGET_PHONE_SERIAL" shell dumpsys display | tr -d '\r' || true)"
    if ! printf '%s\n' "$POST_DISP" | grep -q "virtual:com.android.shell,2000,scrcpy"; then
      VD_CLEAN="1"
      break
    fi
    sleep 0.5
  done
  if [[ "$VD_CLEAN" != "1" ]]; then
    die "scrcpy virtual display leaked after source.evict (attempt ${ATTEMPT}/${MAX_SESSION_ATTEMPTS})"
  fi

  if [[ "$RETRY_COLORFADE" == "1" ]]; then
    COLORFADE_RETRIES=$(( COLORFADE_RETRIES + 1 ))
    sleep 1
    continue
  fi

  # Verify Contract 3 stdout lifecycle events
  grep -q '"type":"tile.upsert"' "$BUS_OUT" || die "lume-scrcpy did not emit tile.upsert: $(cat "$BUS_OUT")"
  grep -q '"state":"active"' "$BUS_OUT" || die "lume-scrcpy did not emit active heartbeat"
  grep -q '"state":"stopped"' "$BUS_OUT" || die "lume-scrcpy did not emit stopped heartbeat"

  # Verify virtual display + locked Display 0
  DUMPS_JSON="$(run_gate_python_helper analyze-dumps "$DISP_DUMP" "$ACT_DUMP" "$POL_DUMP" "$PWR_DUMP" "$START_APP" "$LOCK_MODE")" || \
    die "display/lockscreen check FAILED: ${DUMPS_JSON:-no output}"
  printf '[emu_scrcpy_gate] Display/lockscreen check PASS: %s\n' "$DUMPS_JSON"

  # Verify LAU1 frames & IRAP
  LAU1_META="$(cat "$META_FILE")"
  python3 - "$META_FILE" "$MIN_FRAMES" <<'PY'
import json, sys
from pathlib import Path
m = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
min_frames = int(sys.argv[2])
if m.get("error"):
    raise SystemExit(f"LAU1 error: {m['error']}")
if m.get("frames", 0) < min_frames:
    raise SystemExit(f"too few LAU1 frames: {m.get('frames', 0)} < {min_frames}")
if m.get("iraps", 0) < 1:
    raise SystemExit("no LAU1 IRAP keyframe received")
PY
  printf '[emu_scrcpy_gate] LAU1 stream check PASS: %s\n' "$LAU1_META"

  # Optional ffmpeg decode check sampled across the ENTIRE virtual-display stream (including tail frames)
  # so late first-frame renders after frame 120 are never truncated, while still rejecting all-black / pure-green streams.
  FRAME_JSON='{"skipped":"ffmpeg not installed"}'
  if command -v ffmpeg >/dev/null 2>&1 && [[ -s "$H264_FILE" ]]; then
    FRAMES_DIR="${ATTEMPT_TMP}/frames"
    mkdir -p -- "$FRAMES_DIR"
    TOTAL_LAU1_FRAMES="$(python3 -c 'import json, pathlib, sys; print(int(json.loads(pathlib.Path(sys.argv[1]).read_text()).get("frames", 0)))' "$META_FILE" 2>/dev/null || printf '0')"
    SELECT_EXPR="$(run_gate_python_helper ffmpeg-select "${TOTAL_LAU1_FRAMES:-1}")"
    ffmpeg -y -f h264 -i "$H264_FILE" -vf "$SELECT_EXPR" -vsync vfr "${FRAMES_DIR}/frame_%04d.png" >/dev/null 2>&1 || true
    PNG_COUNT="$(find "$FRAMES_DIR" -maxdepth 1 -name '*.png' -size +0c | wc -l | tr -d '[:space:]')"
    if (( PNG_COUNT == 0 )); then
      ffmpeg -y -f h264 -i "$H264_FILE" -frames:v 120 "${FRAMES_DIR}/frame_%04d.png" >/dev/null 2>&1 || true
    fi
    if ! FRAME_JSON="$(run_gate_python_helper classify-png-dir "$FRAMES_DIR")"; then
      [[ -n "$FRAME_JSON" ]] || FRAME_JSON='{"verdict":"no_decoded_frames"}'
      FRAME_VERDICT="$(python3 -c 'import json, sys; print(json.loads(sys.argv[1]).get("verdict", ""))' "$FRAME_JSON" 2>/dev/null || true)"
      if [[ "$FRAME_VERDICT" == "all_black" ]] && (( ATTEMPT < MAX_SESSION_ATTEMPTS )); then
        printf '[emu_scrcpy_gate] WARN: attempt %s/%s decoded all_black (vd_window=%s); retrying fresh virtual display while Display 0 stays off...\n' \
          "$ATTEMPT" "$MAX_SESSION_ATTEMPTS" "$VD_WINDOW_JSON" >&2
        COLORFADE_RETRIES=$(( COLORFADE_RETRIES + 1 ))
        sleep 1
        continue
      fi
      printf '[emu_scrcpy_gate] Diagnostics: vd_window=%s\n' "$VD_WINDOW_JSON" >&2
      printf '[emu_scrcpy_gate] Diagnostics: scrcpy stderr tail:\n' >&2
      tail -n 15 "$BUS_ERR" >&2 || true
      die "decoded virtual-display frame check FAILED: ${FRAME_JSON:-no decoded frames}"
    fi
    printf '[emu_scrcpy_gate] Decoded virtual-display frame PASS: %s\n' "$FRAME_JSON"
  fi

  break
done

SUMMARY="$(python3 - "$TARGET_PHONE_SERIAL" "${TARGET_BOX_SERIAL:-}" "$START_APP" "$NEW_DISPLAY" "$LOCK_MODE" "$DUMPS_JSON" "$LAU1_META" "$FRAME_JSON" "$APP_COUNT" "${BOX_APP_PID:-}" "$SESSION_ATTEMPTS" "$COLORFADE_RETRIES" <<'PY'
import json, sys
print(json.dumps({
    "status": "PASS",
    "phone_serial": sys.argv[1],
    "box_serial": sys.argv[2] or None,
    "box_app_pid": sys.argv[10] or None,
    "start_app": sys.argv[3],
    "new_display": sys.argv[4],
    "lock_mode": sys.argv[5],
    "listed_apps": int(sys.argv[9]),
    "session_attempts": int(sys.argv[11]),
    "colorfade_retries": int(sys.argv[12]),
    "display_check": json.loads(sys.argv[6]),
    "lau1": json.loads(sys.argv[7]),
    "decoded_frame": json.loads(sys.argv[8]),
}, sort_keys=True))
PY
)"
printf '[emu_scrcpy_gate] SUMMARY: %s\n' "$SUMMARY"
