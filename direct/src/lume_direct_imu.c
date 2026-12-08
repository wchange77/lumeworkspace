/* SPDX-License-Identifier: GPL-3.0-only */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_direct_imu.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <time.h>
#endif

#define IMU_PI_F 3.14159265358979323846f
#define IMU_DEG_TO_RAD_F (IMU_PI_F / 180.0f)
#define IMU_RAD_TO_DEG_F (180.0f / IMU_PI_F)
#define IMU_GRAVITY_MPS2 9.80665f
#define IMU_DEFAULT_QUAT_Q30_SCALE 1073741824.0f
#define IMU_DEFAULT_QUAT_NORM_TOL 0.03f
#define IMU_DEFAULT_DRIFT_ABSORB_RATE_RAD_S (0.6f * IMU_DEG_TO_RAD_F)
#define IMU_DEFAULT_DRIFT_ABSORB_WINDOW_S 0.5f
#define IMU_DEFAULT_ONE_EURO_MIN_CUTOFF_HZ 0.4f
#define IMU_DEFAULT_ONE_EURO_BETA 0.08f
#define IMU_DEFAULT_ONE_EURO_D_CUTOFF_HZ 1.0f

#define IMU_MAX_GYRO_RAD_S 70.0f
#define IMU_MAX_ACCEL_MPS2 200.0f
#define IMU_MIN_ACCEL_NORM 0.05f
#define IMU_GRAVITY_GATE_LO 7.8f
#define IMU_GRAVITY_GATE_HI 11.8f

#define IMU_MAHONY_KP 2.0f
#define IMU_MAHONY_KI 0.05f
/* Stationary zero-bias thresholds aligned with box/crates/pose DriftConfig. */
#define IMU_ENTER_SPEED_RAD_S 0.025f
#define IMU_EXIT_SPEED_RAD_S 0.035f
#define IMU_JITTER_ENTER_RAD_S 0.008f
#define IMU_JITTER_EXIT_RAD_S 0.015f
#define IMU_STATIONARY_HOLD_NS 250000000ull /* 250 ms */
#define IMU_MEAN_TAU_S 0.10f
#define IMU_BIAS_TAU_S 2.0f
#define IMU_BIAS_CLAMP 0.10f /* rad/s */

typedef struct QuatF {
    float x, y, z, w;
} QuatF;

static QuatF quat_identity(void)
{
    QuatF q = {0.0f, 0.0f, 0.0f, 1.0f};
    return q;
}

static QuatF quat_normalize(QuatF q)
{
    float n2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (!isfinite(n2) || n2 <= 1e-12f) {
        return quat_identity();
    }
    float inv = 1.0f / sqrtf(n2);
    q.x *= inv;
    q.y *= inv;
    q.z *= inv;
    q.w *= inv;
    return q;
}

static QuatF quat_conjugate(QuatF q)
{
    QuatF r = {-q.x, -q.y, -q.z, q.w};
    return r;
}

static QuatF quat_mul(QuatF a, QuatF b)
{
    QuatF r;
    r.w = a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z;
    r.x = a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y;
    r.y = a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x;
    r.z = a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w;
    return r;
}

static void quat_rotate_vec(QuatF q, const float v[3], float out[3])
{
    QuatF qv = {v[0], v[1], v[2], 0.0f};
    QuatF res = quat_mul(quat_mul(q, qv), quat_conjugate(q));
    out[0] = res.x;
    out[1] = res.y;
    out[2] = res.z;
}

static QuatF quat_from_rotvec(float rx, float ry, float rz)
{
    float angle = sqrtf(rx * rx + ry * ry + rz * rz);
    if (!isfinite(angle) || angle < 1e-8f) {
        QuatF q = {0.5f * rx, 0.5f * ry, 0.5f * rz, 1.0f};
        return quat_normalize(q);
    }
    float half = 0.5f * angle;
    float s = sinf(half) / angle;
    QuatF q = {rx * s, ry * s, rz * s, cosf(half)};
    return quat_normalize(q);
}

static void quat_to_rotvec(QuatF q, float out[3])
{
    q = quat_normalize(q);
    if (q.w < 0.0f) {
        q.x = -q.x;
        q.y = -q.y;
        q.z = -q.z;
        q.w = -q.w;
    }
    float vnorm = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z);
    if (!isfinite(vnorm) || vnorm < 1e-7f) {
        out[0] = 2.0f * q.x;
        out[1] = 2.0f * q.y;
        out[2] = 2.0f * q.z;
        return;
    }
    float angle = 2.0f * atan2f(vnorm, q.w);
    float scale = angle / vnorm;
    out[0] = q.x * scale;
    out[1] = q.y * scale;
    out[2] = q.z * scale;
}

static float quat_yaw_rad(QuatF q)
{
    q = quat_normalize(q);
    float siny = 2.0f * (q.w * q.y + q.x * q.z);
    float cosy = 1.0f - 2.0f * (q.x * q.x + q.y * q.y);
    return atan2f(siny, cosy);
}

static float wrap_pi_f(float rad)
{
    while (rad > IMU_PI_F) {
        rad -= 2.0f * IMU_PI_F;
    }
    while (rad < -IMU_PI_F) {
        rad += 2.0f * IMU_PI_F;
    }
    return rad;
}

static float one_euro_alpha(float cutoff_hz, float dt_s)
{
    if (cutoff_hz <= 0.0f || dt_s <= 0.0f) {
        return 1.0f;
    }
    float tau = 1.0f / (2.0f * IMU_PI_F * cutoff_hz);
    return 1.0f / (1.0f + tau / dt_s);
}

static QuatF quat_slerp(QuatF a, QuatF b, float t)
{
    if (t <= 0.0f) {
        return quat_normalize(a);
    }
    if (t >= 1.0f) {
        return quat_normalize(b);
    }
    float dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (dot < 0.0f) {
        b.x = -b.x;
        b.y = -b.y;
        b.z = -b.z;
        b.w = -b.w;
        dot = -dot;
    }
    if (dot > 0.9995f) {
        QuatF r = {
            a.x + t * (b.x - a.x),
            a.y + t * (b.y - a.y),
            a.z + t * (b.z - a.z),
            a.w + t * (b.w - a.w),
        };
        return quat_normalize(r);
    }
    if (dot > 1.0f) {
        dot = 1.0f;
    }
    float theta = acosf(dot);
    float sin_theta = sinf(theta);
    float w0 = sinf((1.0f - t) * theta) / sin_theta;
    float w1 = sinf(t * theta) / sin_theta;
    QuatF r = {
        w0 * a.x + w1 * b.x,
        w0 * a.y + w1 * b.y,
        w0 * a.z + w1 * b.z,
        w0 * a.w + w1 * b.w,
    };
    return quat_normalize(r);
}

static uint64_t monotonic_now_ns(void)
{
#ifdef _WIN32
    LARGE_INTEGER freq, counter;
    if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0 ||
        !QueryPerformanceCounter(&counter)) {
        return 0u;
    }
    return (uint64_t)((double)counter.QuadPart * (1e9 / (double)freq.QuadPart));
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

/* ============================================================================
 * Generic HID Endpoint Matching (aligned with box/linux/src/hid_imu.rs)
 * ============================================================================ */

bool lume_direct_imu_match_hid_interfaces(const LumeHidInterfaceDesc* interfaces,
                                          size_t count,
                                          LumeHidImuMatch* out_match)
{
    if (interfaces == NULL || count < 2u || out_match == NULL) {
        return false;
    }
    bool has_imu = false;
    bool has_cmd = false;
    uint8_t imu_id = 0u;
    uint8_t cmd_id = 0u;
    LumeHidImuMatch found;
    memset(&found, 0, sizeof(found));

    for (size_t i = 0; i < count; ++i) {
        const LumeHidInterfaceDesc* iface = &interfaces[i];
        if (iface->interface_class != LUME_USB_CLASS_HID ||
            iface->interface_subclass != 0u ||
            iface->interface_protocol != 0u) {
            continue;
        }
        size_t ep_count = iface->endpoint_count;
        if (ep_count > LUME_HID_MAX_ENDPOINTS) {
            ep_count = LUME_HID_MAX_ENDPOINTS;
        }

        if (!has_imu && (!has_cmd || cmd_id != iface->id)) {
            for (size_t e = 0; e < ep_count; ++e) {
                const LumeHidEndpointDesc* ep = &iface->endpoints[e];
                if (ep->direction == LUME_USB_DIR_IN &&
                    ep->transfer_type == LUME_USB_ENDPOINT_XFER_INT &&
                    ep->max_packet_size == LUME_HID_IMU_PACKET_SIZE &&
                    ep->interval >= LUME_HID_IMU_MIN_INTERVAL_MS &&
                    ep->interval <= LUME_HID_IMU_MAX_INTERVAL_MS) {
                    has_imu = true;
                    imu_id = iface->id;
                    found.imu_interface_index = iface->index;
                    found.imu_in_endpoint_index = e;
                    break;
                }
            }
            if (has_imu && imu_id == iface->id && found.imu_interface_index == iface->index) {
                continue;
            }
        }

        if (!has_cmd && (!has_imu || (found.imu_interface_index != iface->index && imu_id != iface->id))) {
            bool found_in = false;
            bool found_out = false;
            size_t in_idx = 0u;
            size_t out_idx = 0u;
            for (size_t e = 0; e < ep_count; ++e) {
                const LumeHidEndpointDesc* ep = &iface->endpoints[e];
                if (ep->transfer_type != LUME_USB_ENDPOINT_XFER_INT ||
                    ep->max_packet_size != LUME_HID_CMD_PACKET_SIZE) {
                    continue;
                }
                if (!found_in && ep->direction == LUME_USB_DIR_IN) {
                    found_in = true;
                    in_idx = e;
                } else if (!found_out && ep->direction == LUME_USB_DIR_OUT) {
                    found_out = true;
                    out_idx = e;
                }
            }
            if (found_in && found_out) {
                has_cmd = true;
                cmd_id = iface->id;
                found.cmd_interface_index = iface->index;
                found.cmd_in_endpoint_index = in_idx;
                found.cmd_out_endpoint_index = out_idx;
            }
        }
    }

    if (!has_imu || !has_cmd) {
        return false;
    }
    *out_match = found;
    return true;
}

/* ============================================================================
 * Profile Defaults, Validation & Parser (JSON + key=value)
 * ============================================================================ */

