/* SPDX-License-Identifier: GPL-3.0-only */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_direct_imu.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <time.h>
#endif

#define TEST_PI_F 3.14159265358979323846f

static float quat_angle_rad(const float a[4], const float b[4])
{
    float dot = fabsf(a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3]);
    if (dot > 1.0f) {
        dot = 1.0f;
    }
    return 2.0f * acosf(dot);
}

static void test_contract2_layout_and_profile_parsing(void)
{
    assert(sizeof(LumePoseSample) == 64u);
    assert(offsetof(LumePoseSample, quat_xyzw) == 24u);
    assert(offsetof(LumePoseSample, ang_vel_rad_s) == 40u);
    assert(offsetof(LumePoseSample, confidence) == 52u);
    assert(offsetof(LumePoseSample, flags) == 56u);

    /* JSON profile parsing (generic, zero VID/PID). */
    const char* json_profile =
        "{"
        "\"report_id\": 2,"
        "\"packet_bytes\": 50,"
        "\"sample_rate_hz\": 500,"
        "\"byte_order\": \"big\","
        "\"value_encoding\": \"f32\","
        "\"accel_offset\": 9,"
        "\"accel_scale\": 9.80665,"
        "\"gyro_offset\": 21,"
        "\"gyro_scale\": 0.0174532925,"
        "\"timestamp_offset\": 45,"
        "\"timestamp_tick_ns\": 1000,"
        "\"axis_map\": [0, 2, 1],"
        "\"axis_sign\": [1, 1, -1],"
        "\"checksum_mode\": \"xor8\","
        "\"checksum_offset\": 49"
        "}";
    LumeDirectImuProfile parsed;
    assert(lume_direct_imu_profile_parse(json_profile, strlen(json_profile), &parsed) == LUME_IMU_OK);
    assert(parsed.byte_order == LUME_IMU_ENDIAN_BIG);
    assert(parsed.checksum_mode == LUME_IMU_CHECKSUM_XOR8);
    assert(parsed.sample_rate_hz == 500u);

    /* Key=value profile parsing (i16 compact report). */
    const char* kv_profile =
        "# Generic 20-byte int16 IMU profile\n"
        "report_id=1\n"
        "packet_bytes=20\n"
        "sample_rate_hz=250\n"
        "byte_order=little\n"
        "value_encoding=i16\n"
        "accel_offset=1\n"
        "accel_scale=0.0023942\n"
        "gyro_offset=7\n"
        "gyro_scale=0.00106526\n"
        "timestamp_offset=13\n"
        "timestamp_tick_ns=1000\n"
        "axis_map=0,1,2\n"
        "axis_sign=1,1,1\n"
        "checksum_mode=sum8\n"
        "checksum_offset=19\n";
    assert(lume_direct_imu_profile_parse(kv_profile, strlen(kv_profile), &parsed) == LUME_IMU_OK);
    assert(parsed.value_encoding == LUME_IMU_ENCODING_I16 && parsed.packet_bytes == 20u);

    /* Reject below-Contract-2 sampling rate (< 200 Hz), OOB offsets, bad axis permutation. */
    const char* bad_rate = "{\"sample_rate_hz\": 100}";
    assert(lume_direct_imu_profile_parse(bad_rate, strlen(bad_rate), &parsed) == LUME_IMU_ERR_INVALID_PROFILE);
    const char* bad_oob = "{\"packet_bytes\": 24, \"gyro_offset\": 20}";
    assert(lume_direct_imu_profile_parse(bad_oob, strlen(bad_oob), &parsed) == LUME_IMU_ERR_INVALID_PROFILE);
    const char* bad_axis = "{\"axis_map\": [0, 0, 1]}";
    assert(lume_direct_imu_profile_parse(bad_axis, strlen(bad_axis), &parsed) == LUME_IMU_ERR_INVALID_PROFILE);
    const char* bad_sign = "{\"axis_sign\": [1, 2, -1]}";
    assert(lume_direct_imu_profile_parse(bad_sign, strlen(bad_sign), &parsed) == LUME_IMU_ERR_INVALID_PROFILE);

    /* Reject negative unsigned fields, ERANGE overflows, and byte-0 (report_id) overlap. */
    const char* bad_neg_report = "{\"report_id\": -1}";
    assert(lume_direct_imu_profile_parse(bad_neg_report, strlen(bad_neg_report), &parsed) == LUME_IMU_ERR_INVALID_PROFILE);
    const char* bad_neg_off = "{\"accel_offset\": -4}";
    assert(lume_direct_imu_profile_parse(bad_neg_off, strlen(bad_neg_off), &parsed) == LUME_IMU_ERR_INVALID_PROFILE);
    const char* bad_neg_tick = "{\"timestamp_tick_ns\": -1000}";
    assert(lume_direct_imu_profile_parse(bad_neg_tick, strlen(bad_neg_tick), &parsed) == LUME_IMU_ERR_INVALID_PROFILE);
    const char* bad_erange_u32 = "{\"timestamp_tick_ns\": 999999999999999999999999999999}";
    assert(lume_direct_imu_profile_parse(bad_erange_u32, strlen(bad_erange_u32), &parsed) == LUME_IMU_ERR_INVALID_PROFILE);
    const char* bad_erange_f32 = "{\"accel_scale\": 1e999}";
    assert(lume_direct_imu_profile_parse(bad_erange_f32, strlen(bad_erange_f32), &parsed) == LUME_IMU_ERR_INVALID_PROFILE);
    const char* bad_erange_triple = "{\"axis_sign\": [999999999999999999999999, 1, -1]}";
    assert(lume_direct_imu_profile_parse(bad_erange_triple, strlen(bad_erange_triple), &parsed) == LUME_IMU_ERR_INVALID_PROFILE);
    const char* bad_byte0_accel = "{\"accel_offset\": 0}";
    assert(lume_direct_imu_profile_parse(bad_byte0_accel, strlen(bad_byte0_accel), &parsed) == LUME_IMU_ERR_INVALID_PROFILE);
    const char* bad_byte0_gyro = "{\"gyro_offset\": 0}";
    assert(lume_direct_imu_profile_parse(bad_byte0_gyro, strlen(bad_byte0_gyro), &parsed) == LUME_IMU_ERR_INVALID_PROFILE);
    const char* bad_byte0_csum = "{\"checksum_mode\": \"sum8\", \"checksum_offset\": 0}";
    assert(lume_direct_imu_profile_parse(bad_byte0_csum, strlen(bad_byte0_csum), &parsed) == LUME_IMU_ERR_INVALID_PROFILE);

    /* i16 report encoding rejects NaN/Inf and clamps out-of-range floats to [-32768, 32767]. */
    LumeDirectImuProfile i16_prof;
    assert(lume_direct_imu_profile_parse(kv_profile, strlen(kv_profile), &i16_prof) == LUME_IMU_OK);
    uint8_t enc_buf[LUME_IMU_MAX_PACKET_BYTES];
    size_t enc_len = 0u;
    const float nan_vec[3] = {NAN, 0.0f, 0.0f};
    const float zero_vec[3] = {0.0f, 0.0f, 0.0f};
    assert(lume_direct_imu_encode_report(&i16_prof, nan_vec, zero_vec, 100u, enc_buf, sizeof(enc_buf), &enc_len) == LUME_IMU_ERR_INVALID_ARG);
    const float sat_a[3] = {50000.0f, -50000.0f, 1234.0f};
    const float sat_g[3] = {-40000.0f, 40000.0f, -42.0f};
    assert(lume_direct_imu_encode_report(&i16_prof, sat_a, sat_g, 100u, enc_buf, sizeof(enc_buf), &enc_len) == LUME_IMU_OK);
    int16_t a0 = (int16_t)((uint16_t)enc_buf[1] | ((uint16_t)enc_buf[2] << 8));
    int16_t a1 = (int16_t)((uint16_t)enc_buf[3] | ((uint16_t)enc_buf[4] << 8));
    int16_t g0 = (int16_t)((uint16_t)enc_buf[7] | ((uint16_t)enc_buf[8] << 8));
    int16_t g1 = (int16_t)((uint16_t)enc_buf[9] | ((uint16_t)enc_buf[10] << 8));
    assert(a0 == 32767 && a1 == -32768 && g0 == -32768 && g1 == 32767);
    printf("  [PASS] Contract 2 LumePoseSample layout & JSON/KV profile validation\n");
}

