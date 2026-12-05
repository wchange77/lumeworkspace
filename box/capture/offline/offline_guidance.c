/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Honest platform offline hotspot, USB consent, and wired capture guidance matrix.
 * Explicitly discloses non-root Android sandbox limits alongside flagship Linux
 * (RK3588 / NUC) and provisioned Android box capabilities.
 */

#include "capture_internal.h"
#include "lume_offline_net.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static const LumePlatformGuidance k_guidance_table[4] = {
    {
        .platform = LUME_PLATFORM_RK3588,
        .id = "rk3588",
        .display_name = "RK3588 Linux Flagship Box (ARM64)",
        .os_family = "linux",
        .softap_mode = "hostapd_5ghz_fixed_ssid",
        .softap_summary =
            "Full unattended 5 GHz offline SoftAP managed by hub/netmode (hostapd + dnsmasq + Avahi "
            "with fixed SSID and random WPA2-PSK; zero internet required).",
        .usb_policy_summary =
            "Unattended native udev access to /dev/hidraw* 3DoF IMU, /dev/video* UVC capture dongles, "
            "and /dev/ttyACM* ESP32-S3 TinyUSB HID with zero runtime OS consent dialogs.",
        .capture_summary =
            "Native RK3588 rk_hdmirx MPLANE zero-copy DMA-BUF ingress (DV timings + SOURCE_CHANGE hotplug) "
            "plus V4L2 UVC DMA-BUF capture and automatic ESP32-S3 HID binding.",
        .wired_discovery_summary =
            "Supports iPhone USB ipheth + usbmuxd, Android USB ADB/scrcpy, and PC direct Ethernet "
            "RFC 3927 IPv4LL (169.254.0.0/16) with Avahi/RFC 6762 mDNS.",
        .limitations_summary =
            "Single-radio Wi-Fi chips cannot run 5 GHz SoftAP and Wi-Fi Direct Miracast concurrently; "
            "attach a second driverless USB Wi-Fi NIC to unlock simultaneous wireless roles.",
        .fixed_ssid_softap = true,
        .usb_consent_prompt_required = false,
        .native_hdmirx_dmabuf = true,
        .v4l2_uvc_dmabuf = true,
        .native_hidraw_imu = true,
        .iphone_ipheth_supported = true,
        .ipv4ll_ethernet_supported = true,
        .esp_hid_supported = true,
    },
    {
        .platform = LUME_PLATFORM_NUC,
        .id = "nuc",
        .display_name = "NUC Linux Flagship Box (x86_64)",
        .os_family = "linux",
        .softap_mode = "hostapd_5ghz_fixed_ssid",
        .softap_summary =
            "Full unattended 5 GHz offline SoftAP managed by hub/netmode (hostapd + dnsmasq + Avahi "
            "with fixed SSID and random WPA2-PSK; zero internet required).",
        .usb_policy_summary =
            "Unattended native udev access to /dev/hidraw* 3DoF IMU, /dev/video* UVC capture dongles, "
            "and /dev/ttyACM* ESP32-S3 TinyUSB HID with zero runtime OS consent dialogs.",
        .capture_summary =
            "Linux V4L2 UVC capture dongle zero-copy DMA-BUF ingress (NV12/YUYV/H.264) paired with "
            "automatic ESP32-S3 TinyUSB physical HID binding (no onboard rk_hdmirx port).",
        .wired_discovery_summary =
            "Supports iPhone USB ipheth + usbmuxd, Android USB ADB/scrcpy, and PC direct Ethernet "
            "RFC 3927 IPv4LL (169.254.0.0/16) with Avahi/RFC 6762 mDNS.",
        .limitations_summary =
            "No native HDMI-RX silicon (use a USB 3.0 UVC HDMI capture dongle). Single-radio Wi-Fi "
            "requires a second USB Wi-Fi NIC for concurrent SoftAP + Miracast P2P.",
        .fixed_ssid_softap = true,
        .usb_consent_prompt_required = false,
        .native_hdmirx_dmabuf = false,
        .v4l2_uvc_dmabuf = true,
        .native_hidraw_imu = true,
        .iphone_ipheth_supported = true,
        .ipv4ll_ethernet_supported = true,
        .esp_hid_supported = true,
    },
    {
        .platform = LUME_PLATFORM_RK3566_ANDROID_NONROOT,
        .id = "rk3566_android_nonroot",
        .display_name = "RK3566 Android Box (Non-Root Standard App)",
        .os_family = "android",
        .softap_mode = "android_local_only_hotspot_ephemeral",
        .softap_summary =
            "Android sandbox constraint: non-root apps cannot drive hostapd with a fixed SSID. "
            "Offline Wi-Fi uses OS-managed LocalOnlyHotspot, which generates an ephemeral SSID and "
            "passphrase per session (displayed on the in-glasses HUD).",
        .usb_policy_summary =
            "Android USB Host sandbox constraint: first-time connection of USB HID 3DoF glasses, "
            "UVC capture dongles, or ESP32-S3 TinyUSB HID triggers a mandatory OS user consent dialog "
            "(UsbManager.requestPermission).",
        .capture_summary =
            "No native RK3588 HDMI-RX or kernel V4L2 DMA-BUF access from unprivileged app sandbox; "
            "USB UVC dongles require Android USB Host/Camera2 external camera consent, and ESP-HID "
            "requires USB Host serial consent.",
        .wired_discovery_summary =
            "No kernel ipheth module in non-root Android userspace (use LocalOnlyHotspot or shared LAN "
            "for iPhone AirPlay/LumeCast). Ethernet link-local relies on Android OS networking + NsdManager.",
        .limitations_summary =
            "Honest disclosure: ephemeral LocalOnlyHotspot credentials, mandatory first-time USB Host "
            "consent prompts, no kernel ipheth USB tethering driver, and 3-tile RK3566 VPU budget.",
        .fixed_ssid_softap = false,
        .usb_consent_prompt_required = true,
        .native_hdmirx_dmabuf = false,
        .v4l2_uvc_dmabuf = false,
        .native_hidraw_imu = false,
        .iphone_ipheth_supported = false,
        .ipv4ll_ethernet_supported = true,
        .esp_hid_supported = true,
    },
    {
        .platform = LUME_PLATFORM_RK3566_ANDROID_PROVISIONED,
        .id = "rk3566_android_provisioned",
        .display_name = "RK3566 Android Box (Dev/Root Provisioned)",
        .os_family = "android",
        .softap_mode = "android_provisioned_or_local_only_hotspot",
        .softap_summary =
            "Dev/root provisioned boxes may pre-configure persistent Wi-Fi hotspot or ADB-managed "
            "wireless fallback in addition to standard Android LocalOnlyHotspot.",
        .usb_policy_summary =
            "Optional pre-granted USB Host device policies (privileged system allowlist / persisted "
            "ADB authorization) eliminate repeated USB consent prompts for 3DoF IMU and ESP32-S3 HID.",
        .capture_summary =
            "USB UVC capture and ESP32-S3 TinyUSB HID can operate unattended once USB policies are "
            "pre-granted; still lacks RK3588 native HDMI-RX hardware.",
        .wired_discovery_summary =
            "Supports ADB-managed wireless fallback (adb tcpip / persistent scrcpy), Ethernet IPv4LL "
            "with NsdManager/RFC 6762 mDNS; iPhone ipheth remains absent unless a custom kernel includes it.",
        .limitations_summary =
            "Requires explicit device provisioning/root policy setup outside standard app-store "
            "sandboxing; RK3566 single-VPU pixel-rate budget still applies.",
        .fixed_ssid_softap = false,
        .usb_consent_prompt_required = false,
        .native_hdmirx_dmabuf = false,
        .v4l2_uvc_dmabuf = false,
        .native_hidraw_imu = false,
        .iphone_ipheth_supported = false,
        .ipv4ll_ethernet_supported = true,
        .esp_hid_supported = true,
    },
};

