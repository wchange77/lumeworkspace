/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Unified Direct-Plug 3DoF USB HID IMU driver & Contract 2 PoseProvider
 * (Windows / macOS / Linux).
 *
 * - Strictly matches Contract 2 LumePoseSample C/Rust ABI layout.
 * - Generic profile-driven report parser (JSON or key=value) and generic HID
 *   endpoint descriptor matcher (aligned with box/linux/src/hid_imu.rs) with
 *   zero proprietary brand names or hardcoded VID/PID tables.
 * - Dynamically loads platform hidapi at runtime (LoadLibraryA / dlopen) with
 *   zero compile-time link dependency, plus injectable LumeDirectHidOps for
 *   deterministic 500 Hz replay & disconnect-recovery testing.
 */

#ifndef LUME_DIRECT_IMU_H
#define LUME_DIRECT_IMU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Contract 2 — LumePoseSample C ABI (aligned with box/crates/pose/src/lib.rs)
 * ============================================================================ */

#define LUME_POSE_FLAG_RECENTER_ACK    (1u << 0)
#define LUME_POSE_FLAG_STATIONARY      (1u << 1)

#define LUME_IMU_MIN_RATE_HZ           200u
#define LUME_IMU_DEFAULT_RATE_HZ       500u
#define LUME_IMU_MAX_RATE_HZ           4000u
#define LUME_IMU_MAX_PACKET_BYTES      64u
#define LUME_IMU_MAX_PREDICT_NS        25000000ull /* 25 ms ceiling */
#define LUME_IMU_MAX_RECENTER_NS       15000000ull /* <= 1 frame at 60 Hz */
#define LUME_IMU_DEFAULT_RECENTER_NS   12000000ull /* 12 ms smooth Slerp */
#define LUME_IMU_DEFAULT_STALL_REOPEN_NS 6000000000ull /* 6 s silent-stream HID auto-reopen */
#define LUME_IMU_MAX_PROFILE_BYTES     4096u

/* Generic USB HID descriptor constants (aligned with box/linux/src/hid_imu.rs). */
#define LUME_USB_CLASS_HID             3u
#define LUME_USB_ENDPOINT_XFER_INT     3u
#define LUME_USB_DIR_OUT               0x00u
#define LUME_USB_DIR_IN                0x80u
#define LUME_HID_IMU_PACKET_SIZE       64u
#define LUME_HID_IMU_MIN_INTERVAL_MS   1u
#define LUME_HID_IMU_MAX_INTERVAL_MS   4u
#define LUME_HID_CMD_PACKET_SIZE       24u

typedef struct LumePoseSample {
    uint64_t seq;
    uint64_t sensor_ts_ns;       /* Monotonic sensor/host fused timestamp */
    uint64_t predicted_for_ns;   /* Target scanout timestamp */
    float quat_xyzw[4];          /* Unit quaternion [x, y, z, w], right-handed (+X right, +Y up, -Z fwd) */
    float ang_vel_rad_s[3];      /* Bias-corrected gyroscope angular velocity */
    float confidence;            /* 0.0 (uncalibrated/disconnected) .. 1.0 (locked) */
    uint32_t flags;              /* bit0: recenter_ack, bit1: stationary */
} LumePoseSample;

#if defined(__cplusplus)
#define LUME_IMU_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define LUME_IMU_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#else
#define LUME_IMU_STATIC_ASSERT(cond, msg)
#endif

LUME_IMU_STATIC_ASSERT(sizeof(LumePoseSample) == 64u, "Contract 2 LumePoseSample must be 64 bytes");
LUME_IMU_STATIC_ASSERT(offsetof(LumePoseSample, seq) == 0u, "LumePoseSample.seq offset");
LUME_IMU_STATIC_ASSERT(offsetof(LumePoseSample, sensor_ts_ns) == 8u, "LumePoseSample.sensor_ts_ns offset");
LUME_IMU_STATIC_ASSERT(offsetof(LumePoseSample, predicted_for_ns) == 16u, "LumePoseSample.predicted_for_ns offset");
LUME_IMU_STATIC_ASSERT(offsetof(LumePoseSample, quat_xyzw) == 24u, "LumePoseSample.quat_xyzw offset");
LUME_IMU_STATIC_ASSERT(offsetof(LumePoseSample, ang_vel_rad_s) == 40u, "LumePoseSample.ang_vel_rad_s offset");
LUME_IMU_STATIC_ASSERT(offsetof(LumePoseSample, confidence) == 52u, "LumePoseSample.confidence offset");
LUME_IMU_STATIC_ASSERT(offsetof(LumePoseSample, flags) == 56u, "LumePoseSample.flags offset");