static void test_generic_hid_endpoint_matching(void)
{
    LumeHidInterfaceDesc ifaces[3];
    memset(ifaces, 0, sizeof(ifaces));

    /* Interface 0: non-HID audio control (must be ignored). */
    ifaces[0].index = 0u;
    ifaces[0].id = 0u;
    ifaces[0].interface_class = 1u;

    /* Interface 1: 64-byte 2 ms interrupt-IN IMU HID interface. */
    ifaces[1].index = 1u;
    ifaces[1].id = 2u;
    ifaces[1].interface_class = LUME_USB_CLASS_HID;
    ifaces[1].endpoint_count = 1u;
    ifaces[1].endpoints[0].address = 0x81u;
    ifaces[1].endpoints[0].direction = LUME_USB_DIR_IN;
    ifaces[1].endpoints[0].transfer_type = LUME_USB_ENDPOINT_XFER_INT;
    ifaces[1].endpoints[0].max_packet_size = 64u;
    ifaces[1].endpoints[0].interval = 2u;

    /* Interface 2: distinct 24-byte bidirectional HID command interface. */
    ifaces[2].index = 2u;
    ifaces[2].id = 3u;
    ifaces[2].interface_class = LUME_USB_CLASS_HID;
    ifaces[2].endpoint_count = 2u;
    ifaces[2].endpoints[0].address = 0x82u;
    ifaces[2].endpoints[0].direction = LUME_USB_DIR_IN;
    ifaces[2].endpoints[0].transfer_type = LUME_USB_ENDPOINT_XFER_INT;
    ifaces[2].endpoints[0].max_packet_size = 24u;
    ifaces[2].endpoints[0].interval = 1u;
    ifaces[2].endpoints[1].address = 0x02u;
    ifaces[2].endpoints[1].direction = LUME_USB_DIR_OUT;
    ifaces[2].endpoints[1].transfer_type = LUME_USB_ENDPOINT_XFER_INT;
    ifaces[2].endpoints[1].max_packet_size = 24u;
    ifaces[2].endpoints[1].interval = 1u;

    LumeHidImuMatch match;
    assert(lume_direct_imu_match_hid_interfaces(ifaces, 3u, &match));
    assert(match.imu_interface_index == 1u && match.imu_in_endpoint_index == 0u);
    assert(match.cmd_interface_index == 2u && match.cmd_in_endpoint_index == 0u &&
           match.cmd_out_endpoint_index == 1u);

    /* Same bInterfaceNumber must fail closed (requires distinct IMU + command interfaces). */
    ifaces[2].id = ifaces[1].id;
    assert(!lume_direct_imu_match_hid_interfaces(ifaces, 3u, &match));
    printf("  [PASS] generic HID endpoint descriptor matching (zero VID/PID)\n");
}

typedef struct MockHidPlayback {
    uint8_t packets[16][LUME_IMU_MAX_PACKET_BYTES];
    size_t lengths[16];
    uint64_t recv_ns[16];
    int rc_override[16]; /* 0 = normal, -1 = disconnect */
    size_t count;
    size_t cursor;
    int open_calls;
    int close_calls;
    bool open_should_fail;
} MockHidPlayback;

static int mock_hid_open(void* ctx, const LumeDirectImuProfile* profile)
{
    (void)profile;
    MockHidPlayback* pb = (MockHidPlayback*)ctx;
    pb->open_calls++;
    return pb->open_should_fail ? -1 : 0;
}

static int mock_hid_read(void* ctx,
                         uint8_t* out_buf,
                         size_t buf_cap,
                         int timeout_ms,
                         size_t* out_len,
                         uint64_t* out_recv_ns)
{
    (void)timeout_ms;
    MockHidPlayback* pb = (MockHidPlayback*)ctx;
    if (pb->cursor >= pb->count) {
        *out_len = 0u;
        *out_recv_ns = 0u;
        return 0;
    }
    size_t idx = pb->cursor++;
    if (pb->rc_override[idx] < 0) {
        return -1;
    }
    size_t n = pb->lengths[idx];
    assert(n <= buf_cap);
    memcpy(out_buf, pb->packets[idx], n);
    *out_len = n;
    *out_recv_ns = pb->recv_ns[idx];
    return (int)n;
}

static void mock_hid_close(void* ctx)
{
    MockHidPlayback* pb = (MockHidPlayback*)ctx;
    pb->close_calls++;
}