void lume_direct_imu_profile_default(LumeDirectImuProfile* out_profile)
{
    if (out_profile == NULL) {
        return;
    }
    memset(out_profile, 0, sizeof(*out_profile));
    /* Generic 50-byte AGM HID layout aligned with box/linux/src/hid_imu.rs. */
    out_profile->report_id = 0x02u;
    out_profile->packet_bytes = 50u;
    out_profile->sample_rate_hz = LUME_IMU_DEFAULT_RATE_HZ;
    out_profile->byte_order = LUME_IMU_ENDIAN_LITTLE;
    out_profile->value_encoding = LUME_IMU_ENCODING_F32;
    out_profile->accel_offset = 9u;
    out_profile->accel_scale = IMU_GRAVITY_MPS2;
    out_profile->gyro_offset = 21u;
    out_profile->gyro_scale = IMU_DEG_TO_RAD_F;
    out_profile->timestamp_offset = 45u;
    out_profile->timestamp_tick_ns = 1000u; /* 1 us ticks */
    /* ENU (+X right, +Y fwd, +Z up) -> Head RUB (+X right, +Y up, +Z back): (sx, sz, -sy) */
    out_profile->axis_map[0] = 0u;
    out_profile->axis_map[1] = 2u;
    out_profile->axis_map[2] = 1u;
    out_profile->axis_sign[0] = 1;
    out_profile->axis_sign[1] = 1;
    out_profile->axis_sign[2] = -1;
    out_profile->checksum_mode = LUME_IMU_CHECKSUM_SUM8;
    out_profile->checksum_offset = 49u;
    out_profile->report_format = LUME_IMU_FORMAT_ACCEL_GYRO;
    out_profile->quat_offset = 4u;
    out_profile->quat_order = LUME_IMU_QUAT_WXYZ;
    out_profile->quat_scale = IMU_DEFAULT_QUAT_Q30_SCALE;
    out_profile->quat_norm_tol = IMU_DEFAULT_QUAT_NORM_TOL;
    out_profile->stall_reopen_ns = LUME_IMU_DEFAULT_STALL_REOPEN_NS;
    out_profile->enable_quat_drift_absorber = false;
    out_profile->drift_absorb_rate_rad_s = IMU_DEFAULT_DRIFT_ABSORB_RATE_RAD_S;
    out_profile->drift_absorb_window_s = IMU_DEFAULT_DRIFT_ABSORB_WINDOW_S;
    out_profile->enable_one_euro_filter = false;
    out_profile->one_euro_min_cutoff_hz = IMU_DEFAULT_ONE_EURO_MIN_CUTOFF_HZ;
    out_profile->one_euro_beta = IMU_DEFAULT_ONE_EURO_BETA;
    out_profile->one_euro_d_cutoff_hz = IMU_DEFAULT_ONE_EURO_D_CUTOFF_HZ;
}

LumeImuStatus lume_direct_imu_profile_validate(const LumeDirectImuProfile* p)
{
    if (p == NULL) {
        return LUME_IMU_ERR_INVALID_ARG;
    }
    if (p->sample_rate_hz < LUME_IMU_MIN_RATE_HZ || p->sample_rate_hz > LUME_IMU_MAX_RATE_HZ) {
        return LUME_IMU_ERR_INVALID_PROFILE;
    }
    if (p->packet_bytes < 16u || p->packet_bytes > LUME_IMU_MAX_PACKET_BYTES) {
        return LUME_IMU_ERR_INVALID_PROFILE;
    }
    if (p->byte_order != LUME_IMU_ENDIAN_LITTLE && p->byte_order != LUME_IMU_ENDIAN_BIG) {
        return LUME_IMU_ERR_INVALID_PROFILE;
    }
    if (p->report_format == LUME_IMU_FORMAT_ACCEL_GYRO) {
        size_t vec_bytes = 0u;
        if (p->value_encoding == LUME_IMU_ENCODING_F32) {
            vec_bytes = 12u;
        } else if (p->value_encoding == LUME_IMU_ENCODING_I16) {
            vec_bytes = 6u;
        } else {
            return LUME_IMU_ERR_INVALID_PROFILE;
        }
        if (p->accel_offset < 1u || p->gyro_offset < 1u ||
            (size_t)p->accel_offset + vec_bytes > p->packet_bytes ||
            (size_t)p->gyro_offset + vec_bytes > p->packet_bytes) {
            return LUME_IMU_ERR_INVALID_PROFILE;
        }
        if (!isfinite(p->accel_scale) || p->accel_scale <= 0.0f ||
            !isfinite(p->gyro_scale) || p->gyro_scale <= 0.0f) {
            return LUME_IMU_ERR_INVALID_PROFILE;
        }
    } else if (p->report_format == LUME_IMU_FORMAT_QUAT_Q30) {
        if (p->quat_order != LUME_IMU_QUAT_WXYZ && p->quat_order != LUME_IMU_QUAT_XYZW) {
            return LUME_IMU_ERR_INVALID_PROFILE;
        }
        if (p->quat_offset < 1u || (size_t)p->quat_offset + 16u > p->packet_bytes) {
            return LUME_IMU_ERR_INVALID_PROFILE;
        }
        if (!isfinite(p->quat_scale) || p->quat_scale <= 0.0f ||
            !isfinite(p->quat_norm_tol) || p->quat_norm_tol <= 0.0f || p->quat_norm_tol > 0.5f) {
            return LUME_IMU_ERR_INVALID_PROFILE;
        }
    } else {
        return LUME_IMU_ERR_INVALID_PROFILE;
    }
    if (p->timestamp_offset != 0u &&
        ((size_t)p->timestamp_offset + 4u > p->packet_bytes || p->timestamp_tick_ns == 0u)) {
        return LUME_IMU_ERR_INVALID_PROFILE;
    }
    if (p->enable_quat_drift_absorber) {
        if (!isfinite(p->drift_absorb_rate_rad_s) || p->drift_absorb_rate_rad_s <= 0.0f ||
            p->drift_absorb_rate_rad_s > 0.5f ||
            !isfinite(p->drift_absorb_window_s) || p->drift_absorb_window_s < 0.01f ||
            p->drift_absorb_window_s > 10.0f) {
            return LUME_IMU_ERR_INVALID_PROFILE;
        }
    }
    if (p->enable_one_euro_filter) {
        if (!isfinite(p->one_euro_min_cutoff_hz) || p->one_euro_min_cutoff_hz <= 0.0f ||
            !isfinite(p->one_euro_beta) || p->one_euro_beta < 0.0f ||
            !isfinite(p->one_euro_d_cutoff_hz) || p->one_euro_d_cutoff_hz <= 0.0f) {
            return LUME_IMU_ERR_INVALID_PROFILE;
        }
    }
    bool seen[3] = {false, false, false};
    for (int i = 0; i < 3; ++i) {
        if (p->axis_map[i] > 2u || seen[p->axis_map[i]]) {
            return LUME_IMU_ERR_INVALID_PROFILE;
        }
        seen[p->axis_map[i]] = true;
        if (p->axis_sign[i] != 1 && p->axis_sign[i] != -1) {
            return LUME_IMU_ERR_INVALID_PROFILE;
        }
    }
    if (p->checksum_mode != LUME_IMU_CHECKSUM_NONE &&
        p->checksum_mode != LUME_IMU_CHECKSUM_SUM8 &&
        p->checksum_mode != LUME_IMU_CHECKSUM_XOR8) {
        return LUME_IMU_ERR_INVALID_PROFILE;
    }
    if (p->checksum_mode != LUME_IMU_CHECKSUM_NONE &&
        (p->checksum_offset < 1u || p->checksum_offset >= p->packet_bytes)) {
        return LUME_IMU_ERR_INVALID_PROFILE;
    }
    return LUME_IMU_OK;
}

static void trim_token(const char** s, size_t* len)
{
    while (*len > 0u && isspace((unsigned char)(*s)[0])) {
        (*s)++;
        (*len)--;
    }
    while (*len > 0u && isspace((unsigned char)(*s)[*len - 1u])) {
        (*len)--;
    }
    if (*len >= 2u && (*s)[0] == '"' && (*s)[*len - 1u] == '"') {
        (*s)++;
        *len -= 2u;
    }
}

