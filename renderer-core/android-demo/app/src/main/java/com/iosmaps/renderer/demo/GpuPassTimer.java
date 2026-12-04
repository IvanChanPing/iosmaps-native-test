package com.iosmaps.renderer.demo;

import android.opengl.GLES20;
import android.opengl.GLES30;

/**
 * GPU time per drawing step (Claude 2026-12-04; user agreed "measure first" after the perfetto trace showed
 * frames waiting on the GPU but no per-step GPU timing).
 *
 * Uses GL_EXT_disjoint_timer_query TIME_ELAPSED_EXT queries (Khronos spec read 2026-12-04): only ONE query of this
 * target may be active at a time (BeginQuery while active = INVALID_OPERATION), so steps are timed back to back,
 * never nested. On ES 3.0 the core glBeginQuery/glEndQuery/glGetQueryObjectuiv accept the EXT token (spec issue 17).
 * Results arrive a few frames later; they are polled without blocking (QUERY_RESULT_AVAILABLE). If the driver reports
 * GPU_DISJOINT_EXT (clock change / preemption), every pending result is thrown away and counted as "disjoint".
 * On tiling GPUs (Adreno) TIME_ELAPSED is the sum of the binning and tile work between begin and end; tile
 * load/store may or may not be included (spec issue 18).
 *
 * Slots are reported as avg/max ms per frame in which the slot ran, once per gl log window.
 * GL thread only. reset() after a new EGL context (old query names are gone).
 */
final class GpuPassTimer {
    private static final int TIME_ELAPSED_EXT = 0x88BF;
    private static final int GPU_DISJOINT_EXT = 0x8FBB;
    private static final int POOL = 256;

    private final String[] names;
    private boolean checked, supported, split;
    private int[] free = new int[POOL];
    private int freeCount;
    // pending ring: query id, slot, frame number
    private final int[] pendId = new int[POOL], pendSlot = new int[POOL];
    private final long[] pendFrame = new long[POOL];
    private int pendHead, pendCount;
    private int activeSlot = -1, activeId;
    private long frameNo;
    // per-frame fold
    private long curFrame = -1;
    private final long[] curNs;
    // window totals
    private final long[] sumNs, maxNs, frames;
    private long disjointDrops, poolMisses, results;
    private final int[] one = new int[1];

    GpuPassTimer(String[] names) {
        this.names = names;
        curNs = new long[names.length]; sumNs = new long[names.length];
        maxNs = new long[names.length]; frames = new long[names.length];
    }

    /** New EGL context: forget query names (they died with the old context). */
    void reset() {
        checked = false; supported = false; freeCount = 0; pendHead = 0; pendCount = 0;
        activeSlot = -1; curFrame = -1;
        java.util.Arrays.fill(curNs, 0);
    }

    /** Call once per frame before any begin(). Polls finished results even when timing is switched off. */
    void frameStart(boolean enabled, boolean splitFrame) {
        if (!checked) {
            checked = true;
            String ext = GLES20.glGetString(GLES20.GL_EXTENSIONS);
            supported = ext != null && ext.contains("GL_EXT_disjoint_timer_query");
            if (supported) {
                GLES30.glGenQueries(POOL, free, 0);
                freeCount = POOL;
            }
            DiagLog.log("gpuTime supported=" + supported);
        }
        frameNo++;
        split = supported && enabled && splitFrame;
        if (supported) poll();
        enabledThisFrame = supported && enabled;
    }
    private boolean enabledThisFrame;

    boolean split() { return split; }

    /** Starts timing a slot. False (and no GL call) when off, unsupported, another slot is active, or pool empty. */
    boolean begin(int slot) {
        if (!enabledThisFrame || activeSlot >= 0) return false;
        if (freeCount == 0 || pendCount == POOL) { poolMisses++; return false; }
        activeId = free[--freeCount];
        GLES30.glBeginQuery(TIME_ELAPSED_EXT, activeId);
        activeSlot = slot;
        return true;
    }

    void end() {
        if (activeSlot < 0) return;
        GLES30.glEndQuery(TIME_ELAPSED_EXT);
        int at = (pendHead + pendCount) % POOL;
        pendId[at] = activeId; pendSlot[at] = activeSlot; pendFrame[at] = frameNo; pendCount++;
        activeSlot = -1;
    }

    private void poll() {
        GLES20.glGetIntegerv(GPU_DISJOINT_EXT, one, 0);
        if (one[0] != 0) {   // all in-flight results are unreliable: recycle them
            disjointDrops += pendCount;
            while (pendCount > 0) { free[freeCount++] = pendId[pendHead]; pendHead = (pendHead + 1) % POOL; pendCount--; }
            curFrame = -1; java.util.Arrays.fill(curNs, 0);
            return;
        }
        while (pendCount > 0) {
            int id = pendId[pendHead];
            GLES30.glGetQueryObjectuiv(id, GLES30.GL_QUERY_RESULT_AVAILABLE, one, 0);
            if (one[0] == 0) break;   // queries finish in submission order
            GLES30.glGetQueryObjectuiv(id, GLES30.GL_QUERY_RESULT, one, 0);
            long ns = one[0] & 0xffffffffL;   // 32-bit ns result: fine for steps under ~4 s
            long f = pendFrame[pendHead];
            if (f != curFrame) { fold(); curFrame = f; }
            curNs[pendSlot[pendHead]] += ns;
            results++;
            free[freeCount++] = id;
            pendHead = (pendHead + 1) % POOL; pendCount--;
        }
    }

    private void fold() {
        for (int i = 0; i < curNs.length; i++) {
            if (curNs[i] == 0) continue;
            sumNs[i] += curNs[i]; maxNs[i] = Math.max(maxNs[i], curNs[i]); frames[i]++;
            curNs[i] = 0;
        }
    }

    /** One log line for the finished window, then resets it. Null when unsupported. */
    String report(String config) {
        if (!supported) return null;
        StringBuilder b = new StringBuilder("gpuTime ").append(config);
        for (int i = 0; i < names.length; i++) {
            b.append(' ').append(names[i]).append('=');
            if (frames[i] == 0) b.append('-');
            else b.append(String.format(java.util.Locale.US, "%.2f/%.2f/%d", sumNs[i] / 1e6 / frames[i], maxNs[i] / 1e6, frames[i]));
            sumNs[i] = 0; maxNs[i] = 0; frames[i] = 0;
        }
        b.append(" results=").append(results).append(" disjoint=").append(disjointDrops).append(" poolMiss=").append(poolMisses)
                .append(" pending=").append(pendCount);
        results = 0; disjointDrops = 0; poolMisses = 0;
        return b.toString();
    }
}
