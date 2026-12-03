// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box;

import android.view.Surface;
import java.nio.charset.StandardCharsets;

/** One Vulkan runtime. Use every method on the render thread that called create. */
public final class LumeBox implements AutoCloseable {
    public static final int THEATER_ARC = 0;
    public static final int DUAL_ROW = 1;
    public static final int SKIPPED = 1;

    static {
        System.loadLibrary("lume_box_jni");
    }

    private final Thread owner = Thread.currentThread();
    private long handle;

    private LumeBox(long handle) { this.handle = handle; }

    /** The runtime copies and validates an external GlassesProfile JSON string. */
    public static LumeBox create(String profileJson) {
        if (profileJson == null || profileJson.length() > 4096) {
            throw new IllegalArgumentException("Expected a GlassesProfile of at most 4096 bytes");
        }
        long handle = nativeCreate(profileJson.getBytes(StandardCharsets.UTF_8));
        if (handle == -2) throw new IllegalArgumentException("Invalid GlassesProfile");
        if (handle <= 0) throw new IllegalStateException("LumeBox create status " + handle);
        return new LumeBox(handle);
    }

    private void checkThread() {
        if (Thread.currentThread() != owner) throw new IllegalStateException("Wrong render thread");
    }

    private static void check(int status) {
        if (status < 0) throw new IllegalStateException("LumeBox status " + status);
    }

    /** Null detaches; replacing the Surface waits for the old GPU work. */
    public void setSurface(Surface surface) {
        checkThread();
        check(nativeSetSurface(handle, surface));
    }

    public void setLayout(int layout) {
        checkThread();
        check(nativeLayout(handle, layout));
    }

    public void recenter() {
        checkThread();
        check(nativeRecenter(handle));
    }

    public boolean supportsVideo() {
        checkThread();
        return nativeSupportsVideo(handle);
    }

    /** Declares a tile in the standalone scene; both dimensions must be positive. */
    public void setTile(int tileId, int width, int height) {
        checkThread();
        if (width <= 0 || height <= 0) throw new IllegalArgumentException("Invalid tile dimensions");
        check(nativeTile(handle, tileId, width, height));
    }

    /** Removes a tile and drains its RTC leases. */
    public void removeTile(int tileId) {
        checkThread();
        check(nativeTile(handle, tileId, 0, 0));
    }

    /** Bind a matching LumeRtc tile ID, or 0 to unbind. Stop/destroy RTC after unbinding. */
    public void bindRtcTile(int tileId, long rtcHandle) {
        checkThread();
        check(nativeBindRtcTile(handle, tileId, rtcHandle));
    }

    /** Generic head-coordinate gyro and proper acceleration, on the monotonic clock. */
    public void pushImu(float gx, float gy, float gz, float ax, float ay, float az, long monotonicNs) {
        checkThread();
        check(nativeImu(handle, gx, gy, gz, ax, ay, az, monotonicNs));
    }

    public int frame(long nowNs, long nextVsyncNs) {
        checkThread();
        int status = nativeFrame(handle, nowNs, nextVsyncNs);
        check(status);
        return status;
    }

    @Override public void close() {
        checkThread();
        if (handle == 0) return;
        int status = nativeDestroy(handle);
        if (status != -3) handle = 0;
        check(status);
    }

    private static native long nativeCreate(byte[] profileJson);
    private static native int nativeDestroy(long handle);
    private static native int nativeSetSurface(long handle, Surface surface);
    private static native int nativeImu(long handle, float gx, float gy, float gz,
            float ax, float ay, float az, long timestamp);
    private static native int nativeLayout(long handle, int layout);
    private static native int nativeRecenter(long handle);
    private static native int nativeTile(long handle, int tile, int width, int height);
    private static native int nativeBindRtcTile(long handle, int tile, long rtc);
    private static native boolean nativeSupportsVideo(long handle);
    private static native int nativeFrame(long handle, long now, long vsync);
}
