/* SPDX-License-Identifier: GPL-3.0-only */

#include "lume_direct_imu.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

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

    /* Phase 1: 400 samples @ 500 Hz (0.8 s) stationary with constant 2.0 deg/s yaw bias. */
    const float bias_z_dps = 2.0f;
    const float accel_enu_g[3] = {0.0f, 0.0f, 1.0f}; /* +Z up in ENU -> +Y up in head RUB */
    const float gyro_bias_enu_dps[3] = {0.0f, 0.0f, bias_z_dps};
    uint32_t ts_us = 1000000u;
    LumePoseSample pose;
    memset(&pose, 0, sizeof(pose));

    for (int i = 0; i < 400; ++i) {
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
    assert(fabsf(stats.gyro_bias_rad_s[1] - expected_bias_rad) < 0.005f);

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

int main(void)
{
    test_contract2_layout_and_profile_parsing();
    test_generic_hid_endpoint_matching();
    test_500hz_fusion_bias_recenter_and_prediction();
    test_bad_packets_and_unplug_recovery();
    printf("[direct] ALL Direct-Plug 3DoF HID IMU tests passed.\n");
    return 0;
}