static bool parse_u32_strict(const char* s, uint32_t max_val, uint32_t* out)
{
    if (s == NULL || s[0] == '\0' || s[0] == '-' || s[0] == '+' || isspace((unsigned char)s[0])) {
        return false;
    }
    errno = 0;
    char* end = NULL;
    unsigned long v = strtoul(s, &end, 0);
    if (end == s || *end != '\0' || errno == ERANGE || v > (unsigned long)max_val) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

static bool parse_float_strict(const char* s, float* out)
{
    if (s == NULL || s[0] == '\0' || isspace((unsigned char)s[0])) {
        return false;
    }
    errno = 0;
    char* end = NULL;
    float v = strtof(s, &end);
    if (end == s || *end != '\0' || errno == ERANGE || !isfinite(v)) {
        return false;
    }
    *out = v;
    return true;
}

static bool parse_bool_strict(const char* s, bool* out)
{
    if (s == NULL) {
        return false;
    }
    if (strcmp(s, "true") == 0 || strcmp(s, "1") == 0) {
        *out = true;
        return true;
    }
    if (strcmp(s, "false") == 0 || strcmp(s, "0") == 0) {
        *out = false;
        return true;
    }
    return false;
}

static bool parse_u64_strict(const char* s, uint64_t* out)
{
    if (s == NULL || s[0] == '\0' || s[0] == '-' || s[0] == '+' || isspace((unsigned char)s[0])) {
        return false;
    }
    errno = 0;
    char* end = NULL;
    unsigned long long v = strtoull(s, &end, 0);
    if (end == s || *end != '\0' || errno == ERANGE) {
        return false;
    }
    *out = (uint64_t)v;
    return true;
}

static bool parse_int_triple(const char* val, size_t len, int out[3])
{
    char buf[64];
    if (len == 0u || len >= sizeof(buf)) {
        return false;
    }
    memcpy(buf, val, len);
    buf[len] = '\0';
    char* p = buf;
    if (*p == '[') {
        ++p;
    }
    for (int i = 0; i < 3; ++i) {
        while (*p != '\0' && (isspace((unsigned char)*p) || *p == ',')) {
            ++p;
        }
        errno = 0;
        char* end = NULL;
        long v = strtol(p, &end, 10);
        if (end == p || errno == ERANGE || v < (long)INT_MIN || v > (long)INT_MAX) {
            return false;
        }
        out[i] = (int)v;
        p = end;
    }
    while (*p != '\0' && (isspace((unsigned char)*p) || *p == ']')) {
        ++p;
    }
    return *p == '\0';
}

static bool apply_profile_kv(LumeDirectImuProfile* p,
                             const char* key,
                             size_t key_len,
                             const char* val,
                             size_t val_len)
{
    trim_token(&key, &key_len);
    trim_token(&val, &val_len);
    if (key_len == 0u || val_len == 0u || key_len >= 48u || val_len >= 64u) {
        return false;
    }
    char kbuf[48];
    char vbuf[64];
    memcpy(kbuf, key, key_len);
    kbuf[key_len] = '\0';
    memcpy(vbuf, val, val_len);
    vbuf[val_len] = '\0';

    uint32_t u32 = 0u;
    float f32 = 0.0f;
    if (strcmp(kbuf, "report_id") == 0) {
        if (!parse_u32_strict(vbuf, 255u, &u32)) return false;
        p->report_id = (uint8_t)u32;
        return true;
    }
    if (strcmp(kbuf, "packet_bytes") == 0) {
        if (!parse_u32_strict(vbuf, 65535u, &u32)) return false;
        p->packet_bytes = (uint16_t)u32;
        return true;
    }
    if (strcmp(kbuf, "sample_rate_hz") == 0) {
        if (!parse_u32_strict(vbuf, 65535u, &u32)) return false;
        p->sample_rate_hz = (uint16_t)u32;
        return true;
    }
    if (strcmp(kbuf, "byte_order") == 0) {
        if (strcmp(vbuf, "little") == 0 || strcmp(vbuf, "le") == 0) {
            p->byte_order = LUME_IMU_ENDIAN_LITTLE;
            return true;
        }
        if (strcmp(vbuf, "big") == 0 || strcmp(vbuf, "be") == 0) {
            p->byte_order = LUME_IMU_ENDIAN_BIG;
            return true;
        }
        return false;
    }
    if (strcmp(kbuf, "value_encoding") == 0) {
        if (strcmp(vbuf, "f32") == 0 || strcmp(vbuf, "float32") == 0) {
            p->value_encoding = LUME_IMU_ENCODING_F32;
            return true;
        }
        if (strcmp(vbuf, "i16") == 0 || strcmp(vbuf, "int16") == 0) {
            p->value_encoding = LUME_IMU_ENCODING_I16;
            return true;
        }
        return false;
    }
    if (strcmp(kbuf, "accel_offset") == 0) {
        if (!parse_u32_strict(vbuf, 65535u, &u32)) return false;
        p->accel_offset = (uint16_t)u32;
        return true;
    }
    if (strcmp(kbuf, "accel_scale") == 0) {
        if (!parse_float_strict(vbuf, &f32)) return false;
        p->accel_scale = f32;
        return true;
    }
    if (strcmp(kbuf, "gyro_offset") == 0) {
        if (!parse_u32_strict(vbuf, 65535u, &u32)) return false;
        p->gyro_offset = (uint16_t)u32;
        return true;
    }
    if (strcmp(kbuf, "gyro_scale") == 0) {
        if (!parse_float_strict(vbuf, &f32)) return false;
        p->gyro_scale = f32;
        return true;
    }
    if (strcmp(kbuf, "timestamp_offset") == 0) {
        if (!parse_u32_strict(vbuf, 65535u, &u32)) return false;
        p->timestamp_offset = (uint16_t)u32;
        return true;
    }
    if (strcmp(kbuf, "timestamp_tick_ns") == 0) {
        if (!parse_u32_strict(vbuf, 0xFFFFFFFFu, &u32)) return false;
        p->timestamp_tick_ns = u32;
        return true;
    }
    if (strcmp(kbuf, "axis_map") == 0) {
        int tmp[3] = {0, 0, 0};
        if (!parse_int_triple(vbuf, val_len, tmp)) return false;
        for (int i = 0; i < 3; ++i) {
            if (tmp[i] < 0 || tmp[i] > 2) return false;
            p->axis_map[i] = (uint8_t)tmp[i];
        }
        return true;
    }
    if (strcmp(kbuf, "axis_sign") == 0) {
        int tmp[3] = {0, 0, 0};
        if (!parse_int_triple(vbuf, val_len, tmp)) return false;
        for (int i = 0; i < 3; ++i) {
            if (tmp[i] != 1 && tmp[i] != -1) return false;
            p->axis_sign[i] = (int8_t)tmp[i];
        }
        return true;
    }
    if (strcmp(kbuf, "checksum_mode") == 0) {
        if (strcmp(vbuf, "none") == 0) {
            p->checksum_mode = LUME_IMU_CHECKSUM_NONE;
            return true;
        }
        if (strcmp(vbuf, "sum8") == 0) {
            p->checksum_mode = LUME_IMU_CHECKSUM_SUM8;
            return true;
        }
        if (strcmp(vbuf, "xor8") == 0) {
            p->checksum_mode = LUME_IMU_CHECKSUM_XOR8;
            return true;
        }
        return false;
    }
    if (strcmp(kbuf, "checksum_offset") == 0) {
        if (!parse_u32_strict(vbuf, 65535u, &u32)) return false;
        p->checksum_offset = (uint16_t)u32;
        return true;
    }
    if (strcmp(kbuf, "report_format") == 0) {
        if (strcmp(vbuf, "accel_gyro") == 0) {
            p->report_format = LUME_IMU_FORMAT_ACCEL_GYRO;
            return true;
        }
        if (strcmp(vbuf, "quat_q30") == 0) {
            p->report_format = LUME_IMU_FORMAT_QUAT_Q30;
            return true;
        }
        return false;
    }
    if (strcmp(kbuf, "quat_offset") == 0) {
        if (!parse_u32_strict(vbuf, 65535u, &u32)) return false;
        p->quat_offset = (uint16_t)u32;
        return true;
    }
    if (strcmp(kbuf, "quat_order") == 0) {
        if (strcmp(vbuf, "wxyz") == 0) {
            p->quat_order = LUME_IMU_QUAT_WXYZ;
            return true;
        }
        if (strcmp(vbuf, "xyzw") == 0) {
            p->quat_order = LUME_IMU_QUAT_XYZW;
            return true;
        }
        return false;
    }
    if (strcmp(kbuf, "quat_scale") == 0) {
        if (!parse_float_strict(vbuf, &f32)) return false;
        p->quat_scale = f32;
        return true;
    }
    if (strcmp(kbuf, "quat_norm_tol") == 0) {
        if (!parse_float_strict(vbuf, &f32)) return false;
        p->quat_norm_tol = f32;
        return true;
    }
    if (strcmp(kbuf, "stall_reopen_ms") == 0) {
        uint64_t ms = 0u;
        if (!parse_u64_strict(vbuf, &ms) || ms > UINT64_MAX / 1000000ull) return false;
        p->stall_reopen_ns = ms * 1000000ull;
        return true;
    }
    if (strcmp(kbuf, "stall_reopen_ns") == 0) {
        uint64_t ns = 0u;
        if (!parse_u64_strict(vbuf, &ns)) return false;
        p->stall_reopen_ns = ns;
        return true;
    }
    if (strcmp(kbuf, "enable_quat_drift_absorber") == 0) {
        bool b = false;
        if (!parse_bool_strict(vbuf, &b)) return false;
        p->enable_quat_drift_absorber = b;
        return true;
    }
    if (strcmp(kbuf, "drift_absorb_rate_rad_s") == 0) {
        if (!parse_float_strict(vbuf, &f32)) return false;
        p->drift_absorb_rate_rad_s = f32;
        return true;
    }
    if (strcmp(kbuf, "drift_absorb_window_s") == 0) {
        if (!parse_float_strict(vbuf, &f32)) return false;
        p->drift_absorb_window_s = f32;
        return true;
    }
    if (strcmp(kbuf, "enable_one_euro_filter") == 0) {
        bool b = false;
        if (!parse_bool_strict(vbuf, &b)) return false;
        p->enable_one_euro_filter = b;
        return true;
    }
    if (strcmp(kbuf, "one_euro_min_cutoff_hz") == 0) {
        if (!parse_float_strict(vbuf, &f32)) return false;
        p->one_euro_min_cutoff_hz = f32;
        return true;
    }
    if (strcmp(kbuf, "one_euro_beta") == 0) {
        if (!parse_float_strict(vbuf, &f32)) return false;
        p->one_euro_beta = f32;
        return true;
    }
    if (strcmp(kbuf, "one_euro_d_cutoff_hz") == 0) {
        if (!parse_float_strict(vbuf, &f32)) return false;
        p->one_euro_d_cutoff_hz = f32;
        return true;
    }
    return false;
}

LumeImuStatus lume_direct_imu_profile_parse(const char* text,
                                            size_t len,
                                            LumeDirectImuProfile* out_profile)
{
    if (text == NULL || len == 0u || len > LUME_IMU_MAX_PROFILE_BYTES || out_profile == NULL) {
        return LUME_IMU_ERR_INVALID_ARG;
    }
    LumeDirectImuProfile p;
    lume_direct_imu_profile_default(&p);

    /* Trim outer whitespace to detect JSON object vs key=value text. */
    size_t start = 0u;
    size_t end = len;
    while (start < end && isspace((unsigned char)text[start])) {
        start++;
    }
    while (end > start && isspace((unsigned char)text[end - 1u])) {
        end--;
    }
    if (start == end) {
        return LUME_IMU_ERR_INVALID_PROFILE;
    }

    if (text[start] == '{') {
        if (text[end - 1u] != '}') {
            return LUME_IMU_ERR_INVALID_PROFILE;
        }
        size_t pos = start + 1u;
        size_t limit = end - 1u;
        while (pos < limit) {
            while (pos < limit && (isspace((unsigned char)text[pos]) || text[pos] == ',')) {
                pos++;
            }
            if (pos >= limit) {
                break;
            }
            size_t colon = pos;
            bool in_str = false;
            while (colon < limit) {
                if (text[colon] == '"') {
                    in_str = !in_str;
                } else if (!in_str && text[colon] == ':') {
                    break;
                }
                colon++;
            }
            if (colon >= limit) {
                return LUME_IMU_ERR_INVALID_PROFILE;
            }
            size_t val_start = colon + 1u;
            size_t val_end = val_start;
            int bracket_depth = 0;
            in_str = false;
            while (val_end < limit) {
                char c = text[val_end];
                if (c == '"') {
                    in_str = !in_str;
                } else if (!in_str) {
                    if (c == '[') bracket_depth++;
                    else if (c == ']') bracket_depth--;
                    else if (c == ',' && bracket_depth == 0) break;
                }
                val_end++;
            }
            if (in_str || bracket_depth != 0) {
                return LUME_IMU_ERR_INVALID_PROFILE;
            }
            if (!apply_profile_kv(&p, text + pos, colon - pos, text + val_start, val_end - val_start)) {
                return LUME_IMU_ERR_INVALID_PROFILE;
            }
            pos = (val_end < limit) ? (val_end + 1u) : limit;
        }
    } else {
        size_t pos = start;
        while (pos < end) {
            size_t line_end = pos;
            while (line_end < end && text[line_end] != '\n') {
                line_end++;
            }
            const char* line = text + pos;
            size_t line_len = line_end - pos;
            while (line_len > 0u && isspace((unsigned char)line[0])) {
                line++;
                line_len--;
            }
            while (line_len > 0u && isspace((unsigned char)line[line_len - 1u])) {
                line_len--;
            }
            if (line_len > 0u && line[0] != '#') {
                const char* eq = (const char*)memchr(line, '=', line_len);
                if (eq == NULL) {
                    return LUME_IMU_ERR_INVALID_PROFILE;
                }
                size_t klen = (size_t)(eq - line);
                size_t vlen = line_len - klen - 1u;
                if (!apply_profile_kv(&p, line, klen, eq + 1, vlen)) {
                    return LUME_IMU_ERR_INVALID_PROFILE;
                }
            }
            pos = (line_end < end) ? (line_end + 1u) : end;
        }
    }

    LumeImuStatus vst = lume_direct_imu_profile_validate(&p);
    if (vst != LUME_IMU_OK) {
        return vst;
    }
    *out_profile = p;
    return LUME_IMU_OK;
}

/* ============================================================================
 * Report Encoding / Decoding Helpers
 * ============================================================================ */

static uint16_t read_u16_bo(const uint8_t* b, LumeImuByteOrder bo)
{
    if (bo == LUME_IMU_ENDIAN_LITTLE) {
        return (uint16_t)((uint16_t)b[0] | ((uint16_t)b[1] << 8));
    }
    return (uint16_t)(((uint16_t)b[0] << 8) | (uint16_t)b[1]);
}

static uint32_t read_u32_bo(const uint8_t* b, LumeImuByteOrder bo)
{
    if (bo == LUME_IMU_ENDIAN_LITTLE) {
        return (uint32_t)b[0] |
               ((uint32_t)b[1] << 8) |
               ((uint32_t)b[2] << 16) |
               ((uint32_t)b[3] << 24);
    }
    return ((uint32_t)b[0] << 24) |
           ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] << 8) |
           (uint32_t)b[3];
}

