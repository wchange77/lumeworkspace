// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import android.view.Surface
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import kotlin.math.sqrt

class ImuFeedTest {
    @Test fun gravityPointsUpWithEveryBuiltInSensorRotation() {
        val g = 9.8f
        val poses = mapOf(
            Surface.ROTATION_0 to floatArrayOf(0f, g, 0f),
            Surface.ROTATION_90 to floatArrayOf(g, 0f, 0f),
            Surface.ROTATION_180 to floatArrayOf(0f, -g, 0f),
            Surface.ROTATION_270 to floatArrayOf(-g, 0f, 0f),
        )
        for ((rotation, gravity) in poses) {
            toHeadAxes(rotation, false, 0f, 0f, 1f, gravity[0], gravity[1], gravity[2]) { x, y, z, ax, ay, az ->
                assertArrayEquals("rotation $rotation", floatArrayOf(0f, 0f, 1f, 0f, g, 0f),
                    floatArrayOf(x, y, z, ax, ay, az), 0f)
            }
        }
    }

    @Test fun externalSensorAxesAreIndependentOfDisplayRotation() {
        for (rotation in Surface.ROTATION_0..Surface.ROTATION_270) {
            toHeadAxes(rotation, true, 1f, 2f, 3f, -4f, 5f, -6f) { x, y, z, ax, ay, az ->
                assertArrayEquals("rotation $rotation", floatArrayOf(1f, 2f, 3f, -4f, 5f, -6f),
                    floatArrayOf(x, y, z, ax, ay, az), 0f)
            }
        }
    }

    @Test fun flatDeskBoxGravityLevelsToPositiveYAndRestoresWhenLiftedUpright() {
        val alignment = MountingAlignment()
        var resetCount = 0
        val out = FloatArray(6)

        // Box lying flat on desk: gravity along +Z (~9.81 m/s^2).
        alignment.align(false, 0f, 0f, 0f, -0.45f, 0.32f, 9.83f, 1_000_000L, { resetCount++ }) {
                gx, gy, gz, ax, ay, az ->
            out[0] = gx; out[1] = gy; out[2] = gz; out[3] = ax; out[4] = ay; out[5] = az
        }
        assertFalse(alignment.isIdentity)
        val expectedMag = sqrt(0.45f * 0.45f + 0.32f * 0.32f + 9.83f * 9.83f)
        assertEquals(0f, out[3], 1e-3f)
        assertEquals(expectedMag, out[4], 1e-3f)
        assertEquals(0f, out[5], 1e-3f)
        assertEquals(0, resetCount)

        // Lifting upright briefly (< 400 ms) does not reset yet.
        alignment.align(false, 0f, 0f, 0f, 0f, 9.81f, 0f, 100_000_000L, { resetCount++ }) { _, _, _, _, _, _ -> }
        assertFalse(alignment.isIdentity)
        assertEquals(0, resetCount)

        // Sustaining upright posture >= 400 ms auto-restores identity and triggers yaw recenter.
        alignment.align(false, 0.1f, 0.2f, 0.3f, 0f, 9.81f, 0f, 600_000_000L, { resetCount++ }) {
                gx, gy, gz, ax, ay, az ->
            out[0] = gx; out[1] = gy; out[2] = gz; out[3] = ax; out[4] = ay; out[5] = az
        }
        assertTrue(alignment.isIdentity)
        assertEquals(1, resetCount)
        assertArrayEquals(floatArrayOf(0.1f, 0.2f, 0.3f, 0f, 9.81f, 0f), out, 1e-4f)
    }

    @Test fun uprightStartupKeepsIdentityAndRecenterLevelsReclinedPosture() {
        val alignment = MountingAlignment()
        val out = FloatArray(6)

        alignment.align(false, 0f, 0f, 0f, 0f, 9.81f, 0f, 1_000_000L, {}) {
                gx, gy, gz, ax, ay, az ->
            out[0] = gx; out[1] = gy; out[2] = gz; out[3] = ax; out[4] = ay; out[5] = az
        }
        assertTrue(alignment.isIdentity)
        assertArrayEquals(floatArrayOf(0f, 0f, 0f, 0f, 9.81f, 0f), out, 1e-4f)

        // Reclined 45 deg + manual Recenter levels gravity to +Y.
        alignment.requestRecenter()
        val diag = 9.81f / sqrt(2f)
        alignment.align(false, 0f, 0f, 0f, 0f, diag, diag, 2_000_000L, {}) {
                gx, gy, gz, ax, ay, az ->
            out[0] = gx; out[1] = gy; out[2] = gz; out[3] = ax; out[4] = ay; out[5] = az
        }
        assertFalse(alignment.isIdentity)
        assertEquals(0f, out[3], 1e-3f)
        assertEquals(9.81f, out[4], 1e-3f)
        assertEquals(0f, out[5], 1e-3f)
    }