int lume_offline_platform_parse(const char* name, LumeOfflinePlatform* out) {
    if (!name || !out) {
        return -EINVAL;
    }
    for (size_t i = 0u; i < 4u; ++i) {
        if (strcmp(name, k_guidance_table[i].id) == 0) {
            *out = k_guidance_table[i].platform;
            return 0;
        }
    }
    return -EINVAL;
}

const LumePlatformGuidance* lume_offline_get_guidance(LumeOfflinePlatform platform) {
    for (size_t i = 0u; i < 4u; ++i) {
        if (k_guidance_table[i].platform == platform) {
            return &k_guidance_table[i];
        }
    }
    return NULL;
}

int lume_offline_format_guidance_json(const LumePlatformGuidance* g,
                                      char* out,
                                      size_t out_cap,
                                      size_t* out_len) {
    if (!g || !out || out_cap < 128u) {
        return -EINVAL;
    }
    char e_disp[256], e_softap[512], e_usb[512], e_cap[512], e_wired[512], e_lim[512];
    (void)lume_capture_json_escape(e_disp, sizeof(e_disp), g->display_name, strlen(g->display_name));
    (void)lume_capture_json_escape(e_softap, sizeof(e_softap), g->softap_summary, strlen(g->softap_summary));
    (void)lume_capture_json_escape(e_usb, sizeof(e_usb), g->usb_policy_summary, strlen(g->usb_policy_summary));
    (void)lume_capture_json_escape(e_cap, sizeof(e_cap), g->capture_summary, strlen(g->capture_summary));
    (void)lume_capture_json_escape(e_wired, sizeof(e_wired), g->wired_discovery_summary, strlen(g->wired_discovery_summary));
    (void)lume_capture_json_escape(e_lim, sizeof(e_lim), g->limitations_summary, strlen(g->limitations_summary));

    int n = snprintf(
        out, out_cap,
        "{\"platform\":\"%s\",\"display_name\":\"%s\",\"os_family\":\"%s\","
        "\"softap_mode\":\"%s\",\"fixed_ssid_softap\":%s,\"usb_consent_prompt_required\":%s,"
        "\"native_hdmirx_dmabuf\":%s,\"v4l2_uvc_dmabuf\":%s,\"native_hidraw_imu\":%s,"
        "\"iphone_ipheth_supported\":%s,\"ipv4ll_ethernet_supported\":%s,\"esp_hid_supported\":%s,"
        "\"softap_summary\":\"%s\",\"usb_policy_summary\":\"%s\",\"capture_summary\":\"%s\","
        "\"wired_discovery_summary\":\"%s\",\"limitations_summary\":\"%s\"}",
        g->id, e_disp, g->os_family, g->softap_mode,
        g->fixed_ssid_softap ? "true" : "false",
        g->usb_consent_prompt_required ? "true" : "false",
        g->native_hdmirx_dmabuf ? "true" : "false",
        g->v4l2_uvc_dmabuf ? "true" : "false",
        g->native_hidraw_imu ? "true" : "false",
        g->iphone_ipheth_supported ? "true" : "false",
        g->ipv4ll_ethernet_supported ? "true" : "false",
        g->esp_hid_supported ? "true" : "false",
        e_softap, e_usb, e_cap, e_wired, e_lim);
    if (n < 0 || (size_t)n >= out_cap) {
        return -ENOBUFS;
    }
    if (out_len) {
        *out_len = (size_t)n;
    }
    return 0;
}