static float read_f32_bo(const uint8_t* b, LumeImuByteOrder bo)
{
    uint32_t bits = read_u32_bo(b, bo);
    float val = 0.0f;
    memcpy(&val, &bits, sizeof(val));
    return val;
}

static void write_u16_bo(uint8_t* b, uint16_t v, LumeImuByteOrder bo)
{
    if (bo == LUME_IMU_ENDIAN_LITTLE) {
        b[0] = (uint8_t)(v & 0xFFu);
        b[1] = (uint8_t)((v >> 8) & 0xFFu);
    } else {
        b[0] = (uint8_t)((v >> 8) & 0xFFu);
        b[1] = (uint8_t)(v & 0xFFu);
    }
}

static void write_u32_bo(uint8_t* b, uint32_t v, LumeImuByteOrder bo)
{
    if (bo == LUME_IMU_ENDIAN_LITTLE) {
        b[0] = (uint8_t)(v & 0xFFu);
        b[1] = (uint8_t)((v >> 8) & 0xFFu);
        b[2] = (uint8_t)((v >> 16) & 0xFFu);
        b[3] = (uint8_t)((v >> 24) & 0xFFu);
    } else {
        b[0] = (uint8_t)((v >> 24) & 0xFFu);
        b[1] = (uint8_t)((v >> 16) & 0xFFu);
        b[2] = (uint8_t)((v >> 8) & 0xFFu);
        b[3] = (uint8_t)(v & 0xFFu);
    }
}

static void write_f32_bo(uint8_t* b, float val, LumeImuByteOrder bo)
{
    uint32_t bits = 0u;
    memcpy(&bits, &val, sizeof(bits));
    write_u32_bo(b, bits, bo);
}

static uint8_t compute_checksum(const uint8_t* data, size_t len, uint16_t skip_idx, LumeImuChecksumMode mode)
{
    uint8_t acc = 0u;
    for (size_t i = 0; i < len; ++i) {
        if (i == skip_idx) {
            continue;
        }
        if (mode == LUME_IMU_CHECKSUM_SUM8) {
            acc = (uint8_t)(acc + data[i]);
        } else if (mode == LUME_IMU_CHECKSUM_XOR8) {
            acc ^= data[i];
        }
    }
    return acc;
}

LumeImuStatus lume_direct_imu_encode_report(const LumeDirectImuProfile* profile,
                                            const float accel_sensor[3],
                                            const float gyro_sensor[3],
                                            uint32_t raw_ts,
                                            uint8_t* out_buf,
                                            size_t buf_cap,
                                            size_t* out_len)
{
    if (profile == NULL || accel_sensor == NULL || gyro_sensor == NULL || out_buf == NULL) {
        return LUME_IMU_ERR_INVALID_ARG;
    }
    if (profile->report_format != LUME_IMU_FORMAT_ACCEL_GYRO) {
        return LUME_IMU_ERR_INVALID_PROFILE;
    }
    LumeImuStatus vst = lume_direct_imu_profile_validate(profile);
    if (vst != LUME_IMU_OK) {
        return vst;
    }
    if (buf_cap < profile->packet_bytes) {
        return LUME_IMU_ERR_INVALID_ARG;
    }
    memset(out_buf, 0, profile->packet_bytes);
    out_buf[0] = profile->report_id;

    if (profile->value_encoding == LUME_IMU_ENCODING_F32) {
        for (int i = 0; i < 3; ++i) {
            write_f32_bo(out_buf + profile->accel_offset + (size_t)i * 4u, accel_sensor[i], profile->byte_order);
            write_f32_bo(out_buf + profile->gyro_offset + (size_t)i * 4u, gyro_sensor[i], profile->byte_order);
        }
    } else {
        for (int i = 0; i < 3; ++i) {
            if (!isfinite(accel_sensor[i]) || !isfinite(gyro_sensor[i])) {
                return LUME_IMU_ERR_INVALID_ARG;
            }
            float af = accel_sensor[i];
            float gf = gyro_sensor[i];
            if (af < -32768.0f) af = -32768.0f;
            if (af > 32767.0f) af = 32767.0f;
            if (gf < -32768.0f) gf = -32768.0f;
            if (gf > 32767.0f) gf = 32767.0f;
            int16_t a = (int16_t)llroundf(af);
            int16_t g = (int16_t)llroundf(gf);
            write_u16_bo(out_buf + profile->accel_offset + (size_t)i * 2u, (uint16_t)a, profile->byte_order);
            write_u16_bo(out_buf + profile->gyro_offset + (size_t)i * 2u, (uint16_t)g, profile->byte_order);
        }
    }
    if (profile->timestamp_offset != 0u) {
        write_u32_bo(out_buf + profile->timestamp_offset, raw_ts, profile->byte_order);
    }
    if (profile->checksum_mode != LUME_IMU_CHECKSUM_NONE) {
        out_buf[profile->checksum_offset] = compute_checksum(
            out_buf, profile->packet_bytes, profile->checksum_offset, profile->checksum_mode);
    }
    if (out_len != NULL) {
        *out_len = profile->packet_bytes;
    }
    return LUME_IMU_OK;
}

LumeImuStatus lume_direct_imu_encode_quat_q30_report(const LumeDirectImuProfile* profile,
                                                     const float quat_sensor_xyzw[4],
                                                     uint32_t raw_ts,
                                                     uint8_t* out_buf,
                                                     size_t buf_cap,
                                                     size_t* out_len)
{
    if (profile == NULL || quat_sensor_xyzw == NULL || out_buf == NULL) {
        return LUME_IMU_ERR_INVALID_ARG;
    }
    if (profile->report_format != LUME_IMU_FORMAT_QUAT_Q30) {
        return LUME_IMU_ERR_INVALID_PROFILE;
    }
    LumeImuStatus vst = lume_direct_imu_profile_validate(profile);
    if (vst != LUME_IMU_OK) {
        return vst;
    }
    if (buf_cap < profile->packet_bytes) {
        return LUME_IMU_ERR_INVALID_ARG;
    }
    memset(out_buf, 0, profile->packet_bytes);
    out_buf[0] = profile->report_id;

    float ordered[4];
    if (profile->quat_order == LUME_IMU_QUAT_WXYZ) {
        ordered[0] = quat_sensor_xyzw[3];
        ordered[1] = quat_sensor_xyzw[0];
        ordered[2] = quat_sensor_xyzw[1];
        ordered[3] = quat_sensor_xyzw[2];
    } else {
        ordered[0] = quat_sensor_xyzw[0];
        ordered[1] = quat_sensor_xyzw[1];
        ordered[2] = quat_sensor_xyzw[2];
        ordered[3] = quat_sensor_xyzw[3];
    }
    for (int i = 0; i < 4; ++i) {
        if (!isfinite(ordered[i])) {
            return LUME_IMU_ERR_INVALID_ARG;
        }
        double scaled = (double)ordered[i] * (double)profile->quat_scale;
        if (scaled < -2147483648.0) scaled = -2147483648.0;
        if (scaled > 2147483647.0) scaled = 2147483647.0;
        int32_t q30 = (int32_t)llround(scaled);
        write_u32_bo(out_buf + profile->quat_offset + (size_t)i * 4u, (uint32_t)q30, profile->byte_order);
    }
    if (profile->timestamp_offset != 0u) {
        write_u32_bo(out_buf + profile->timestamp_offset, raw_ts, profile->byte_order);
    }
    if (profile->checksum_mode != LUME_IMU_CHECKSUM_NONE) {
        out_buf[profile->checksum_offset] = compute_checksum(
            out_buf, profile->packet_bytes, profile->checksum_offset, profile->checksum_mode);
    }
    if (out_len != NULL) {
        *out_len = profile->packet_bytes;
    }
    return LUME_IMU_OK;
}

/* ============================================================================
 * Runtime Dynamic hidapi Loader (Windows LoadLibraryExA / macOS & Linux dlopen)
 * ============================================================================ */

typedef int (*hid_init_fn)(void);
typedef int (*hid_exit_fn)(void);
typedef void* (*hid_open_path_fn)(const char* path);
typedef int (*hid_read_timeout_fn)(void* dev, unsigned char* data, size_t length, int milliseconds);
typedef int (*hid_write_fn)(void* dev, const unsigned char* data, size_t length);
typedef void (*hid_close_fn)(void* dev);

struct LumeDirectHidapiHandle {
    void* lib;
    char lib_name[96];
    char device_path[256];
    void* device;
    hid_init_fn fn_init;
    hid_exit_fn fn_exit;
    hid_open_path_fn fn_open_path;
    hid_read_timeout_fn fn_read_timeout;
    hid_write_fn fn_write;
    hid_close_fn fn_close;
    bool initialized;
};