typedef enum LumeImuStatus {
    LUME_IMU_OK = 0,
    LUME_IMU_NO_DATA = 1,
    LUME_IMU_ERR_INVALID_ARG = -1,
    LUME_IMU_ERR_INVALID_PROFILE = -2,
    LUME_IMU_ERR_BAD_PACKET = -3,
    LUME_IMU_ERR_NOT_READY = -4,
    LUME_IMU_ERR_DISCONNECTED = -5,
    LUME_IMU_ERR_UNAVAILABLE = -6,
    LUME_IMU_ERR_OOM = -7
} LumeImuStatus;

typedef enum LumeImuByteOrder {
    LUME_IMU_ENDIAN_LITTLE = 0,
    LUME_IMU_ENDIAN_BIG = 1
} LumeImuByteOrder;

typedef enum LumeImuValueEncoding {
    LUME_IMU_ENCODING_F32 = 0,
    LUME_IMU_ENCODING_I16 = 1
} LumeImuValueEncoding;

typedef enum LumeImuChecksumMode {
    LUME_IMU_CHECKSUM_NONE = 0,
    LUME_IMU_CHECKSUM_SUM8 = 1,
    LUME_IMU_CHECKSUM_XOR8 = 2
} LumeImuChecksumMode;

typedef enum LumeImuReportFormat {
    LUME_IMU_FORMAT_ACCEL_GYRO = 0,
    LUME_IMU_FORMAT_QUAT_Q30 = 1
} LumeImuReportFormat;

typedef enum LumeImuQuatOrder {
    LUME_IMU_QUAT_WXYZ = 0,
    LUME_IMU_QUAT_XYZW = 1
} LumeImuQuatOrder;

/*
 * Generic external HID IMU report profile (zero hardcoded vendor VID/PIDs).
 */
typedef struct LumeDirectImuProfile {
    uint8_t report_id;
    uint16_t packet_bytes;
    uint16_t sample_rate_hz;
    LumeImuByteOrder byte_order;
    LumeImuValueEncoding value_encoding;
    uint16_t accel_offset;
    float accel_scale;       /* Multiplier from raw units to m/s^2 */
    uint16_t gyro_offset;
    float gyro_scale;        /* Multiplier from raw units to rad/s */
    uint16_t timestamp_offset;  /* 0 = derive from host recv_ns */
    uint32_t timestamp_tick_ns; /* ns per raw timestamp tick (e.g. 1000 for us) */
    uint8_t axis_map[3];     /* Permutation of {0, 1, 2} mapping sensor -> head RUB */
    int8_t axis_sign[3];     /* +1 or -1 per output axis */
    LumeImuChecksumMode checksum_mode;
    uint16_t checksum_offset;
    /* Optional pre-fused Q30 quaternion report format (profile-driven; zero hardcoded firmware IDs). */
    LumeImuReportFormat report_format;
    uint16_t quat_offset;
    LumeImuQuatOrder quat_order;
    float quat_scale;        /* Divisor from raw int32 to unit quat (default 1073741824.0f = 2^30) */
    float quat_norm_tol;     /* Max |norm^2 - 1| before rejecting corrupt quat packet (default 0.03f) */
    /* Stalled HID stream recovery (0 disables auto-reopen; default 6 s). */
    uint64_t stall_reopen_ns;
    /* Opt-in slow yaw-drift absorption for magnetometer-free pre-fused quaternion streams. */
    bool enable_quat_drift_absorber;
    float drift_absorb_rate_rad_s; /* Default 0.0104719755f (~0.6 deg/s) */
    float drift_absorb_window_s;   /* Default 0.5f */
    /* Opt-in Casiez 2012 1-Euro adaptive filter (cutoff_hz = min_cutoff + beta * |speed_deg_s|). */
    bool enable_one_euro_filter;
    float one_euro_min_cutoff_hz;  /* Default 0.4f */
    float one_euro_beta;           /* Default 0.08f (Hz per deg/s) */
    float one_euro_d_cutoff_hz;    /* Default 1.0f */
} LumeDirectImuProfile;

