// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.rtc;

import java.nio.ByteBuffer;

/**
 * JNI binding of liblume_rtc.so: one decode tile = Contract 1 frame pool + hardware decoder
 * (AMediaCodec to AHardwareBuffer) + optional network AU receiver. Semantics, threading and
 * lifecycle are those of rtc/include/lume_rtc_android.h; native side in rtc/src/lume_rtc_jni.c.
 *
 * <p>Status codes: 0 = ok, 1 = a frame was returned, negative = -errno. A handle is an opaque
 * table slot + generation, not a pointer: every call with an unknown, stale or destroyed handle
 * returns -22 (EINVAL) and touches nothing. While {@link #nativeDestroy} runs, other calls on that
 * tile return -16 (EBUSY). At most 16 tiles exist at once.
 *
 * <p>Threading: {@link #nativeStart}, {@link #nativeSetVisibility} and {@link #nativeStop} are
 * control calls. The native side serializes them per tile (a second control call on the same tile
 * waits until the first returns), so they may come from any thread, but their order is then the
 * order in which they win that wait: callers that need a definite final visibility must order the
 * calls themselves. {@link #nativePushAu} from one decode thread (only without a receiver);
 * {@link #nativeConsumeLatest} and {@link #nativeReleaseFrame} on the render thread;
 * {@link #nativeGetStats} on any thread; {@link #nativeDestroy} once the others have returned.
 */
public final class LumeRtc {
    static {
        System.loadLibrary("lume_rtc");
    }

    private LumeRtc() {}

    public static final int CODEC_H264 = 1;
    public static final int CODEC_H265 = 2;

    public static final int VISIBILITY_HIDDEN = 0;
    public static final int VISIBILITY_PERIPHERAL = 1;
    public static final int VISIBILITY_FOCUS = 2;

    public static final int TRANSPORT_NONE = 0;
    public static final int TRANSPORT_UDP = 1;
    public static final int TRANSPORT_TCP = 2;

    /** Fields of the record filled by {@link #nativeConsumeLatest}. */
    public static final int FRAME_TOKEN = 0;
    public static final int FRAME_AHARDWAREBUFFER = 1; // AHardwareBuffer*, for native code in this process
    public static final int FRAME_SEQ = 2;
    public static final int FRAME_WIDTH = 3;
    public static final int FRAME_HEIGHT = 4;
    public static final int FRAME_CAPTURE_TS_US = 5;
    public static final int FRAME_DECODE_DONE_TS_US = 6;
    public static final int FRAME_FIELDS = 7;

    /** Fields of the record filled by {@link #nativeGetStats}. */
    public static final int STAT_STARTED = 0;
    public static final int STAT_FRAMES_SUBMITTED = 1;
    public static final int STAT_DROPPED_FULL = 2;
    public static final int STAT_DROPPED_PAUSED = 3;
    public static final int STAT_OUTSTANDING = 4;
    public static final int STAT_READY_P50_US = 5;
    public static final int STAT_READY_P99_US = 6;
    public static final int STAT_READY_MAX_US = 7;
    public static final int STAT_IDR_REQUESTS = 8;
    public static final int STAT_DECODE_ERRORS = 9;
    public static final int STAT_RESUMES = 10;
    public static final int STAT_RESUME_MAX_US = 11;
    public static final int STAT_RESUMES_OVER_BUDGET = 12;
    public static final int STAT_AUS_DECODED = 13;
    public static final int STAT_AUS_HIDDEN = 14;
    public static final int STAT_AUS_GATED = 15;
    public static final int STAT_POOL_IN_FLIGHT = 16;
    public static final int STAT_POOL_CONSUMED = 17;
    public static final int STAT_RX_PORT = 18;
    public static final int STAT_RX_PACKETS = 19;
    public static final int STAT_RX_AUS_DELIVERED = 20;
    public static final int STAT_RX_AUS_INCOMPLETE = 21;
    public static final int STAT_RX_LATE_PACKETS = 22;
    public static final int STAT_RX_REJECTED = 23;
    public static final int STAT_RX_KEY_REQUESTS_SENT = 24;
    public static final int STATS_FIELDS = 25;

    /**
     * Creates a tile (pool + optional receiver; the decoder opens in {@link #nativeStart}).
     * rxBindAddr null = loopback. Returns the handle.
     *
     * @throws IllegalArgumentException on a bad argument
     * @throws IllegalStateException if the native create fails (message carries -errno)
     */
    public static native long nativeCreate(int tileId, int codec, int width, int height, int maxWidth,
            int maxHeight, int visibility, int rxTransport, String rxBindAddr, int rxPort);

    /** Opens the hardware decoder and starts the receiver. -19 (ENODEV): no hardware decoder. */
    public static native int nativeStart(long tile);

    /**
     * One Annex-B access unit from a direct ByteBuffer. Only for tiles without a receiver. seq
     * (strictly increasing, below 2^53) and captureTsUs (CLOCK_MONOTONIC) must not be negative.
     */
    public static native int nativePushAu(long tile, long seq, long captureTsUs, ByteBuffer au, int offset,
            int length);

    /**
     * Hidden stops decoding and releases the decoder; peripheral or focus reopens it and asks for a
     * key frame. Serialized with the other control calls on this tile.
     */
    public static native void nativeSetVisibility(long tile, int visibility);

    /** Takes the newest frame into out (length >= FRAME_FIELDS): 1, 0 = none, or -errno. */
    public static native int nativeConsumeLatest(long tile, long[] out);

    /** Gives a frame back once the GPU is done with it. */
    public static native int nativeReleaseFrame(long tile, long token);

    /** Fills up to STATS_FIELDS counters; returns how many. */
    public static native int nativeGetStats(long tile, long[] out);

    public static native void nativeStop(long tile);

    /**
     * -16 (EBUSY) while frames are still held or another call on this tile is in flight: let them
     * finish and call again. Afterwards the handle is stale.
     */
    public static native int nativeDestroy(long tile);
}