int lume_offline_format_guidance_text(const LumePlatformGuidance* g,
                                      char* out,
                                      size_t out_cap,
                                      size_t* out_len) {
    if (!g || !out || out_cap < 128u) {
        return -EINVAL;
    }
    int n = snprintf(
        out, out_cap,
        "Platform: %s (%s)\n"
        "  SoftAP Mode:      %s (fixed SSID: %s)\n"
        "  USB Consent:      %s\n"
        "  Native HDMI-RX:   %s | V4L2 UVC DMA-BUF: %s | /dev/hidraw IMU: %s\n"
        "  iPhone ipheth:    %s | Ethernet IPv4LL:  %s | ESP32-S3 HID:    %s\n"
        "  Offline SoftAP:   %s\n"
        "  USB Policy:       %s\n"
        "  Capture Path:     %s\n"
        "  Wired Discovery:  %s\n"
        "  Limitations:      %s\n",
        g->display_name, g->id,
        g->softap_mode, g->fixed_ssid_softap ? "yes" : "no",
        g->usb_consent_prompt_required ? "mandatory OS user dialog on first attach" : "unattended",
        g->native_hdmirx_dmabuf ? "yes" : "no",
        g->v4l2_uvc_dmabuf ? "yes" : "no",
        g->native_hidraw_imu ? "yes" : "no",
        g->iphone_ipheth_supported ? "yes" : "no",
        g->ipv4ll_ethernet_supported ? "yes" : "no",
        g->esp_hid_supported ? "yes" : "no",
        g->softap_summary,
        g->usb_policy_summary,
        g->capture_summary,
        g->wired_discovery_summary,
        g->limitations_summary);
    if (n < 0 || (size_t)n >= out_cap) {
        return -ENOBUFS;
    }
    if (out_len) {
        *out_len = (size_t)n;
    }
    return 0;
}