/* ============================================================================
 * Generic HID Endpoint Matching (aligned with box/linux/src/hid_imu.rs)
 * ============================================================================ */

#define LUME_HID_MAX_ENDPOINTS 8u

typedef struct LumeHidEndpointDesc {
    uint8_t address;
    uint8_t direction;
    uint8_t transfer_type;
    uint16_t max_packet_size;
    uint8_t interval;
} LumeHidEndpointDesc;

typedef struct LumeHidInterfaceDesc {
    size_t index;
    uint8_t id;
    uint8_t interface_class;
    uint8_t interface_subclass;
    uint8_t interface_protocol;
    size_t endpoint_count;
    LumeHidEndpointDesc endpoints[LUME_HID_MAX_ENDPOINTS];
} LumeHidInterfaceDesc;

typedef struct LumeHidImuMatch {
    size_t imu_interface_index;
    size_t imu_in_endpoint_index;
    size_t cmd_interface_index;
    size_t cmd_in_endpoint_index;
    size_t cmd_out_endpoint_index;
} LumeHidImuMatch;

bool lume_direct_imu_match_hid_interfaces(const LumeHidInterfaceDesc* interfaces,
                                          size_t count,
                                          LumeHidImuMatch* out_match);

/* ============================================================================
 * Profile Helpers
 * ============================================================================ */

void lume_direct_imu_profile_default(LumeDirectImuProfile* out_profile);
LumeImuStatus lume_direct_imu_profile_validate(const LumeDirectImuProfile* profile);

/*
 * Parses an external JSON object or key=value text profile (<= 4096 bytes)
 * on top of lume_direct_imu_profile_default() and validates all bounds.
 */
LumeImuStatus lume_direct_imu_profile_parse(const char* text,
                                            size_t len,
                                            LumeDirectImuProfile* out_profile);

/* ============================================================================
 * Pluggable HID Transport & Runtime Dynamic hidapi Loader
 * ============================================================================ */

typedef struct LumeDirectHidOps {
    void* ctx;
    /* Return 0 on success, <0 on error/device unavailable. */
    int (*open_device)(void* ctx, const LumeDirectImuProfile* profile);
    /*
     * Read one HID report.
     * Return >0 (or 0 with *out_len > 0) for a report, 0 with *out_len == 0 for timeout,
     * and <0 for disconnect / transport error.
     */
    int (*read_report)(void* ctx,
                       uint8_t* out_buf,
                       size_t buf_cap,
                       int timeout_ms,
                       size_t* out_len,
                       uint64_t* out_recv_ns);
    /* Optional command writer. Return 0 on success, <0 on error. */
    int (*write_report)(void* ctx, const uint8_t* data, size_t len);
    void (*close_device)(void* ctx);
} LumeDirectHidOps;

typedef struct LumeDirectHidapiProbe {
    bool library_loaded;
    char library_name[96];
} LumeDirectHidapiProbe;

typedef struct LumeDirectHidapiHandle LumeDirectHidapiHandle;

/* Probes platform hidapi shared library at runtime without failing if absent. */
void lume_direct_hidapi_probe(LumeDirectHidapiProbe* out_probe);

/*
 * Creates a dynamic hidapi-backed transport targeting an explicit OS HID device
 * path (e.g. from hid_enumerate or platform discovery — zero hardcoded VID/PID).
 */
LumeImuStatus lume_direct_hidapi_open_path(const char* device_path,
                                           LumeDirectHidapiHandle** out_handle,
                                           LumeDirectHidOps* out_ops);

void lume_direct_hidapi_destroy(LumeDirectHidapiHandle* handle);

/* ============================================================================
 * 3DoF IMU Session, Fusion, Stationary Calibration, Prediction & Recenter
 * ============================================================================ */

