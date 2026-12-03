// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import android.view.Surface
import org.junit.Assert.assertArrayEquals
import org.junit.Test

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
}