static void test_500hz_fusion_bias_recenter_and_prediction(void)
{
    LumeDirectImuProfile profile;
    lume_direct_imu_profile_default(&profile);

    LumeDirectImu* imu = NULL;
    assert(lume_direct_imu_create(&profile, NULL, &imu) == LUME_IMU_OK);

    /* Phase 1: 2000 samples @ 500 Hz (4.0 s) stationary with constant 1.0 deg/s (~0.01745 rad/s) yaw bias. */
    const float bias_z_dps = 1.0f;
    const float accel_enu_g[3] = {0.0f, 0.0f, 1.0f}; /* +Z up in ENU -> +Y up in head RUB */
    const float gyro_bias_enu_dps[3] = {0.0f, 0.0f, bias_z_dps};
    uint32_t ts_us = 1000000u;
    LumePoseSample pose;
    memset(&pose, 0, sizeof(pose));

    for (int i = 0; i < 2000; ++i) {
        uint8_t pkt[LUME_IMU_MAX_PACKET_BYTES];
        size_t pkt_len = 0u;
        assert(lume_direct_imu_encode_report(&profile, accel_enu_g, gyro_bias_enu_dps, ts_us, pkt, sizeof(pkt), &pkt_len) == LUME_IMU_OK);
        assert(lume_direct_imu_push_report(imu, pkt, pkt_len, (uint64_t)ts_us * 1000ull, &pose) == LUME_IMU_OK);
        ts_us += 2000u; /* 500 Hz = 2000 us */
    }
    assert((pose.flags & LUME_POSE_FLAG_STATIONARY) != 0u);
    LumeDirectImuStats stats;
    assert(lume_direct_imu_get_stats(imu, &stats) == LUME_IMU_OK);
    float expected_bias_rad = bias_z_dps * (TEST_PI_F / 180.0f);
    /* Bias estimator must converge close to injected +Y head bias. */
    assert(fabsf(stats.gyro_bias_rad_s[1] - expected_bias_rad) < 0.004f);

    /* Phase 2: Rotate yaw +90 deg left over 0.5 s (250 samples @ 500 Hz -> 180 deg/s). */
    const float yaw_rate_dps = 180.0f;
    const float gyro_turn_enu[3] = {0.0f, 0.0f, yaw_rate_dps + bias_z_dps};
    for (int i = 0; i < 250; ++i) {
        uint8_t pkt[LUME_IMU_MAX_PACKET_BYTES];
        size_t pkt_len = 0u;
        assert(lume_direct_imu_encode_report(&profile, accel_enu_g, gyro_turn_enu, ts_us, pkt, sizeof(pkt), &pkt_len) == LUME_IMU_OK);
        assert(lume_direct_imu_push_report(imu, pkt, pkt_len, (uint64_t)ts_us * 1000ull, &pose) == LUME_IMU_OK);
        ts_us += 2000u;
    }
    assert((pose.flags & LUME_POSE_FLAG_STATIONARY) == 0u);
    const float id_q[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float turned_rad = quat_angle_rad(pose.quat_xyzw, id_q);
    assert(fabsf(turned_rad - (TEST_PI_F * 0.5f)) < 0.08f);

    /* Forward scanout prediction (+10 ms) advances yaw proportionally and clamps <= 25 ms. */
    LumePoseSample pred10, pred50;
    assert(lume_direct_imu_predicted_pose(imu, pose.sensor_ts_ns + 10000000ull, &pred10) == LUME_IMU_OK);
    assert(pred10.predicted_for_ns == pose.sensor_ts_ns + 10000000ull);
    float pred_delta = quat_angle_rad(pose.quat_xyzw, pred10.quat_xyzw);
    assert(fabsf(pred_delta - (TEST_PI_F * 0.01f)) < 0.01f);
    assert(lume_direct_imu_predicted_pose(imu, pose.sensor_ts_ns + 50000000ull, &pred50) == LUME_IMU_OK);
    assert(pred50.predicted_for_ns == pose.sensor_ts_ns + LUME_IMU_MAX_PREDICT_NS);

    /* Phase 3: Smooth 3DoF recenter over 12 ms (6 samples @ 500 Hz <= 1 frame, no jump). */
    assert(lume_direct_imu_request_recenter(imu, pose.sensor_ts_ns, LUME_IMU_DEFAULT_RECENTER_NS) == LUME_IMU_OK);
    float prev_q[4];
    memcpy(prev_q, pose.quat_xyzw, sizeof(prev_q));
    float max_step = 0.0f;
    for (int i = 0; i < 8; ++i) {
        uint8_t pkt[LUME_IMU_MAX_PACKET_BYTES];
        size_t pkt_len = 0u;
        assert(lume_direct_imu_encode_report(&profile, accel_enu_g, gyro_bias_enu_dps, ts_us, pkt, sizeof(pkt), &pkt_len) == LUME_IMU_OK);
        assert(lume_direct_imu_push_report(imu, pkt, pkt_len, (uint64_t)ts_us * 1000ull, &pose) == LUME_IMU_OK);
        float step = quat_angle_rad(prev_q, pose.quat_xyzw);
        if (step > max_step) {
            max_step = step;
        }
        if (i < 6) {
            assert((pose.flags & LUME_POSE_FLAG_RECENTER_ACK) != 0u);
        }
        memcpy(prev_q, pose.quat_xyzw, sizeof(prev_q));
        ts_us += 2000u;
    }
    /* Smooth Slerp spreads 90 deg over 6 steps (~0.26 rad/step), never jumping in 1 step! */
    assert(max_step < 0.45f);
    /* After 12 ms settle, orientation must be back to identity (< 0.02 rad). */
    assert(quat_angle_rad(pose.quat_xyzw, id_q) < 0.02f);

    lume_direct_imu_destroy(imu);
    printf("  [PASS] 500 Hz Mahony fusion, stationary bias calibration, prediction, and smooth <=1-frame recenter\n");
}

static void test_bad_packets_and_unplug_recovery(void)
{
    LumeDirectHidapiProbe probe;
    lume_direct_hidapi_probe(&probe);
    (void)probe.library_loaded;

    LumeDirectImuProfile profile;
    lume_direct_imu_profile_default(&profile);

    MockHidPlayback pb;
    memset(&pb, 0, sizeof(pb));
    const float accel[3] = {0.0f, 0.0f, 1.0f};
    const float gyro[3] = {0.0f, 0.0f, 0.0f};

    /* Packet 0: valid */
    assert(lume_direct_imu_encode_report(&profile, accel, gyro, 10000u, pb.packets[0], sizeof(pb.packets[0]), &pb.lengths[0]) == LUME_IMU_OK);
    pb.recv_ns[0] = 10000000ull;

    /* Packet 1: corrupted checksum */
    assert(lume_direct_imu_encode_report(&profile, accel, gyro, 12000u, pb.packets[1], sizeof(pb.packets[1]), &pb.lengths[1]) == LUME_IMU_OK);
    pb.packets[1][49] ^= 0xFFu;
    pb.recv_ns[1] = 12000000ull;

    /* Packet 2: truncated length */
    pb.packets[2][0] = profile.report_id;
    pb.lengths[2] = 10u;
    pb.recv_ns[2] = 14000000ull;

    /* Packet 3: USB unplug disconnect */
    pb.rc_override[3] = -1;

    /* Packet 4: valid report after replug */
    assert(lume_direct_imu_encode_report(&profile, accel, gyro, 5000u, pb.packets[4], sizeof(pb.packets[4]), &pb.lengths[4]) == LUME_IMU_OK);
    pb.recv_ns[4] = 50000000ull;
    pb.count = 5u;

    LumeDirectHidOps ops = {
        .ctx = &pb,
        .open_device = mock_hid_open,
        .read_report = mock_hid_read,
        .write_report = NULL,
        .close_device = mock_hid_close,
    };

    LumeDirectImu* imu = NULL;
    assert(lume_direct_imu_create(&profile, &ops, &imu) == LUME_IMU_OK);
    assert(lume_direct_imu_connect(imu) == LUME_IMU_OK);

    LumePoseSample p0, p_after, p_reconnected;
    assert(lume_direct_imu_poll(imu, 5, &p0) == LUME_IMU_OK);
    assert(p0.seq == 1u && p0.confidence == 1.0f);

    /* Bad checksum & truncated packets fail cleanly without advancing seq. */
    assert(lume_direct_imu_poll(imu, 5, &p_after) == LUME_IMU_ERR_BAD_PACKET);
    assert(lume_direct_imu_poll(imu, 5, &p_after) == LUME_IMU_ERR_BAD_PACKET);
    assert(lume_direct_imu_latest_pose(imu, &p_after) == LUME_IMU_OK);
    assert(p_after.seq == 1u);

    /* Unplug -> disconnected, confidence drops to 0.0, device closed cleanly. */
    assert(lume_direct_imu_poll(imu, 5, &p_after) == LUME_IMU_ERR_DISCONNECTED);
    assert(lume_direct_imu_latest_pose(imu, &p_after) == LUME_IMU_OK);
    assert(p_after.confidence == 0.0f);

    /* Reconnect & resume with strictly monotonic seq & timestamp. */
    assert(lume_direct_imu_reconnect(imu) == LUME_IMU_OK);
    assert(lume_direct_imu_poll(imu, 5, &p_reconnected) == LUME_IMU_OK);
    assert(p_reconnected.seq == 2u && p_reconnected.confidence == 1.0f);
    assert(p_reconnected.sensor_ts_ns > p0.sensor_ts_ns);

    LumeDirectImuStats stats;
    assert(lume_direct_imu_get_stats(imu, &stats) == LUME_IMU_OK);
    assert(stats.connected && stats.packets_valid == 2u &&
           stats.packets_bad_checksum == 1u && stats.packets_malformed == 1u &&
           stats.disconnect_count == 1u && stats.reconnect_count == 1u);
    assert(pb.open_calls == 2 && pb.close_calls == 1);

    lume_direct_imu_destroy(imu);
    assert(pb.close_calls == 2);
    printf("  [PASS] corrupt packet rejection & USB unplug/replug disconnect recovery\n");
}

static void test_slow_smooth_turn_does_not_corrupt_bias(void)
{
    LumeDirectImuProfile profile;
    lume_direct_imu_profile_default(&profile);

    /* Test both 20 deg/s and 3 deg/s constant smooth yaw turns (zero jitter). */
    const float rates_dps[2] = {20.0f, 3.0f};
    const float accel_enu_g[3] = {0.0f, 0.0f, 1.0f};
    const float id_q[4] = {0.0f, 0.0f, 0.0f, 1.0f};

    for (int r = 0; r < 2; ++r) {
        LumeDirectImu* imu = NULL;
        assert(lume_direct_imu_create(&profile, NULL, &imu) == LUME_IMU_OK);
        const float gyro_enu_dps[3] = {0.0f, 0.0f, rates_dps[r]};
        uint32_t ts_us = 1000000u;
        LumePoseSample pose;
        memset(&pose, 0, sizeof(pose));

        /* 500 samples @ 500 Hz = 1.0 s of smooth constant rotation. */
        for (int i = 0; i < 500; ++i) {
            uint8_t pkt[LUME_IMU_MAX_PACKET_BYTES];
            size_t pkt_len = 0u;
            assert(lume_direct_imu_encode_report(&profile, accel_enu_g, gyro_enu_dps, ts_us, pkt, sizeof(pkt), &pkt_len) == LUME_IMU_OK);
            assert(lume_direct_imu_push_report(imu, pkt, pkt_len, (uint64_t)ts_us * 1000ull, &pose) == LUME_IMU_OK);
            assert((pose.flags & LUME_POSE_FLAG_STATIONARY) == 0u);
            ts_us += 2000u;
        }
        LumeDirectImuStats stats;
        assert(lume_direct_imu_get_stats(imu, &stats) == LUME_IMU_OK);
        assert(!stats.stationary);
        assert(stats.gyro_bias_rad_s[0] == 0.0f &&
               stats.gyro_bias_rad_s[1] == 0.0f &&
               stats.gyro_bias_rad_s[2] == 0.0f);
        float expected_rad = rates_dps[r] * (TEST_PI_F / 180.0f);
        float actual_rad = quat_angle_rad(pose.quat_xyzw, id_q);
        assert(fabsf(actual_rad - expected_rad) < 0.02f);
        lume_direct_imu_destroy(imu);
    }
    printf("  [PASS] smooth slow turn (20 deg/s & 3 deg/s) never triggers stationary or pollutes bias\n");
}

static void test_bad_sample_preserves_timestamp_unwrap_and_overflow_guard(void)
{
    LumeDirectImuProfile profile;
    lume_direct_imu_profile_default(&profile);

    LumeDirectImu* imu = NULL;
    assert(lume_direct_imu_create(&profile, NULL, &imu) == LUME_IMU_OK);

    const float accel_ok[3] = {0.0f, 0.0f, 1.0f};
    const float accel_zero[3] = {0.0f, 0.0f, 0.0f};
    const float gyro_ok[3] = {0.0f, 0.0f, 0.0f};
    const float gyro_nan[3] = {NAN, 0.0f, 0.0f};
    uint8_t pkt[LUME_IMU_MAX_PACKET_BYTES];
    size_t pkt_len = 0u;
    LumePoseSample p1, p2, p_bad;

    /* Valid packet 1 at raw_ts = 10000 us. */
    assert(lume_direct_imu_encode_report(&profile, accel_ok, gyro_ok, 10000u, pkt, sizeof(pkt), &pkt_len) == LUME_IMU_OK);
    assert(lume_direct_imu_push_report(imu, pkt, pkt_len, 10000000ull, &p1) == LUME_IMU_OK);

    /* Out-of-order backwards packet (raw_ts = 8000 us) must fail without corrupting prev_raw_ts. */
    assert(lume_direct_imu_encode_report(&profile, accel_ok, gyro_ok, 8000u, pkt, sizeof(pkt), &pkt_len) == LUME_IMU_OK);
    assert(lume_direct_imu_push_report(imu, pkt, pkt_len, 11000000ull, &p_bad) == LUME_IMU_ERR_BAD_PACKET);

    /* Valid checksum + advanced raw_ts = 12000 us, but NaN gyro -> push_sample rejects without committing ts! */
    assert(lume_direct_imu_encode_report(&profile, accel_ok, gyro_nan, 12000u, pkt, sizeof(pkt), &pkt_len) == LUME_IMU_OK);
    assert(lume_direct_imu_push_report(imu, pkt, pkt_len, 12000000ull, &p_bad) == LUME_IMU_ERR_BAD_PACKET);

    /* Valid checksum + advanced raw_ts = 14000 us, but zero accel -> push_sample rejects without committing ts! */
    assert(lume_direct_imu_encode_report(&profile, accel_zero, gyro_ok, 14000u, pkt, sizeof(pkt), &pkt_len) == LUME_IMU_OK);
    assert(lume_direct_imu_push_report(imu, pkt, pkt_len, 14000000ull, &p_bad) == LUME_IMU_ERR_BAD_PACKET);

    /* Next valid packet at raw_ts = 12000 us MUST succeed (delta = 2000 us from p1, NOT poisoned by 12000/14000). */
    assert(lume_direct_imu_encode_report(&profile, accel_ok, gyro_ok, 12000u, pkt, sizeof(pkt), &pkt_len) == LUME_IMU_OK);
    assert(lume_direct_imu_push_report(imu, pkt, pkt_len, 12000000ull, &p2) == LUME_IMU_OK);
    assert(p2.seq == 2u);
    assert(p2.sensor_ts_ns == p1.sensor_ts_ns + 2000000ull);
    lume_direct_imu_destroy(imu);

    /* uint64_t timestamp addition overflow guard near UINT64_MAX. */
    LumeDirectImu* imu_ovf = NULL;
    assert(lume_direct_imu_create(&profile, NULL, &imu_ovf) == LUME_IMU_OK);
    assert(lume_direct_imu_encode_report(&profile, accel_ok, gyro_ok, 10000u, pkt, sizeof(pkt), &pkt_len) == LUME_IMU_OK);
    assert(lume_direct_imu_push_report(imu_ovf, pkt, pkt_len, UINT64_MAX - 1000ull, &p1) == LUME_IMU_OK);
    assert(lume_direct_imu_encode_report(&profile, accel_ok, gyro_ok, 12000u, pkt, sizeof(pkt), &pkt_len) == LUME_IMU_OK);
    assert(lume_direct_imu_push_report(imu_ovf, pkt, pkt_len, UINT64_MAX, &p_bad) == LUME_IMU_ERR_BAD_PACKET);
    lume_direct_imu_destroy(imu_ovf);
    printf("  [PASS] bad-sample rollback preserves timestamp unwrap state & UINT64_MAX overflow guard\n");
}

typedef struct StallFakeHid {
    int open_calls;
    int close_calls;
    int poll_step;
    LumeDirectImuProfile profile;
} StallFakeHid;

static int stall_open(void* ctx, const LumeDirectImuProfile* p)
{
    (void)p;
    StallFakeHid* h = (StallFakeHid*)ctx;
    h->open_calls += 1;
    return 0;
}

static void stall_close(void* ctx)
{
    StallFakeHid* h = (StallFakeHid*)ctx;
    h->close_calls += 1;
}

static int stall_read(void* ctx,
                      uint8_t* out_buf,
                      size_t buf_cap,
                      int timeout_ms,
                      size_t* out_len,
                      uint64_t* out_recv_ns)
{
    (void)timeout_ms;
    StallFakeHid* h = (StallFakeHid*)ctx;
    h->poll_step += 1;
    const float accel[3] = {0.0f, 0.0f, 1.0f};
    const float gyro[3] = {0.0f, 0.0f, 0.0f};
    if (h->poll_step == 1) {
        assert(lume_direct_imu_encode_report(&h->profile, accel, gyro, 1000u, out_buf, buf_cap, out_len) == LUME_IMU_OK);
        *out_recv_ns = 1000000000ull;
        return (int)*out_len;
    }
    if (h->poll_step == 2) {
        /* 5.5 s silent -> below 6 s threshold, must NOT reopen yet. */
        *out_len = 0u;
        *out_recv_ns = 6500000000ull;
        return 0;
    }
    if (h->poll_step == 3) {
        /* 6.1 s silent -> exceeds 6 s threshold, must auto-reopen HID. */
        *out_len = 0u;
        *out_recv_ns = 7100000000ull;
        return 0;
    }
    /* Stream resumes cleanly after reopen; seq must remain strictly monotonic. */
    assert(lume_direct_imu_encode_report(&h->profile, accel, gyro, 3000u, out_buf, buf_cap, out_len) == LUME_IMU_OK);
    *out_recv_ns = 7200000000ull;
    return (int)*out_len;
}

static void test_stall_reopen_q30_drift_and_one_euro(void)
{
    /* 1. 6 s silent-stream HID auto-reopen with deterministic clock. */
    StallFakeHid fake;
    memset(&fake, 0, sizeof(fake));
    lume_direct_imu_profile_default(&fake.profile);
    LumeDirectHidOps ops;
    memset(&ops, 0, sizeof(ops));
    ops.ctx = &fake;
    ops.open_device = stall_open;
    ops.read_report = stall_read;
    ops.close_device = stall_close;

    LumeDirectImu* imu = NULL;
    assert(lume_direct_imu_create(&fake.profile, &ops, &imu) == LUME_IMU_OK);
    assert(lume_direct_imu_connect(imu) == LUME_IMU_OK);
    LumePoseSample p1, p2;
    assert(lume_direct_imu_poll(imu, 10, &p1) == LUME_IMU_OK);
    assert(p1.seq == 1u);
    assert(lume_direct_imu_poll(imu, 10, &p2) == LUME_IMU_NO_DATA);
    assert(fake.open_calls == 1);
    assert(lume_direct_imu_poll(imu, 10, &p2) == LUME_IMU_NO_DATA);
    assert(fake.open_calls == 2);
    assert(fake.close_calls == 1);
    assert(lume_direct_imu_poll(imu, 10, &p2) == LUME_IMU_OK);
    assert(p2.seq == 2u);
    LumeDirectImuStats st;
    assert(lume_direct_imu_get_stats(imu, &st) == LUME_IMU_OK);
    assert(st.stall_reopen_count == 1u);
    assert(st.reconnect_count == 1u);
    lume_direct_imu_destroy(imu);

    /* 2. Profile-driven Q30 quaternion parsing (big-endian WXYZ), bad-norm rejection, diff ang_vel & prediction. */
    const char* q30_json =
        "{"
        "\"report_id\": 3,"
        "\"packet_bytes\": 24,"
        "\"sample_rate_hz\": 500,"
        "\"byte_order\": \"big\","
        "\"report_format\": \"quat_q30\","
        "\"quat_offset\": 4,"
        "\"quat_order\": \"wxyz\","
        "\"timestamp_offset\": 20,"
        "\"timestamp_tick_ns\": 1000,"
        "\"axis_map\": [0, 1, 2],"
        "\"axis_sign\": [1, 1, 1],"
        "\"checksum_mode\": \"none\","
        "\"enable_quat_drift_absorber\": true"
        "}";
    LumeDirectImuProfile qprof;
    assert(lume_direct_imu_profile_parse(q30_json, strlen(q30_json), &qprof) == LUME_IMU_OK);
    assert(qprof.report_format == LUME_IMU_FORMAT_QUAT_Q30);
    assert(qprof.enable_quat_drift_absorber);

    LumeDirectImu* qimu = NULL;
    assert(lume_direct_imu_create(&qprof, NULL, &qimu) == LUME_IMU_OK);
    uint8_t pkt[64];
    size_t pkt_len = 0u;

    /* Reject diverged / non-unit quaternion (norm^2 = 1.44 > 1 + 0.03). */
    const float bad_q[4] = {0.0f, 0.0f, 0.0f, 1.2f};
    assert(lume_direct_imu_encode_quat_q30_report(&qprof, bad_q, 1000u, pkt, sizeof(pkt), &pkt_len) == LUME_IMU_OK);
    assert(lume_direct_imu_push_report(qimu, pkt, pkt_len, 1000000ull, &p1) == LUME_IMU_ERR_BAD_PACKET);

    /* Slow yaw drift (-6.6 deg/min = -0.11 deg/s) over 6 s must be absorbed by YawDriftAbsorber. */
    const float drift_rate = -0.11f * (3.14159265f / 180.0f);
    for (int i = 0; i <= 300; ++i) {
        float t_s = (float)i * 0.02f; /* 50 Hz steps -> 6 s */
        float yaw = drift_rate * t_s;
        float q_xyzw[4] = {0.0f, sinf(0.5f * yaw), 0.0f, cosf(0.5f * yaw)};
        uint32_t raw_ts = 10000u + (uint32_t)(i * 20000u);
        assert(lume_direct_imu_encode_quat_q30_report(&qprof, q_xyzw, raw_ts, pkt, sizeof(pkt), &pkt_len) == LUME_IMU_OK);
        assert(lume_direct_imu_push_report(qimu, pkt, pkt_len, 10000000ull + (uint64_t)i * 20000000ull, &p1) == LUME_IMU_OK);
    }
    /* Uncorrected drift after 6 s is -0.66 deg (~0.0115 rad); absorbed residual must stay < 0.002 rad (~0.11 deg). */
    float yaw_after_drift = atan2f(2.0f * (p1.quat_xyzw[3] * p1.quat_xyzw[1] + p1.quat_xyzw[0] * p1.quat_xyzw[2]),
                                   1.0f - 2.0f * (p1.quat_xyzw[0] * p1.quat_xyzw[0] + p1.quat_xyzw[1] * p1.quat_xyzw[1]));
    assert(fabsf(yaw_after_drift) < 0.0025f);

    /* Fast real head turn (+30 deg/s for 0.5 s = +15 deg) must pass through AND populate differential ang_vel. */
    const float turn_rate = 30.0f * (3.14159265f / 180.0f);
    float base_yaw = drift_rate * 6.0f;
    for (int i = 1; i <= 25; ++i) {
        float yaw = base_yaw + turn_rate * ((float)i * 0.02f);
        float q_xyzw[4] = {0.0f, sinf(0.5f * yaw), 0.0f, cosf(0.5f * yaw)};
        uint32_t raw_ts = 10000u + (uint32_t)((300 + i) * 20000u);
        assert(lume_direct_imu_encode_quat_q30_report(&qprof, q_xyzw, raw_ts, pkt, sizeof(pkt), &pkt_len) == LUME_IMU_OK);
        assert(lume_direct_imu_push_report(qimu, pkt, pkt_len, 10000000ull + (uint64_t)(300 + i) * 20000000ull, &p2) == LUME_IMU_OK);
    }
    float yaw_after_turn = atan2f(2.0f * (p2.quat_xyzw[3] * p2.quat_xyzw[1] + p2.quat_xyzw[0] * p2.quat_xyzw[2]),
                                  1.0f - 2.0f * (p2.quat_xyzw[0] * p2.quat_xyzw[0] + p2.quat_xyzw[1] * p2.quat_xyzw[1]));
    assert(fabsf(yaw_after_turn - (15.0f * 3.14159265f / 180.0f)) < 0.015f);
    assert(fabsf(p2.ang_vel_rad_s[1] - turn_rate) < 0.05f);
    lume_direct_imu_destroy(qimu);

    /* 3. Opt-in 1-Euro filter attenuates high-frequency jitter when still and tracks fast turns cleanly. */
    LumeDirectImuProfile oe_prof = qprof;
    oe_prof.enable_quat_drift_absorber = false;
    oe_prof.enable_one_euro_filter = true;
    LumeDirectImu* oe_imu = NULL;
    assert(lume_direct_imu_create(&oe_prof, NULL, &oe_imu) == LUME_IMU_OK);
    float max_jitter_out = 0.0f;
    const float jitter_amp = 0.01f; /* +-0.57 deg alternating noise around 0 */
    const float q_zero[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    assert(lume_direct_imu_push_quat(oe_imu, q_zero, 1000000ull, &p1) == LUME_IMU_OK);
    for (int i = 1; i <= 200; ++i) {
        float yaw = (i % 2 == 0) ? jitter_amp : -jitter_amp;
        float q_xyzw[4] = {0.0f, sinf(0.5f * yaw), 0.0f, cosf(0.5f * yaw)};
        assert(lume_direct_imu_push_quat(oe_imu, q_xyzw, 1000000ull + (uint64_t)i * 2000000ull, &p1) == LUME_IMU_OK);
        if (i >= 20) {
            float y = atan2f(2.0f * (p1.quat_xyzw[3] * p1.quat_xyzw[1]), 1.0f - 2.0f * (p1.quat_xyzw[1] * p1.quat_xyzw[1]));
            if (fabsf(y) > max_jitter_out) max_jitter_out = fabsf(y);
        }
    }
    assert(max_jitter_out < jitter_amp * 0.10f);
    /* Fast 45 deg step settles closely within 150 ms. */
    const float target_yaw = 45.0f * (3.14159265f / 180.0f);
    float q_target[4] = {0.0f, sinf(0.5f * target_yaw), 0.0f, cosf(0.5f * target_yaw)};
    for (int i = 0; i < 75; ++i) {
        assert(lume_direct_imu_push_quat(oe_imu, q_target, 405000000ull + (uint64_t)i * 2000000ull, &p2) == LUME_IMU_OK);
    }
    float y_step = atan2f(2.0f * (p2.quat_xyzw[3] * p2.quat_xyzw[1]), 1.0f - 2.0f * (p2.quat_xyzw[1] * p2.quat_xyzw[1]));
    assert(fabsf(y_step - target_yaw) < 0.05f);

    /* 4. Filter-before-recenter right after a fast turn (while 1-Euro filter still lags raw pose):
     *    recenter must reach identity within 12 ms AND stay centered without subsequent filter catch-up drift. */
    LumeDirectImuProfile lag_prof = oe_prof;
    lag_prof.one_euro_min_cutoff_hz = 1.0f;
    lag_prof.one_euro_beta = 0.0f; /* exaggerate lag so filter demonstrably trails raw pose right after turn */
    LumeDirectImu* lag_imu = NULL;
    assert(lume_direct_imu_create(&lag_prof, NULL, &lag_imu) == LUME_IMU_OK);
    assert(lume_direct_imu_push_quat(lag_imu, q_zero, 1000000ull, &p1) == LUME_IMU_OK);
    /* Rapid 60 deg yaw turn over 20 ms (10 samples @ 2 ms), then sudden stop. */
    const float post_turn_yaw = 60.0f * (3.14159265f / 180.0f);
    uint64_t t_ns = 1000000ull;
    for (int i = 1; i <= 10; ++i) {
        t_ns += 2000000ull;
        float yaw = post_turn_yaw * ((float)i / 10.0f);
        float q_step[4] = {0.0f, sinf(0.5f * yaw), 0.0f, cosf(0.5f * yaw)};
        assert(lume_direct_imu_push_quat(lag_imu, q_step, t_ns, &p1) == LUME_IMU_OK);
    }
    float yaw_before_recenter = atan2f(2.0f * (p1.quat_xyzw[3] * p1.quat_xyzw[1]),
                                       1.0f - 2.0f * (p1.quat_xyzw[1] * p1.quat_xyzw[1]));
    /* Confirm 1-Euro filter genuinely lagged behind the 60 deg raw pose by > 30 deg at stop time. */
    assert(post_turn_yaw - yaw_before_recenter > 0.5f);

    float q_stop[4] = {0.0f, sinf(0.5f * post_turn_yaw), 0.0f, cosf(0.5f * post_turn_yaw)};
    assert(lume_direct_imu_request_recenter(lag_imu, t_ns, 12000000ull) == LUME_IMU_OK);
    for (int i = 1; i <= 6; ++i) {
        t_ns += 2000000ull;
        assert(lume_direct_imu_push_quat(lag_imu, q_stop, t_ns, &p2) == LUME_IMU_OK);
    }
    assert((p2.flags & LUME_POSE_FLAG_RECENTER_ACK) != 0u);
    float recentered_yaw = atan2f(2.0f * (p2.quat_xyzw[3] * p2.quat_xyzw[1]),
                                  1.0f - 2.0f * (p2.quat_xyzw[1] * p2.quat_xyzw[1]));
    assert(fabsf(recentered_yaw) < 0.002f);
    assert(fabsf(p2.quat_xyzw[0]) < 0.002f && fabsf(p2.quat_xyzw[2]) < 0.002f && fabsf(p2.quat_xyzw[3]) > 0.9999f);
    /* Subsequent 50 steady frames (next 100 ms) must stay centered with zero catch-up drift. */
    for (int i = 1; i <= 50; ++i) {
        t_ns += 2000000ull;
        assert(lume_direct_imu_push_quat(lag_imu, q_stop, t_ns, &p2) == LUME_IMU_OK);
        float hold_yaw = atan2f(2.0f * (p2.quat_xyzw[3] * p2.quat_xyzw[1]),
                                1.0f - 2.0f * (p2.quat_xyzw[1] * p2.quat_xyzw[1]));
        assert(fabsf(hold_yaw) < 0.002f);
        assert(fabsf(p2.quat_xyzw[0]) < 0.002f && fabsf(p2.quat_xyzw[2]) < 0.002f && fabsf(p2.quat_xyzw[3]) > 0.9999f);
    }
    lume_direct_imu_destroy(lag_imu);
    lume_direct_imu_destroy(oe_imu);

    /* 5. Legacy accel/gyro encode_report must reject QUAT_Q30 profiles even with bogus accel/gyro offsets. */
    LumeDirectImuProfile bad_legacy_qprof = qprof;
    bad_legacy_qprof.accel_offset = 250u;
    bad_legacy_qprof.gyro_offset = 250u;
    const float dummy_a[3] = {0.0f, 9.81f, 0.0f};
    const float dummy_g[3] = {0.0f, 0.0f, 0.0f};
    assert(lume_direct_imu_encode_report(&bad_legacy_qprof, dummy_a, dummy_g, 0u, pkt, sizeof(pkt), &pkt_len)
           == LUME_IMU_ERR_INVALID_PROFILE);

    printf("  [PASS] 6s stalled-stream HID reopen, Q30 quat decoding, yaw-drift absorber, and 1-Euro filter\n");
}

typedef struct {
    int open_calls;
    int close_calls;
    int read_calls;
    int last_timeouts[8];
    int sleep_ms_per_read;
} NeverFirstPacketHid;

static int never_open(void* ctx, const LumeDirectImuProfile* profile)
{
    (void)profile;
    ((NeverFirstPacketHid*)ctx)->open_calls += 1;
    return 0;
}

static void never_close(void* ctx)
{
    ((NeverFirstPacketHid*)ctx)->close_calls += 1;
}

static int never_read(void* ctx, uint8_t* out_buf, size_t buf_cap, int timeout_ms,
                      size_t* out_len, uint64_t* out_recv_ns)
{
    (void)out_buf;
    (void)buf_cap;
    NeverFirstPacketHid* h = (NeverFirstPacketHid*)ctx;
    if (h->read_calls < 8) {
        h->last_timeouts[h->read_calls] = timeout_ms;
    }
    h->read_calls += 1;
    int ms = h->sleep_ms_per_read;
    if (timeout_ms >= 0 && ms > timeout_ms) {
        ms = timeout_ms;
    }
    if (ms > 0) {
#ifdef _WIN32
        Sleep((DWORD)ms);
#else
        struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
        nanosleep(&ts, NULL);
#endif
    }
    *out_len = 0u;
    *out_recv_ns = 0u;
    return 0;
}

typedef struct {
    LumeDirectImuProfile profile;
    int open_calls;
    int close_calls;
    int step;
} Q30GapHid;

static int q30_gap_open(void* ctx, const LumeDirectImuProfile* profile)
{
    (void)profile;
    ((Q30GapHid*)ctx)->open_calls += 1;
    return 0;
}

static void q30_gap_close(void* ctx)
{
    ((Q30GapHid*)ctx)->close_calls += 1;
}

static int q30_gap_read(void* ctx, uint8_t* out_buf, size_t buf_cap, int timeout_ms,
                        size_t* out_len, uint64_t* out_recv_ns)
{
    (void)timeout_ms;
    Q30GapHid* h = (Q30GapHid*)ctx;
    h->step += 1;
    if (h->step == 1) {
        const float q0[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        assert(lume_direct_imu_encode_quat_q30_report(&h->profile, q0, 1000u, out_buf, buf_cap, out_len) == LUME_IMU_OK);
        *out_recv_ns = 1000000000ull;
        return (int)*out_len;
    }
    if (h->step == 2) {
        /* 6.2 s stall triggers reopen. */
        *out_len = 0u;
        *out_recv_ns = 7200000000ull;
        return 0;
    }
    /* Head rotated 45 deg during outage; first recovered packet must NOT compute a velocity spike. */
    float yaw = 45.0f * (3.14159265f / 180.0f);
    if (h->step == 3) {
        float q45[4] = {0.0f, sinf(0.5f * yaw), 0.0f, cosf(0.5f * yaw)};
        assert(lume_direct_imu_encode_quat_q30_report(&h->profile, q45, 5000u, out_buf, buf_cap, out_len) == LUME_IMU_OK);
        *out_recv_ns = 7300000000ull;
        return (int)*out_len;
    }
    /* Second recovered packet 2 ms later turned +0.5 deg -> normal differential ang_vel resumes. */
    float yaw2 = 45.5f * (3.14159265f / 180.0f);
    float q455[4] = {0.0f, sinf(0.5f * yaw2), 0.0f, cosf(0.5f * yaw2)};
    assert(lume_direct_imu_encode_quat_q30_report(&h->profile, q455, 7000u, out_buf, buf_cap, out_len) == LUME_IMU_OK);
    *out_recv_ns = 7302000000ull;
    return (int)*out_len;
}

static void test_watchdog_without_first_packet_and_reopen_rebaseline(void)
{
    /* 1. Watchdog starts at connect() and bounds infinite-timeout reads by remaining deadline. */
    LumeDirectImuProfile prof;
    lume_direct_imu_profile_default(&prof);
    prof.stall_reopen_ns = 60000000ull; /* 60 ms watchdog */

    NeverFirstPacketHid nh;
    memset(&nh, 0, sizeof(nh));
    nh.sleep_ms_per_read = 25;
    LumeDirectHidOps nops;
    memset(&nops, 0, sizeof(nops));
    nops.ctx = &nh;
    nops.open_device = never_open;
    nops.read_report = never_read;
    nops.close_device = never_close;

    LumeDirectImu* imu = NULL;
    assert(lume_direct_imu_create(&prof, &nops, &imu) == LUME_IMU_OK);
    assert(lume_direct_imu_connect(imu) == LUME_IMU_OK);
    assert(nh.open_calls == 1);

    LumePoseSample p;
    for (int i = 0; i < 6 && nh.open_calls == 1; ++i) {
        assert(lume_direct_imu_poll(imu, -1, &p) == LUME_IMU_NO_DATA);
    }
    assert(nh.open_calls == 2);
    assert(nh.close_calls == 1);
    assert(nh.read_calls >= 2);
    /* Every infinite-timeout poll was bounded by remaining watchdog deadline (<= 60 ms) and shrank. */
    assert(nh.last_timeouts[0] > 0 && nh.last_timeouts[0] <= 60);
    assert(nh.last_timeouts[1] >= 0 && nh.last_timeouts[1] < nh.last_timeouts[0]);
    LumeDirectImuStats st;
    assert(lume_direct_imu_get_stats(imu, &st) == LUME_IMU_OK);
    assert(st.stall_reopen_count == 1u);
    lume_direct_imu_destroy(imu);

    /* 2. Reopen after head turn keeps monotonic seq/ts but re-baselines diff ang_vel and 1-Euro filter. */
    const char* q30_json =
        "{"
        "\"report_id\": 3,"
        "\"packet_bytes\": 24,"
        "\"sample_rate_hz\": 500,"
        "\"byte_order\": \"big\","
        "\"report_format\": \"quat_q30\","
        "\"quat_offset\": 4,"
        "\"quat_order\": \"wxyz\","
        "\"timestamp_offset\": 20,"
        "\"timestamp_tick_ns\": 1000,"
        "\"axis_map\": [0, 1, 2],"
        "\"axis_sign\": [1, 1, 1],"
        "\"checksum_mode\": \"none\","
        "\"enable_one_euro_filter\": true"
        "}";
    Q30GapHid gh;
    memset(&gh, 0, sizeof(gh));
    assert(lume_direct_imu_profile_parse(q30_json, strlen(q30_json), &gh.profile) == LUME_IMU_OK);
    LumeDirectHidOps gops;
    memset(&gops, 0, sizeof(gops));
    gops.ctx = &gh;
    gops.open_device = q30_gap_open;
    gops.read_report = q30_gap_read;
    gops.close_device = q30_gap_close;

    LumeDirectImu* qimu = NULL;
    assert(lume_direct_imu_create(&gh.profile, &gops, &qimu) == LUME_IMU_OK);
    assert(lume_direct_imu_connect(qimu) == LUME_IMU_OK);

    LumePoseSample p1, p2, p3;
    assert(lume_direct_imu_poll(qimu, 10, &p1) == LUME_IMU_OK);
    assert(p1.seq == 1u);
    assert(lume_direct_imu_poll(qimu, 10, &p2) == LUME_IMU_NO_DATA);
    assert(gh.open_calls == 2);

    /* First recovered sample: seq monotonic, ang_vel == 0 (no spike), orientation re-baselined to 45 deg. */
    assert(lume_direct_imu_poll(qimu, 10, &p2) == LUME_IMU_OK);
    assert(p2.seq == 2u);
    assert(p2.sensor_ts_ns > p1.sensor_ts_ns);
    assert(fabsf(p2.ang_vel_rad_s[0]) < 1e-5f && fabsf(p2.ang_vel_rad_s[1]) < 1e-5f && fabsf(p2.ang_vel_rad_s[2]) < 1e-5f);
    float yaw_rec = atan2f(2.0f * (p2.quat_xyzw[3] * p2.quat_xyzw[1]),
                           1.0f - 2.0f * (p2.quat_xyzw[1] * p2.quat_xyzw[1]));
    assert(fabsf(yaw_rec - (45.0f * 3.14159265f / 180.0f)) < 0.005f);

    /* Subsequent sample resumes normal differential ang_vel (~0.5 deg / 0.002 s = ~4.36 rad/s). */
    assert(lume_direct_imu_poll(qimu, 10, &p3) == LUME_IMU_OK);
    assert(p3.seq == 3u);
    assert(p3.ang_vel_rad_s[1] > 3.5f && p3.ang_vel_rad_s[1] < 5.5f);
    lume_direct_imu_destroy(qimu);
    printf("  [PASS] Watchdog without first packet and reopen diff/filter re-baseline\n");
}

int main(void)
{
    test_contract2_layout_and_profile_parsing();
    test_generic_hid_endpoint_matching();
    test_500hz_fusion_bias_recenter_and_prediction();
    test_bad_packets_and_unplug_recovery();
    test_slow_smooth_turn_does_not_corrupt_bias();
    test_bad_sample_preserves_timestamp_unwrap_and_overflow_guard();
    test_stall_reopen_q30_drift_and_one_euro();
    test_watchdog_without_first_packet_and_reopen_rebaseline();
    printf("[direct] ALL Direct-Plug 3DoF HID IMU tests passed.\n");
    return 0;
}