    @Test fun manualRecenterAt25DegReclineDoesNotAutoCancel() {
        val alignment = MountingAlignment()
        var resetCount = 0
        // 25 deg tilt: cos(25 deg) = 0.9063 (between old 0.85 and 0.96 thresholds).
        val ay = 9.81f * 0.9063f
        val az = 9.81f * 0.4226f
        alignment.requestRecenter()
        alignment.align(false, 0f, 0f, 0f, 0f, ay, az, 1_000_000L, { resetCount++ }) { _, _, _, _, _, _ -> }
        assertFalse(alignment.isIdentity)

        // Holding 25 deg recline for > 1 second must keep calibration active.
        alignment.align(false, 0f, 0f, 0f, 0f, ay, az, 1_500_000_000L, { resetCount++ }) { _, _, _, _, _, _ -> }
        assertFalse(alignment.isIdentity)
        assertEquals(0, resetCount)

        // Lifting genuinely upright (> 0.97) for >= 400 ms restores identity.
        alignment.align(false, 0f, 0f, 0f, 0f, 9.81f, 0f, 2_000_000_000L, { resetCount++ }) { _, _, _, _, _, _ -> }
        alignment.align(false, 0f, 0f, 0f, 0f, 9.81f, 0f, 2_500_000_000L, { resetCount++ }) { _, _, _, _, _, _ -> }
        assertTrue(alignment.isIdentity)
        assertEquals(1, resetCount)
    }

    @Test fun uprightRestoreHandlesZeroTimestampShakingAndBackwardClock() {
        val alignment = MountingAlignment()
        var resetCount = 0
        // Calibrate flat on desk.
        alignment.align(false, 0f, 0f, 0f, 0f, 0f, 9.81f, 0L, { resetCount++ }) { _, _, _, _, _, _ -> }
        assertFalse(alignment.isIdentity)

        // Start upright hold at literal timestamp 0L, then shake (out-of-range mag) -> timer resets.
        alignment.align(false, 0f, 0f, 0f, 0f, 9.81f, 0f, 0L, { resetCount++ }) { _, _, _, _, _, _ -> }
        alignment.align(false, 0f, 0f, 0f, 0f, 15.0f, 0f, 200_000_000L, { resetCount++ }) { _, _, _, _, _, _ -> }
        alignment.align(false, 0f, 0f, 0f, 0f, 9.81f, 0f, 500_000_000L, { resetCount++ }) { _, _, _, _, _, _ -> }
        assertFalse(alignment.isIdentity)
        assertEquals(0, resetCount)

        // Backward clock jump resets the hold start instead of triggering early.
        alignment.align(false, 0f, 0f, 0f, 0f, 9.81f, 0f, 300_000_000L, { resetCount++ }) { _, _, _, _, _, _ -> }
        alignment.align(false, 0f, 0f, 0f, 0f, 9.81f, 0f, 650_000_000L, { resetCount++ }) { _, _, _, _, _, _ -> }
        assertFalse(alignment.isIdentity)
        assertEquals(0, resetCount)

        // Sustained 400 ms after the reset completes restore.
        alignment.align(false, 0f, 0f, 0f, 0f, 9.81f, 0f, 750_000_000L, { resetCount++ }) { _, _, _, _, _, _ -> }
        assertTrue(alignment.isIdentity)
        assertEquals(1, resetCount)
    }

    @Test fun externalHeadSensorNeverAppliesMountingRemap() {
        val alignment = MountingAlignment()
        val out = FloatArray(6)
        alignment.align(true, 1f, 2f, 3f, 0f, 0f, 9.81f, 1_000_000L, {}) {
                gx, gy, gz, ax, ay, az ->
            out[0] = gx; out[1] = gy; out[2] = gz; out[3] = ax; out[4] = ay; out[5] = az
        }
        assertTrue(alignment.isIdentity)
        assertArrayEquals(floatArrayOf(1f, 2f, 3f, 0f, 0f, 9.81f), out, 1e-5f)
    }