static void* load_hidapi_library(char out_name[96])
{
    out_name[0] = '\0';
#ifdef _WIN32
    HMODULE mod = LoadLibraryExA("hidapi.dll", NULL, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (mod != NULL) {
        snprintf(out_name, 96u, "hidapi.dll");
        return (void*)mod;
    }
    return NULL;
#elif defined(__APPLE__)
    static const char* const kMacCandidates[] = {
        "libhidapi.dylib",
        "/opt/homebrew/lib/libhidapi.dylib",
        "/usr/local/lib/libhidapi.dylib",
    };
    for (size_t i = 0; i < sizeof(kMacCandidates) / sizeof(kMacCandidates[0]); ++i) {
        void* h = dlopen(kMacCandidates[i], RTLD_LAZY | RTLD_LOCAL);
        if (h != NULL) {
            snprintf(out_name, 96u, "%s", kMacCandidates[i]);
            return h;
        }
    }
    return NULL;
#else
    static const char* const kLinuxCandidates[] = {
        "libhidapi-hidraw.so.0",
        "libhidapi-libusb.so.0",
        "libhidapi-hidraw.so",
        "libhidapi-libusb.so",
    };
    for (size_t i = 0; i < sizeof(kLinuxCandidates) / sizeof(kLinuxCandidates[0]); ++i) {
        void* h = dlopen(kLinuxCandidates[i], RTLD_LAZY | RTLD_LOCAL);
        if (h != NULL) {
            snprintf(out_name, 96u, "%s", kLinuxCandidates[i]);
            return h;
        }
    }
    return NULL;
#endif
}

static void* resolve_sym(void* lib, const char* name)
{
#ifdef _WIN32
    return (void*)GetProcAddress((HMODULE)lib, name);
#else
    return dlsym(lib, name);
#endif
}

static void close_lib(void* lib)
{
    if (lib == NULL) {
        return;
    }
#ifdef _WIN32
    FreeLibrary((HMODULE)lib);
#else
    dlclose(lib);
#endif
}

void lume_direct_hidapi_probe(LumeDirectHidapiProbe* out_probe)
{
    if (out_probe == NULL) {
        return;
    }
    memset(out_probe, 0, sizeof(*out_probe));
    void* lib = load_hidapi_library(out_probe->library_name);
    if (lib != NULL) {
        bool ok = resolve_sym(lib, "hid_init") != NULL &&
                  resolve_sym(lib, "hid_exit") != NULL &&
                  resolve_sym(lib, "hid_open_path") != NULL &&
                  resolve_sym(lib, "hid_read_timeout") != NULL &&
                  resolve_sym(lib, "hid_close") != NULL;
        out_probe->library_loaded = ok;
        if (!ok) {
            out_probe->library_name[0] = '\0';
        }
        close_lib(lib);
    }
}

static int hidapi_ops_open(void* ctx, const LumeDirectImuProfile* profile)
{
    (void)profile;
    LumeDirectHidapiHandle* h = (LumeDirectHidapiHandle*)ctx;
    if (h == NULL || h->fn_open_path == NULL) {
        return -1;
    }
    if (h->device != NULL && h->fn_close != NULL) {
        h->fn_close(h->device);
        h->device = NULL;
    }
    h->device = h->fn_open_path(h->device_path);
    return (h->device != NULL) ? 0 : -1;
}

static int hidapi_ops_read(void* ctx,
                           uint8_t* out_buf,
                           size_t buf_cap,
                           int timeout_ms,
                           size_t* out_len,
                           uint64_t* out_recv_ns)
{
    LumeDirectHidapiHandle* h = (LumeDirectHidapiHandle*)ctx;
    if (h == NULL || h->device == NULL || h->fn_read_timeout == NULL ||
        out_buf == NULL || buf_cap == 0u || out_len == NULL || out_recv_ns == NULL) {
        return -1;
    }
    int n = h->fn_read_timeout(h->device, out_buf, buf_cap, timeout_ms);
    if (n < 0) {
        return -1;
    }
    *out_len = (size_t)n;
    *out_recv_ns = monotonic_now_ns();
    return n;
}

static int hidapi_ops_write(void* ctx, const uint8_t* data, size_t len)
{
    LumeDirectHidapiHandle* h = (LumeDirectHidapiHandle*)ctx;
    if (h == NULL || h->device == NULL || h->fn_write == NULL) {
        return -1;
    }
    return (h->fn_write(h->device, data, len) >= 0) ? 0 : -1;
}

static void hidapi_ops_close(void* ctx)
{
    LumeDirectHidapiHandle* h = (LumeDirectHidapiHandle*)ctx;
    if (h != NULL && h->device != NULL && h->fn_close != NULL) {
        h->fn_close(h->device);
        h->device = NULL;
    }
}

LumeImuStatus lume_direct_hidapi_open_path(const char* device_path,
                                           LumeDirectHidapiHandle** out_handle,
                                           LumeDirectHidOps* out_ops)
{
    if (device_path == NULL || device_path[0] == '\0' || out_handle == NULL || out_ops == NULL) {
        return LUME_IMU_ERR_INVALID_ARG;
    }
    *out_handle = NULL;
    memset(out_ops, 0, sizeof(*out_ops));

    LumeDirectHidapiHandle* h = (LumeDirectHidapiHandle*)calloc(1u, sizeof(*h));
    if (h == NULL) {
        return LUME_IMU_ERR_OOM;
    }
    h->lib = load_hidapi_library(h->lib_name);
    if (h->lib == NULL) {
        free(h);
        return LUME_IMU_ERR_UNAVAILABLE;
    }
    void* p_init = resolve_sym(h->lib, "hid_init");
    void* p_exit = resolve_sym(h->lib, "hid_exit");
    void* p_open = resolve_sym(h->lib, "hid_open_path");
    void* p_read = resolve_sym(h->lib, "hid_read_timeout");
    void* p_write = resolve_sym(h->lib, "hid_write");
    void* p_close = resolve_sym(h->lib, "hid_close");
    memcpy(&h->fn_init, &p_init, sizeof(p_init));
    memcpy(&h->fn_exit, &p_exit, sizeof(p_exit));
    memcpy(&h->fn_open_path, &p_open, sizeof(p_open));
    memcpy(&h->fn_read_timeout, &p_read, sizeof(p_read));
    memcpy(&h->fn_write, &p_write, sizeof(p_write));
    memcpy(&h->fn_close, &p_close, sizeof(p_close));

    if (h->fn_init == NULL || h->fn_exit == NULL || h->fn_open_path == NULL ||
        h->fn_read_timeout == NULL || h->fn_close == NULL) {
        close_lib(h->lib);
        free(h);
        return LUME_IMU_ERR_UNAVAILABLE;
    }
    if (h->fn_init() != 0) {
        close_lib(h->lib);
        free(h);
        return LUME_IMU_ERR_UNAVAILABLE;
    }
    size_t path_len = strlen(device_path);
    if (path_len >= sizeof(h->device_path)) {
        h->fn_exit();
        close_lib(h->lib);
        free(h);
        return LUME_IMU_ERR_INVALID_ARG;
    }
    h->initialized = true;
    memcpy(h->device_path, device_path, path_len + 1u);

    out_ops->ctx = h;
    out_ops->open_device = hidapi_ops_open;
    out_ops->read_report = hidapi_ops_read;
    out_ops->write_report = hidapi_ops_write;
    out_ops->close_device = hidapi_ops_close;
    *out_handle = h;
    return LUME_IMU_OK;
}

void lume_direct_hidapi_destroy(LumeDirectHidapiHandle* handle)
{
    if (handle == NULL) {
        return;
    }
    hidapi_ops_close(handle);
    if (handle->initialized && handle->fn_exit != NULL) {
        handle->fn_exit();
    }
    close_lib(handle->lib);
    free(handle);
}

/* ============================================================================
 * 3DoF Mahony Fusion, Stationary Calibration, Prediction & Smooth Recenter
 * ============================================================================ */

struct LumeDirectImu {
    LumeDirectImuProfile profile;
    bool has_ops;
    LumeDirectHidOps ops;
    bool connected;

    QuatF raw_orientation;
    QuatF filtered_orientation;
    float integral_fb[3];

    /* Stationary zero-bias calibration (aligned with box/crates/pose DriftConfig) */
    float gyro_bias[3];
    float mean_gyro[3];
    bool has_mean_gyro;
    uint64_t stationary_accum_ns;
    bool is_stationary;

    /* Smooth <= 1 frame 3DoF recenter */
    QuatF recenter_offset;      /* Active offset applied: out = recenter_offset * raw */
    QuatF recenter_start;
    QuatF recenter_target;
    uint64_t recenter_start_ns;
    uint64_t recenter_duration_ns;
    bool recenter_active;
    bool recenter_ack_pending;

    /* Raw 32-bit sensor timestamp unwrap */
    bool has_raw_ts;
    uint32_t prev_raw_ts;
    uint64_t unwrapped_sensor_ns;

    /* Stalled-stream watchdog (monotonic ns of last received packet or connect). */
    uint64_t last_activity_ns;
    bool last_activity_is_monotonic;
    bool stream_restarted;

    /* Pre-fused quaternion stream differential angular velocity & optional yaw-drift absorber. */
    bool has_prev_quat;
    QuatF prev_raw_quat;
    bool drift_has_anchor;
    float drift_anchor_yaw;
    uint64_t drift_anchor_ts_ns;
    float drift_absorbed_yaw;

    /* Opt-in 1-Euro tangent-space orientation smoother. */
    bool one_euro_init;
    QuatF one_euro_quat;
    float one_euro_dx[3];

    /* Latest published Contract 2 sample */
    bool has_pose;
    LumePoseSample latest;

    LumeDirectImuStats stats;
};

LumeImuStatus lume_direct_imu_create(const LumeDirectImuProfile* profile,
                                     const LumeDirectHidOps* ops,
                                     LumeDirectImu** out_imu)
{
    if (out_imu == NULL) {
        return LUME_IMU_ERR_INVALID_ARG;
    }
    *out_imu = NULL;

    LumeDirectImuProfile cfg;
    if (profile != NULL) {
        cfg = *profile;
    } else {
        lume_direct_imu_profile_default(&cfg);
    }
    LumeImuStatus vst = lume_direct_imu_profile_validate(&cfg);
    if (vst != LUME_IMU_OK) {
        return vst;
    }

    LumeDirectImu* imu = (LumeDirectImu*)calloc(1u, sizeof(*imu));
    if (imu == NULL) {
        return LUME_IMU_ERR_OOM;
    }
    imu->profile = cfg;
    if (ops != NULL) {
        imu->has_ops = true;
        imu->ops = *ops;
    }
    imu->raw_orientation = quat_identity();
    imu->filtered_orientation = quat_identity();
    imu->recenter_offset = quat_identity();
    imu->recenter_start = quat_identity();
    imu->recenter_target = quat_identity();
    *out_imu = imu;
    return LUME_IMU_OK;
}

void lume_direct_imu_destroy(LumeDirectImu* imu)
{
    if (imu == NULL) {
        return;
    }
    if (imu->connected && imu->has_ops && imu->ops.close_device != NULL) {
        imu->ops.close_device(imu->ops.ctx);
    }
    free(imu);
}

LumeImuStatus lume_direct_imu_connect(LumeDirectImu* imu)
{
    if (imu == NULL) {
        return LUME_IMU_ERR_INVALID_ARG;
    }
    if (!imu->has_ops || imu->ops.open_device == NULL) {
        return LUME_IMU_ERR_UNAVAILABLE;
    }
    if (imu->ops.open_device(imu->ops.ctx, &imu->profile) != 0) {
        imu->connected = false;
        imu->stats.connected = false;
        return LUME_IMU_ERR_DISCONNECTED;
    }
    imu->connected = true;
    imu->stats.connected = true;
    imu->has_raw_ts = false;
    imu->has_prev_quat = false;
    imu->drift_has_anchor = false;
    imu->one_euro_init = false;
    imu->one_euro_dx[0] = 0.0f;
    imu->one_euro_dx[1] = 0.0f;
    imu->one_euro_dx[2] = 0.0f;
    imu->has_mean_gyro = false;
    imu->stationary_accum_ns = 0u;
    imu->is_stationary = false;
    imu->stream_restarted = imu->has_pose;
    imu->last_activity_ns = monotonic_now_ns();
    imu->last_activity_is_monotonic = (imu->last_activity_ns > 0u);
    return LUME_IMU_OK;
}

LumeImuStatus lume_direct_imu_reconnect(LumeDirectImu* imu)
{
    if (imu == NULL) {
        return LUME_IMU_ERR_INVALID_ARG;
    }
    if (!imu->has_ops || imu->ops.open_device == NULL) {
        return LUME_IMU_ERR_UNAVAILABLE;
    }
    if (imu->connected && imu->ops.close_device != NULL) {
        imu->ops.close_device(imu->ops.ctx);
        imu->connected = false;
        imu->stats.connected = false;
    }
    LumeImuStatus st = lume_direct_imu_connect(imu);
    if (st == LUME_IMU_OK) {
        imu->stats.reconnect_count += 1u;
    }
    return st;
}

LumeImuStatus lume_direct_imu_request_recenter(LumeDirectImu* imu,
                                               uint64_t now_ns,
                                               uint64_t duration_ns)
{
    if (imu == NULL) {
        return LUME_IMU_ERR_INVALID_ARG;
    }
    if (!imu->has_pose) {
        return LUME_IMU_ERR_NOT_READY;
    }
    if (duration_ns == 0u) {
        duration_ns = LUME_IMU_DEFAULT_RECENTER_NS;
    }
    if (duration_ns > LUME_IMU_MAX_RECENTER_NS) {
        duration_ns = LUME_IMU_MAX_RECENTER_NS;
    }
    if (now_ns < imu->latest.sensor_ts_ns) {
        now_ns = imu->latest.sensor_ts_ns;
    }

    /* Snap 1-Euro filter baseline to raw_orientation so post-turn filter lag stops
     * chasing old motion, while preserving t=0 published-pose continuity via recenter_start. */
    QuatF raw_q = quat_normalize(imu->raw_orientation);
    QuatF prev_out = quat_normalize(quat_mul(imu->recenter_offset, imu->filtered_orientation));
    QuatF raw_conj = quat_conjugate(raw_q);
    if (imu->profile.enable_one_euro_filter) {
        imu->one_euro_init = true;
        imu->one_euro_quat = raw_q;
        imu->one_euro_dx[0] = 0.0f;
        imu->one_euro_dx[1] = 0.0f;
        imu->one_euro_dx[2] = 0.0f;
    }
    imu->filtered_orientation = raw_q;
    imu->recenter_start = quat_normalize(quat_mul(prev_out, raw_conj));
    imu->recenter_target = raw_conj;
    imu->recenter_start_ns = now_ns;
    imu->recenter_duration_ns = duration_ns;
    imu->recenter_active = true;
    imu->recenter_ack_pending = true;
    return LUME_IMU_OK;
}

static QuatF apply_one_euro_quat(LumeDirectImu* imu, QuatF raw_q, float dt_s)
{
    if (!imu->profile.enable_one_euro_filter) {
        return raw_q;
    }
    if (!imu->one_euro_init || dt_s <= 0.0f) {
        imu->one_euro_init = true;
        imu->one_euro_quat = raw_q;
        imu->one_euro_dx[0] = 0.0f;
        imu->one_euro_dx[1] = 0.0f;
        imu->one_euro_dx[2] = 0.0f;
        return raw_q;
    }
    QuatF prev = imu->one_euro_quat;
    if (prev.x * raw_q.x + prev.y * raw_q.y + prev.z * raw_q.z + prev.w * raw_q.w < 0.0f) {
        raw_q.x = -raw_q.x;
        raw_q.y = -raw_q.y;
        raw_q.z = -raw_q.z;
        raw_q.w = -raw_q.w;
    }
    float err[3];
    quat_to_rotvec(quat_mul(quat_conjugate(prev), raw_q), err);
    float a_d = one_euro_alpha(imu->profile.one_euro_d_cutoff_hz, dt_s);
    float speed_sq = 0.0f;
    for (int i = 0; i < 3; ++i) {
        float d_raw = err[i] / dt_s;
        imu->one_euro_dx[i] = a_d * d_raw + (1.0f - a_d) * imu->one_euro_dx[i];
        speed_sq += imu->one_euro_dx[i] * imu->one_euro_dx[i];
    }
    float speed_deg_s = sqrtf(speed_sq) * IMU_RAD_TO_DEG_F;
    float cutoff = imu->profile.one_euro_min_cutoff_hz + imu->profile.one_euro_beta * speed_deg_s;
    float a = one_euro_alpha(cutoff, dt_s);
    QuatF out = quat_normalize(quat_mul(prev, quat_from_rotvec(a * err[0], a * err[1], a * err[2])));
    imu->one_euro_quat = out;
    return out;
}

static void publish_pose(LumeDirectImu* imu,
                         uint64_t sensor_ts_ns,
                         float dt_s,
                         const float omega[3],
                         bool stationary,
                         LumePoseSample* out_pose)
{
    uint32_t flags = stationary ? LUME_POSE_FLAG_STATIONARY : 0u;
    if (imu->recenter_active) {
        float t = 1.0f;
        if (imu->recenter_duration_ns > 0u && sensor_ts_ns > imu->recenter_start_ns) {
            uint64_t elapsed = sensor_ts_ns - imu->recenter_start_ns;
            t = (elapsed >= imu->recenter_duration_ns)
                    ? 1.0f
                    : (float)((double)elapsed / (double)imu->recenter_duration_ns);
        } else if (sensor_ts_ns <= imu->recenter_start_ns) {
            t = 0.0f;
        }
        imu->recenter_offset = quat_slerp(imu->recenter_start, imu->recenter_target, t);
        flags |= LUME_POSE_FLAG_RECENTER_ACK;
        if (t >= 1.0f) {
            imu->recenter_active = false;
            imu->recenter_ack_pending = false;
        }
    } else if (imu->recenter_ack_pending) {
        flags |= LUME_POSE_FLAG_RECENTER_ACK;
        imu->recenter_ack_pending = false;
    }

    /* Filter raw orientation first so recenter completes within <= 15 ms without filter lag. */
    QuatF filtered_q = apply_one_euro_quat(imu, imu->raw_orientation, dt_s);
    imu->filtered_orientation = filtered_q;
    QuatF out_q = quat_normalize(quat_mul(imu->recenter_offset, filtered_q));

    LumePoseSample pose;
    memset(&pose, 0, sizeof(pose));
    pose.seq = imu->has_pose ? (imu->latest.seq + 1u) : 1u;
    pose.sensor_ts_ns = sensor_ts_ns;
    pose.predicted_for_ns = sensor_ts_ns;
    pose.quat_xyzw[0] = out_q.x;
    pose.quat_xyzw[1] = out_q.y;
    pose.quat_xyzw[2] = out_q.z;
    pose.quat_xyzw[3] = out_q.w;
    pose.ang_vel_rad_s[0] = omega[0];
    pose.ang_vel_rad_s[1] = omega[1];
    pose.ang_vel_rad_s[2] = omega[2];
    pose.confidence = 1.0f;
    pose.flags = flags;

    imu->latest = pose;
    imu->has_pose = true;
    imu->stats.stationary = stationary;
    imu->stats.gyro_bias_rad_s[0] = imu->gyro_bias[0];
    imu->stats.gyro_bias_rad_s[1] = imu->gyro_bias[1];
    imu->stats.gyro_bias_rad_s[2] = imu->gyro_bias[2];

    if (out_pose != NULL) {
        *out_pose = pose;
    }
}

LumeImuStatus lume_direct_imu_push_quat(LumeDirectImu* imu,
                                        const float quat_xyzw[4],
                                        uint64_t sensor_ts_ns,
                                        LumePoseSample* out_pose)
{
    if (imu == NULL || quat_xyzw == NULL) {
        return LUME_IMU_ERR_INVALID_ARG;
    }
    for (int i = 0; i < 4; ++i) {
        if (!isfinite(quat_xyzw[i])) {
            return LUME_IMU_ERR_BAD_PACKET;
        }
    }
    float n2 = quat_xyzw[0] * quat_xyzw[0] + quat_xyzw[1] * quat_xyzw[1] +
               quat_xyzw[2] * quat_xyzw[2] + quat_xyzw[3] * quat_xyzw[3];
    float tol = (imu->profile.quat_norm_tol > 0.0f) ? imu->profile.quat_norm_tol : IMU_DEFAULT_QUAT_NORM_TOL;
    if (!isfinite(n2) || fabsf(n2 - 1.0f) > tol) {
        return LUME_IMU_ERR_BAD_PACKET;
    }
    if (imu->has_pose && sensor_ts_ns <= imu->latest.sensor_ts_ns) {
        return LUME_IMU_ERR_BAD_PACKET;
    }

    QuatF q = quat_normalize((QuatF){quat_xyzw[0], quat_xyzw[1], quat_xyzw[2], quat_xyzw[3]});
    if (imu->has_prev_quat) {
        float dot = imu->prev_raw_quat.x * q.x + imu->prev_raw_quat.y * q.y +
                    imu->prev_raw_quat.z * q.z + imu->prev_raw_quat.w * q.w;
        if (dot < 0.0f) {
            q.x = -q.x;
            q.y = -q.y;
            q.z = -q.z;
            q.w = -q.w;
        }
    }

    float dt_s = 0.0f;
    float omega[3] = {0.0f, 0.0f, 0.0f};
    bool restarted = imu->stream_restarted;
    if (imu->has_pose && !restarted) {
        uint64_t dt_ns = sensor_ts_ns - imu->latest.sensor_ts_ns;
        uint64_t clamped_ns = (dt_ns > LUME_IMU_MAX_PREDICT_NS) ? LUME_IMU_MAX_PREDICT_NS : dt_ns;
        dt_s = (float)clamped_ns * 1e-9f;
        if (imu->has_prev_quat && dt_ns > 0u && dt_ns <= 100000000ull) {
            float real_dt = (float)dt_ns * 1e-9f;
            float rv[3];
            quat_to_rotvec(quat_mul(quat_conjugate(imu->prev_raw_quat), q), rv);
            for (int i = 0; i < 3; ++i) {
                float w = rv[i] / real_dt;
                if (w > IMU_MAX_GYRO_RAD_S) w = IMU_MAX_GYRO_RAD_S;
                if (w < -IMU_MAX_GYRO_RAD_S) w = -IMU_MAX_GYRO_RAD_S;
                omega[i] = w;
            }
        }
    }
    imu->prev_raw_quat = q;
    imu->has_prev_quat = true;
    imu->stream_restarted = false;

    QuatF corrected_q = q;
    bool stationary = false;
    if (imu->profile.enable_quat_drift_absorber) {
        float yaw = quat_yaw_rad(q);
        if (!imu->drift_has_anchor) {
            imu->drift_has_anchor = true;
            imu->drift_anchor_yaw = yaw;
            imu->drift_anchor_ts_ns = sensor_ts_ns;
        } else if (sensor_ts_ns > imu->drift_anchor_ts_ns) {
            float span_s = (float)(sensor_ts_ns - imu->drift_anchor_ts_ns) * 1e-9f;
            if (span_s >= imu->profile.drift_absorb_window_s) {
                float dyaw = wrap_pi_f(yaw - imu->drift_anchor_yaw);
                imu->drift_anchor_yaw = yaw;
                imu->drift_anchor_ts_ns = sensor_ts_ns;
                if (span_s <= imu->profile.drift_absorb_window_s * 3.0f &&
                    fabsf(dyaw) < imu->profile.drift_absorb_rate_rad_s * span_s) {
                    imu->drift_absorbed_yaw = wrap_pi_f(imu->drift_absorbed_yaw + dyaw);
                    stationary = true;
                }
            }
        }
        QuatF yaw_fix = quat_from_rotvec(0.0f, -imu->drift_absorbed_yaw, 0.0f);
        corrected_q = quat_normalize(quat_mul(yaw_fix, q));
        if (stationary) {
            omega[1] = 0.0f;
        }
    }

    imu->raw_orientation = corrected_q;
    imu->is_stationary = stationary;
    publish_pose(imu, sensor_ts_ns, dt_s, omega, stationary, out_pose);
    return LUME_IMU_OK;
}

LumeImuStatus lume_direct_imu_push_sample(LumeDirectImu* imu,
                                          const float gyro_rad_s[3],
                                          const float accel_mps2[3],
                                          uint64_t sensor_ts_ns,
                                          LumePoseSample* out_pose)
{
    if (imu == NULL || gyro_rad_s == NULL || accel_mps2 == NULL) {
        return LUME_IMU_ERR_INVALID_ARG;
    }
    for (int i = 0; i < 3; ++i) {
        if (!isfinite(gyro_rad_s[i]) || !isfinite(accel_mps2[i]) ||
            fabsf(gyro_rad_s[i]) > IMU_MAX_GYRO_RAD_S ||
            fabsf(accel_mps2[i]) > IMU_MAX_ACCEL_MPS2) {
            return LUME_IMU_ERR_BAD_PACKET;
        }
    }
    float accel_mag = sqrtf(accel_mps2[0] * accel_mps2[0] +
                            accel_mps2[1] * accel_mps2[1] +
                            accel_mps2[2] * accel_mps2[2]);
    if (!isfinite(accel_mag) || accel_mag < IMU_MIN_ACCEL_NORM) {
        return LUME_IMU_ERR_BAD_PACKET;
    }

    if (imu->has_pose && sensor_ts_ns <= imu->latest.sensor_ts_ns) {
        return LUME_IMU_ERR_BAD_PACKET;
    }

    uint64_t dt_ns = 0u;
    float dt_s = 0.0f;
    bool restarted = imu->stream_restarted;
    if (imu->has_pose && !restarted) {
        dt_ns = sensor_ts_ns - imu->latest.sensor_ts_ns;
        if (dt_ns > LUME_IMU_MAX_PREDICT_NS) {
            dt_ns = LUME_IMU_MAX_PREDICT_NS;
        }
        dt_s = (float)dt_ns * 1e-9f;
    }
    imu->stream_restarted = false;

    /* 1. Stationary detection & zero-bias calibration (aligned with box/crates/pose).
     * Strictly requires BOTH low residual speed AND low jitter (no delta-only bypass),
     * preventing slow smooth turns from contaminating gyro bias. */
    bool gravity_ok = (accel_mag >= IMU_GRAVITY_GATE_LO && accel_mag <= IMU_GRAVITY_GATE_HI);
    float omega[3] = {
        gyro_rad_s[0] - imu->gyro_bias[0],
        gyro_rad_s[1] - imu->gyro_bias[1],
        gyro_rad_s[2] - imu->gyro_bias[2],
    };
    if (!imu->has_mean_gyro) {
        imu->mean_gyro[0] = gyro_rad_s[0];
        imu->mean_gyro[1] = gyro_rad_s[1];
        imu->mean_gyro[2] = gyro_rad_s[2];
        imu->has_mean_gyro = true;
        imu->stationary_accum_ns = 0u;
        imu->is_stationary = false;
    } else {
        /* Measure sudden motion onset before adapting the local mean. */
        float jx = gyro_rad_s[0] - imu->mean_gyro[0];
        float jy = gyro_rad_s[1] - imu->mean_gyro[1];
        float jz = gyro_rad_s[2] - imu->mean_gyro[2];
        float jitter = sqrtf(jx * jx + jy * jy + jz * jz);
        float speed = sqrtf(omega[0] * omega[0] + omega[1] * omega[1] + omega[2] * omega[2]);

        float alpha_mean = (dt_s > 0.0f) ? (1.0f - expf(-dt_s / IMU_MEAN_TAU_S)) : 0.0f;
        for (int i = 0; i < 3; ++i) {
            imu->mean_gyro[i] += (gyro_rad_s[i] - imu->mean_gyro[i]) * alpha_mean;
        }

        if (imu->is_stationary) {
            if (!gravity_ok || speed > IMU_EXIT_SPEED_RAD_S || jitter > IMU_JITTER_EXIT_RAD_S) {
                imu->is_stationary = false;
                imu->stationary_accum_ns = 0u;
            }
        } else if (gravity_ok && speed <= IMU_ENTER_SPEED_RAD_S && jitter <= IMU_JITTER_ENTER_RAD_S) {
            if (UINT64_MAX - imu->stationary_accum_ns < dt_ns) {
                imu->stationary_accum_ns = UINT64_MAX;
            } else {
                imu->stationary_accum_ns += dt_ns;
            }
            if (imu->stationary_accum_ns >= IMU_STATIONARY_HOLD_NS) {
                imu->is_stationary = true;
            }
        } else {
            imu->stationary_accum_ns = 0u;
        }

        if (imu->is_stationary) {
            float alpha_bias = (dt_s > 0.0f) ? (1.0f - expf(-dt_s / IMU_BIAS_TAU_S)) : 0.0f;
            for (int i = 0; i < 3; ++i) {
                float updated = imu->gyro_bias[i] + (gyro_rad_s[i] - imu->gyro_bias[i]) * alpha_bias;
                if (updated > IMU_BIAS_CLAMP) updated = IMU_BIAS_CLAMP;
                if (updated < -IMU_BIAS_CLAMP) updated = -IMU_BIAS_CLAMP;
                imu->gyro_bias[i] = updated;
            }
            /* Clamp residual noise while confirmed stationary so yaw stays anchored. */
            omega[0] = 0.0f;
            omega[1] = 0.0f;
            omega[2] = 0.0f;
        }
    }

    /* 2. 6-axis Mahony PI attitude fusion (gravity-gated around 1g). */
    float corr[3] = {0.0f, 0.0f, 0.0f};
    if (accel_mag >= IMU_GRAVITY_GATE_LO && accel_mag <= IMU_GRAVITY_GATE_HI && dt_s > 0.0f) {
        float meas_up[3] = {
            accel_mps2[0] / accel_mag,
            accel_mps2[1] / accel_mag,
            accel_mps2[2] / accel_mag,
        };
        float world_up[3] = {0.0f, 1.0f, 0.0f};
        float exp_up[3] = {0.0f, 1.0f, 0.0f};
        quat_rotate_vec(quat_conjugate(imu->raw_orientation), world_up, exp_up);

        /* Cross product meas_up x exp_up gives body-frame tilt correction axis. */
        float ex = meas_up[1] * exp_up[2] - meas_up[2] * exp_up[1];
        float ey = meas_up[2] * exp_up[0] - meas_up[0] * exp_up[2];
        float ez = meas_up[0] * exp_up[1] - meas_up[1] * exp_up[0];

        imu->integral_fb[0] += IMU_MAHONY_KI * ex * dt_s;
        imu->integral_fb[1] += IMU_MAHONY_KI * ey * dt_s;
        imu->integral_fb[2] += IMU_MAHONY_KI * ez * dt_s;

        corr[0] = IMU_MAHONY_KP * ex + imu->integral_fb[0];
        corr[1] = IMU_MAHONY_KP * ey + imu->integral_fb[1];
        corr[2] = IMU_MAHONY_KP * ez + imu->integral_fb[2];
    }

    if (dt_s > 0.0f) {
        QuatF dq = quat_from_rotvec((omega[0] + corr[0]) * dt_s,
                                    (omega[1] + corr[1]) * dt_s,
                                    (omega[2] + corr[2]) * dt_s);
        imu->raw_orientation = quat_normalize(quat_mul(imu->raw_orientation, dq));
    }

    /* 3. Smooth <= 1 frame recenter Slerp & publish Contract 2 pose. */
    publish_pose(imu, sensor_ts_ns, dt_s, omega, imu->is_stationary, out_pose);
    return LUME_IMU_OK;
}

LumeImuStatus lume_direct_imu_push_report(LumeDirectImu* imu,
                                          const uint8_t* report,
                                          size_t report_len,
                                          uint64_t recv_ns,
                                          LumePoseSample* out_pose)
{
    if (imu == NULL || report == NULL) {
        return LUME_IMU_ERR_INVALID_ARG;
    }
    imu->stats.packets_received += 1u;

    const LumeDirectImuProfile* p = &imu->profile;
    if (report_len < p->packet_bytes || report[0] != p->report_id) {
        imu->stats.packets_malformed += 1u;
        return LUME_IMU_ERR_BAD_PACKET;
    }

    if (p->checksum_mode != LUME_IMU_CHECKSUM_NONE) {
        uint8_t expected = report[p->checksum_offset];
        uint8_t actual = compute_checksum(report, p->packet_bytes, p->checksum_offset, p->checksum_mode);
        if (actual != expected) {
            imu->stats.packets_bad_checksum += 1u;
            return LUME_IMU_ERR_BAD_PACKET;
        }
    }

    uint64_t ts_ns = recv_ns;
    bool next_has_raw_ts = imu->has_raw_ts;
    uint32_t next_prev_raw_ts = imu->prev_raw_ts;
    uint64_t next_unwrapped_ns = imu->unwrapped_sensor_ns;
    if (p->timestamp_offset != 0u) {
        uint32_t raw_ts = read_u32_bo(report + p->timestamp_offset, p->byte_order);
        if (!imu->has_raw_ts) {
            next_has_raw_ts = true;
            next_prev_raw_ts = raw_ts;
            if (imu->has_pose) {
                /* Preserve monotonicity across reconnects. */
                uint64_t nominal_step = 1000000000ull / (uint64_t)p->sample_rate_hz;
                if (UINT64_MAX - imu->latest.sensor_ts_ns < nominal_step) {
                    imu->stats.packets_malformed += 1u;
                    return LUME_IMU_ERR_BAD_PACKET;
                }
                next_unwrapped_ns = imu->latest.sensor_ts_ns + nominal_step;
            } else if (recv_ns > 0u) {
                next_unwrapped_ns = recv_ns;
            } else {
                uint64_t raw64 = (uint64_t)raw_ts;
                uint64_t tick64 = (uint64_t)p->timestamp_tick_ns;
                if (tick64 != 0u && raw64 > UINT64_MAX / tick64) {
                    imu->stats.packets_malformed += 1u;
                    return LUME_IMU_ERR_BAD_PACKET;
                }
                next_unwrapped_ns = raw64 * tick64;
            }
        } else {
            uint32_t delta = raw_ts - imu->prev_raw_ts;
            if (delta == 0u || delta > 250000000u) {
                imu->stats.packets_malformed += 1u;
                return LUME_IMU_ERR_BAD_PACKET;
            }
            uint64_t delta64 = (uint64_t)delta;
            uint64_t tick64 = (uint64_t)p->timestamp_tick_ns;
            if (tick64 != 0u && delta64 > UINT64_MAX / tick64) {
                imu->stats.packets_malformed += 1u;
                return LUME_IMU_ERR_BAD_PACKET;
            }
            uint64_t delta_ns = delta64 * tick64;
            if (UINT64_MAX - imu->unwrapped_sensor_ns < delta_ns) {
                imu->stats.packets_malformed += 1u;
                return LUME_IMU_ERR_BAD_PACKET;
            }
            next_prev_raw_ts = raw_ts;
            next_unwrapped_ns = imu->unwrapped_sensor_ns + delta_ns;
        }
        ts_ns = next_unwrapped_ns;
    }

    LumeImuStatus st = LUME_IMU_ERR_BAD_PACKET;
    if (p->report_format == LUME_IMU_FORMAT_QUAT_Q30) {
        float raw_q[4];
        for (int i = 0; i < 4; ++i) {
            int32_t q30 = (int32_t)read_u32_bo(report + p->quat_offset + (size_t)i * 4u, p->byte_order);
            raw_q[i] = (float)((double)q30 / (double)p->quat_scale);
        }
        float sv[3];
        float sw;
        if (p->quat_order == LUME_IMU_QUAT_WXYZ) {
            sw = raw_q[0];
            sv[0] = raw_q[1];
            sv[1] = raw_q[2];
            sv[2] = raw_q[3];
        } else {
            sv[0] = raw_q[0];
            sv[1] = raw_q[1];
            sv[2] = raw_q[2];
            sw = raw_q[3];
        }
        /* Signed-permutation parity (det = +1 proper rotation, -1 improper reflection). */
        int inv_parity = 1;
        for (int i = 0; i < 3; ++i) {
            for (int j = i + 1; j < 3; ++j) {
                if (p->axis_map[i] > p->axis_map[j]) {
                    inv_parity = -inv_parity;
                }
            }
        }
        int det = inv_parity * (int)p->axis_sign[0] * (int)p->axis_sign[1] * (int)p->axis_sign[2];
        float head_q[4];
        for (int i = 0; i < 3; ++i) {
            head_q[i] = sv[p->axis_map[i]] * (float)p->axis_sign[i] * (float)det;
        }
        head_q[3] = sw;
        st = lume_direct_imu_push_quat(imu, head_q, ts_ns, out_pose);
    } else {
        float raw_a[3] = {0.0f, 0.0f, 0.0f};
        float raw_g[3] = {0.0f, 0.0f, 0.0f};
        if (p->value_encoding == LUME_IMU_ENCODING_F32) {
            for (int i = 0; i < 3; ++i) {
                raw_a[i] = read_f32_bo(report + p->accel_offset + (size_t)i * 4u, p->byte_order);
                raw_g[i] = read_f32_bo(report + p->gyro_offset + (size_t)i * 4u, p->byte_order);
            }
        } else {
            for (int i = 0; i < 3; ++i) {
                raw_a[i] = (float)(int16_t)read_u16_bo(report + p->accel_offset + (size_t)i * 2u, p->byte_order);
                raw_g[i] = (float)(int16_t)read_u16_bo(report + p->gyro_offset + (size_t)i * 2u, p->byte_order);
            }
        }

        float head_a[3];
        float head_g[3];
        for (int i = 0; i < 3; ++i) {
            head_a[i] = raw_a[p->axis_map[i]] * (float)p->axis_sign[i] * p->accel_scale;
            head_g[i] = raw_g[p->axis_map[i]] * (float)p->axis_sign[i] * p->gyro_scale;
        }
        st = lume_direct_imu_push_sample(imu, head_g, head_a, ts_ns, out_pose);
    }
    if (st == LUME_IMU_OK) {
        if (p->timestamp_offset != 0u) {
            imu->has_raw_ts = next_has_raw_ts;
            imu->prev_raw_ts = next_prev_raw_ts;
            imu->unwrapped_sensor_ns = next_unwrapped_ns;
        }
        imu->stats.packets_valid += 1u;
    } else {
        imu->stats.packets_malformed += 1u;
    }
    return st;
}

LumeImuStatus lume_direct_imu_poll(LumeDirectImu* imu, int timeout_ms, LumePoseSample* out_pose)
{
    if (imu == NULL) {
        return LUME_IMU_ERR_INVALID_ARG;
    }
    if (!imu->has_ops || imu->ops.read_report == NULL) {
        return LUME_IMU_ERR_UNAVAILABLE;
    }
    if (!imu->connected) {
        return LUME_IMU_ERR_DISCONNECTED;
    }

    int read_timeout_ms = timeout_ms;
    if (imu->profile.stall_reopen_ns > 0u) {
        uint64_t rem_ns = imu->profile.stall_reopen_ns;
        if (imu->last_activity_is_monotonic && imu->last_activity_ns > 0u) {
            uint64_t before_ns = monotonic_now_ns();
            if (before_ns > imu->last_activity_ns) {
                uint64_t elapsed_ns = before_ns - imu->last_activity_ns;
                rem_ns = (elapsed_ns >= imu->profile.stall_reopen_ns)
                             ? 0u
                             : (imu->profile.stall_reopen_ns - elapsed_ns);
            }
        }
        uint64_t rem_ms_u64 = (rem_ns == 0u) ? 0u : ((rem_ns + 999999ull) / 1000000ull);
        int rem_ms = (rem_ms_u64 > (uint64_t)INT_MAX) ? INT_MAX : (int)rem_ms_u64;
        if (read_timeout_ms < 0 || read_timeout_ms > rem_ms) {
            read_timeout_ms = rem_ms;
        }
    }

    uint8_t buf[LUME_IMU_MAX_PACKET_BYTES];
    size_t n = 0u;
    uint64_t recv_ns = 0u;
    int rc = imu->ops.read_report(imu->ops.ctx, buf, sizeof(buf), read_timeout_ms, &n, &recv_ns);
    if (rc < 0) {
        if (imu->ops.close_device != NULL) {
            imu->ops.close_device(imu->ops.ctx);
        }
        imu->connected = false;
        imu->stats.connected = false;
        imu->stats.disconnect_count += 1u;
        if (imu->has_pose) {
            imu->latest.confidence = 0.0f;
        }
        return LUME_IMU_ERR_DISCONNECTED;
    }
    uint64_t mono_after_ns = monotonic_now_ns();
    uint64_t now_ns = (recv_ns > 0u) ? recv_ns : mono_after_ns;
    bool now_is_monotonic = (recv_ns == 0u) ||
                            (mono_after_ns > 0u &&
                             ((recv_ns >= mono_after_ns) ? (recv_ns - mono_after_ns <= 1000000000ull)
                                                         : (mono_after_ns - recv_ns <= 1000000000ull)));
    if (n == 0u) {
        if (imu->profile.stall_reopen_ns > 0u && now_ns > 0u) {
            if (imu->last_activity_ns == 0u ||
                (!now_is_monotonic && imu->last_activity_is_monotonic && now_ns < imu->last_activity_ns)) {
                imu->last_activity_ns = now_ns;
                imu->last_activity_is_monotonic = now_is_monotonic;
            } else if (now_ns >= imu->last_activity_ns &&
                       (now_ns - imu->last_activity_ns) >= imu->profile.stall_reopen_ns) {
                LumeImuStatus rst = lume_direct_imu_reconnect(imu);
                if (rst == LUME_IMU_OK) {
                    imu->stats.stall_reopen_count += 1u;
                    if (!now_is_monotonic) {
                        imu->last_activity_ns = now_ns;
                        imu->last_activity_is_monotonic = false;
                    }
                    return LUME_IMU_NO_DATA;
                }
                imu->stats.disconnect_count += 1u;
                if (imu->has_pose) {
                    imu->latest.confidence = 0.0f;
                }
                return LUME_IMU_ERR_DISCONNECTED;
            }
        }
        return LUME_IMU_NO_DATA;
    }
    LumeImuStatus st = lume_direct_imu_push_report(imu, buf, n, recv_ns, out_pose);
    if (st == LUME_IMU_OK && now_ns > 0u) {
        imu->last_activity_ns = now_ns;
        imu->last_activity_is_monotonic = now_is_monotonic;
    }
    return st;
}

LumeImuStatus lume_direct_imu_latest_pose(const LumeDirectImu* imu, LumePoseSample* out_pose)
{
    if (imu == NULL || out_pose == NULL) {
        return LUME_IMU_ERR_INVALID_ARG;
    }
    if (!imu->has_pose) {
        return LUME_IMU_ERR_NOT_READY;
    }
    *out_pose = imu->latest;
    return LUME_IMU_OK;
}

LumeImuStatus lume_direct_imu_predicted_pose(const LumeDirectImu* imu,
                                             uint64_t target_ns,
                                             LumePoseSample* out_pose)
{
    if (imu == NULL || out_pose == NULL) {
        return LUME_IMU_ERR_INVALID_ARG;
    }
    if (!imu->has_pose) {
        return LUME_IMU_ERR_NOT_READY;
    }
    LumePoseSample sample = imu->latest;
    if (target_ns <= sample.sensor_ts_ns || sample.confidence <= 0.0f) {
        sample.predicted_for_ns = sample.sensor_ts_ns;
        *out_pose = sample;
        return LUME_IMU_OK;
    }
    uint64_t horizon_ns = target_ns - sample.sensor_ts_ns;
    if (horizon_ns > LUME_IMU_MAX_PREDICT_NS) {
        horizon_ns = LUME_IMU_MAX_PREDICT_NS;
    }
    float dt_s = (float)horizon_ns * 1e-9f;
    QuatF base = {
        sample.quat_xyzw[0],
        sample.quat_xyzw[1],
        sample.quat_xyzw[2],
        sample.quat_xyzw[3],
    };
    QuatF dq = quat_from_rotvec(sample.ang_vel_rad_s[0] * dt_s,
                                sample.ang_vel_rad_s[1] * dt_s,
                                sample.ang_vel_rad_s[2] * dt_s);
    QuatF pred = quat_normalize(quat_mul(base, dq));
    sample.predicted_for_ns = sample.sensor_ts_ns + horizon_ns;
    sample.quat_xyzw[0] = pred.x;
    sample.quat_xyzw[1] = pred.y;
    sample.quat_xyzw[2] = pred.z;
    sample.quat_xyzw[3] = pred.w;
    *out_pose = sample;
    return LUME_IMU_OK;
}

LumeImuStatus lume_direct_imu_get_stats(const LumeDirectImu* imu, LumeDirectImuStats* out_stats)
{
    if (imu == NULL || out_stats == NULL) {
        return LUME_IMU_ERR_INVALID_ARG;
    }
    *out_stats = imu->stats;
    return LUME_IMU_OK;
}
