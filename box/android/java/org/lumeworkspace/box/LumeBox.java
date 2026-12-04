// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box;

import android.view.Surface;
import java.nio.charset.StandardCharsets;

/** One Vulkan runtime. Use every method on the render thread that called create. */
public final class LumeBox implements AutoCloseable {
    public static final int THEATER_ARC = 0;
    public static final int DUAL_ROW = 1;
    public static final int SKIPPED = 1;
    private static final int HUB_ERROR = -4;
    public static final int SCENE_SUBMITTED = 0, PRESENT_ACCEPTED = 1, DISPLAY_SKIPPED = 2;
    public static final int DECODE_READY_NS = 3, SCENE_SUBMIT_NS = 4, PRESENT_REQUEST_NS = 5;
    public static final int SAMPLE_TILE_ID = 6, SAMPLE_FRAME_SEQ = 7, PRESENTATION_FIELDS = 8;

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

    /** Configures layout, distance (0.25..16.0 m) and scale (0.25..3.0); eases over 250 ms. */
    public void setWorkspace(int layout, float distanceM, float scale) {
        checkThread();
        if (!Float.isFinite(distanceM) || distanceM < 0.25f || distanceM > 16.0f
                || !Float.isFinite(scale) || scale < 0.25f || scale > 3.0f) {
            throw new IllegalArgumentException("Workspace distance or scale out of range");
        }
        check(nativeWorkspace(handle, layout, distanceM, scale));
    }

    public void recenter() {
        checkThread();
        check(nativeRecenter(handle));
    }

    public boolean supportsVideo() {
        checkThread();
        return nativeSupportsVideo(handle);
    }

    public static byte[] scenePublicKey(byte[] seed) {
        byte[] publicKey = new byte[32];
        check(nativeScenePublicKey(seed, publicKey));
        return publicKey;
    }

    /** Authenticates the watch and command sockets with the app-private scene identity. */
    public boolean attachHub(String socketPath, byte[] seed) {
        checkThread();
        int status = nativeAttachHub(handle, socketPath.getBytes(StandardCharsets.UTF_8), seed);
        if (status == HUB_ERROR) return false;
        check(status);
        return true;
    }

    public void detachHub() {
        checkThread();
        check(nativeAttachHub(handle, null, null));
    }

    /** A registered receiver that went offline since the last drain, or zero. */
    public long takeOfflineTile() {
        checkThread();
        long id = nativeTakeOfflineTile(handle);
        if (id < 0) check((int) id);
        return id;
    }

    /** Enables CLOCK_MONOTONIC stage samples for the last accepted present. Off by default. */
    public void setStageTiming(boolean enabled) {
        checkThread();
        check(nativeSetStageTiming(handle, enabled));
    }

    /** Fills PRESENTATION_FIELDS longs. A zero timestamp means that stage has no sample. */
    public void getPresentationStats(long[] out) {
        checkThread();
        check(nativePresentationStats(handle, out));
    }

    public static final class HubDisconnectedException extends IllegalStateException {}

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

    /** Starts and binds a loopback H.264 receiver. The int carries the unsigned wire ID.
     * Returns its TCP port or zero when the hardware receiver is unavailable. */
    public int openLoopbackReceiver(int tileId, int width, int height) {
        checkThread();
        int port = nativeOpenReceiver(handle, tileId, width, height);
        check(port);
        return port;
    }

    /** Generic head-coordinate gyro and proper acceleration, on the monotonic clock. */
    public void pushImu(float gx, float gy, float gz, float ax, float ay, float az, long monotonicNs) {
        checkThread();
        check(nativeImu(handle, gx, gy, gz, ax, ay, az, monotonicNs));
    }

    public int frame(long nowNs, long nextVsyncNs) {
        checkThread();
        int status = nativeFrame(handle, nowNs, nextVsyncNs);
        if (status == HUB_ERROR) throw new HubDisconnectedException();
        check(status);
        return status;
    }

    /** A busy receiver still owns its handle and must be retried on this thread. */
    public boolean tryClose() {
        checkThread();
        if (handle == 0) return true;
        int status = nativeDestroy(handle);
        if (status == -3) return false;
        handle = 0;
        check(status);
        return true;
    }

    @Override public void close() {
        if (!tryClose()) check(-3);
    }

    private static native long nativeCreate(byte[] profileJson);
    private static native int nativeDestroy(long handle);
    private static native int nativeScenePublicKey(byte[] seed, byte[] publicKey);
    private static native int nativeAttachHub(long handle, byte[] path, byte[] seed);
    private static native long nativeTakeOfflineTile(long handle);
    private static native int nativeSetStageTiming(long handle, boolean enabled);
    private static native int nativePresentationStats(long handle, long[] out);
    private static native int nativeSetSurface(long handle, Surface surface);
    private static native int nativeImu(long handle, float gx, float gy, float gz,
            float ax, float ay, float az, long timestamp);
    private static native int nativeLayout(long handle, int layout);
    private static native int nativeWorkspace(long handle, int layout, float distanceM, float scale);
    private static native int nativeRecenter(long handle);
    private static native int nativeTile(long handle, int tile, int width, int height);
    private static native int nativeBindRtcTile(long handle, int tile, long rtc);
    private static native int nativeOpenReceiver(long handle, int tile, int width, int height);
    private static native boolean nativeSupportsVideo(long handle);
    private static native int nativeFrame(long handle, long now, long vsync);
}