    @Test fun orderGyroCandidatesPrioritizesDynamicThenSecondaryStaticThenDefault() {
        data class FakeSensor(val id: String, val wakeUp: Boolean = false)

        val defaultGyro = FakeSensor("board-gyro")
        val wakeupGyro = FakeSensor("board-gyro-wakeup", wakeUp = true)
        val secondaryGyro = FakeSensor("head-gyro-static")
        val dynamicGyro = FakeSensor("usb-gyro-dynamic")

        val ordered = orderGyroCandidates(
            dynamicSensors = listOf(dynamicGyro),
            allStaticSensors = listOf(defaultGyro, wakeupGyro, secondaryGyro),
            defaultSensor = defaultGyro,
        ) { it.wakeUp }

        assertEquals(
            listOf(
                GyroCandidate(dynamicGyro, GyroCandidateSource.DYNAMIC),
                GyroCandidate(secondaryGyro, GyroCandidateSource.SECONDARY_STATIC),
                GyroCandidate(defaultGyro, GyroCandidateSource.DEFAULT_STATIC),
            ),
            ordered,
        )
        assertTrue(ordered[0].isExternalHeadFrame)
        assertTrue(ordered[1].isExternalHeadFrame)
        assertFalse(ordered[2].isExternalHeadFrame)
    }

    @Test fun orderGyroCandidatesIgnoresWakeUpAliasAndDeduplicates() {
        data class FakeSensor(val id: String, val wakeUp: Boolean = false)

        val defaultGyro = FakeSensor("board-gyro")
        val wakeupGyro = FakeSensor("board-gyro-wakeup", wakeUp = true)

        val onlyBuiltIn = orderGyroCandidates(
            dynamicSensors = emptyList(),
            allStaticSensors = listOf(defaultGyro, wakeupGyro, defaultGyro),
            defaultSensor = defaultGyro,
        ) { it.wakeUp }

        assertEquals(
            listOf(GyroCandidate(defaultGyro, GyroCandidateSource.DEFAULT_STATIC)),
            onlyBuiltIn,
        )

        val duplicatedDynamic = orderGyroCandidates(
            dynamicSensors = listOf(defaultGyro),
            allStaticSensors = listOf(defaultGyro),
            defaultSensor = defaultGyro,
        ) { it.wakeUp }

        assertEquals(
            listOf(GyroCandidate(defaultGyro, GyroCandidateSource.DYNAMIC)),
            duplicatedDynamic,
        )
    }

    @Test fun selectNonDefaultStaticSensorsFindsSecondaryTiltWithoutWakeUpOrDefault() {
        data class FakeSensor(val id: String, val wakeUp: Boolean = false)

        val defaultAccel = FakeSensor("board-accel")
        val wakeupAccel = FakeSensor("board-accel-wakeup", wakeUp = true)
        val headAccel = FakeSensor("head-accel")

        val selected = selectNonDefaultStaticSensors(
            allStaticSensors = listOf(defaultAccel, wakeupAccel, headAccel, headAccel),
            defaultSensor = defaultAccel,
        ) { it.wakeUp }

        assertEquals(listOf(headAccel), selected)
    }

    @Test fun gyroSourceSelectorKeepsDefaultAliveUntilSecondaryEmitsAndDemotesOnSilence() {
        val selector = GyroSourceSelector(promotionTimeoutNs = 500_000_000L)

        // When secondary static gyro never emits (stub HAL), default static gyro keeps flowing.
        assertTrue(selector.shouldEmit(GyroCandidateSource.DEFAULT_STATIC, 1_000_000_000L))

        // First live event from secondary static gyro promotes it and suppresses default.
        assertTrue(selector.shouldEmit(GyroCandidateSource.SECONDARY_STATIC, 1_010_000_000L))
        assertFalse(selector.shouldEmit(GyroCandidateSource.DEFAULT_STATIC, 1_015_000_000L))

        // Dynamic gyro outranks secondary static gyro when live.
        assertTrue(selector.shouldEmit(GyroCandidateSource.DYNAMIC, 1_020_000_000L))
        assertFalse(selector.shouldEmit(GyroCandidateSource.SECONDARY_STATIC, 1_025_000_000L))
        assertFalse(selector.shouldEmit(GyroCandidateSource.DEFAULT_STATIC, 1_025_000_000L))

        // After > 500 ms silence from dynamic and secondary, default automatically resumes.
        assertTrue(selector.shouldEmit(GyroCandidateSource.DEFAULT_STATIC, 1_530_000_000L))
    }
}