typedef struct LumeDirectImuStats {
    bool connected;
    uint64_t packets_received;
    uint64_t packets_valid;
    uint64_t packets_bad_checksum;
    uint64_t packets_malformed;
    uint64_t disconnect_count;
    uint64_t reconnect_count;
    uint64_t stall_reopen_count;
    float gyro_bias_rad_s[3];
    bool stationary;
} LumeDirectImuStats;

typedef struct LumeDirectImu LumeDirectImu;

LumeImuStatus lume_direct_imu_create(const LumeDirectImuProfile* profile,
                                     const LumeDirectHidOps* ops,
                                     LumeDirectImu** out_imu);

void lume_direct_imu_destroy(LumeDirectImu* imu);

/* Opens the underlying HID transport (optional if pushing raw reports directly). */
LumeImuStatus lume_direct_imu_connect(LumeDirectImu* imu);

/* Reconnects after disconnect/unplug while preserving monotonic pose sequence. */
LumeImuStatus lume_direct_imu_reconnect(LumeDirectImu* imu);

/* Polls one report from LumeDirectHidOps, decodes it, and steps 6-axis fusion. */
LumeImuStatus lume_direct_imu_poll(LumeDirectImu* imu, int timeout_ms, LumePoseSample* out_pose);

/* Decodes a raw HID report using the active profile and steps 6-axis fusion. */
LumeImuStatus lume_direct_imu_push_report(LumeDirectImu* imu,
                                          const uint8_t* report,
                                          size_t report_len,
                                          uint64_t recv_ns,
                                          LumePoseSample* out_pose);

/* Steps 6-axis Mahony fusion directly with head-frame gyro (rad/s) and accel (m/s^2). */
LumeImuStatus lume_direct_imu_push_sample(LumeDirectImu* imu,
                                          const float gyro_rad_s[3],
                                          const float accel_mps2[3],
                                          uint64_t sensor_ts_ns,
                                          LumePoseSample* out_pose);

/* Pushes a pre-fused head-frame unit quaternion [x, y, z, w], computes differential angular
 * velocity for scanout prediction, and applies optional yaw-drift absorption / 1-Euro filtering. */
LumeImuStatus lume_direct_imu_push_quat(LumeDirectImu* imu,
                                        const float quat_xyzw[4],
                                        uint64_t sensor_ts_ns,
                                        LumePoseSample* out_pose);

/* Requests smooth 3DoF recenter settling within <= 1 frame (default 12 ms <= 15 ms). */
LumeImuStatus lume_direct_imu_request_recenter(LumeDirectImu* imu,
                                               uint64_t now_ns,
                                               uint64_t duration_ns);

LumeImuStatus lume_direct_imu_latest_pose(const LumeDirectImu* imu,
                                          LumePoseSample* out_pose);

/* Dead-reckons latest pose forward to target_ns (clamped to <= 25 ms horizon). */
LumeImuStatus lume_direct_imu_predicted_pose(const LumeDirectImu* imu,
                                             uint64_t target_ns,
                                             LumePoseSample* out_pose);

LumeImuStatus lume_direct_imu_get_stats(const LumeDirectImu* imu,
                                        LumeDirectImuStats* out_stats);

/* Utility: encodes a synthetic report conforming to `profile` (for deterministic tests). */
LumeImuStatus lume_direct_imu_encode_report(const LumeDirectImuProfile* profile,
                                            const float accel_sensor[3],
                                            const float gyro_sensor[3],
                                            uint32_t raw_ts,
                                            uint8_t* out_buf,
                                            size_t buf_cap,
                                            size_t* out_len);

/* Utility: encodes a synthetic Q30 quaternion report conforming to `profile` (for tests). */
LumeImuStatus lume_direct_imu_encode_quat_q30_report(const LumeDirectImuProfile* profile,
                                                     const float quat_sensor_xyzw[4],
                                                     uint32_t raw_ts,
                                                     uint8_t* out_buf,
                                                     size_t buf_cap,
                                                     size_t* out_len);

#ifdef __cplusplus
}
#endif

#endif /* LUME_DIRECT_IMU_H */
