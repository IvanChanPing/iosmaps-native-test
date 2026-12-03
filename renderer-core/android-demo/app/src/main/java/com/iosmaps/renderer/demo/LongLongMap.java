package com.iosmaps.renderer.demo;

/** Purpose: TilePath.gpuId -> native GPU path id without boxing.
 * Why: NativeGpuRenderer.path() ran Map<Long, Long>.get for every drawn path every frame (~500/frame),
 * allocating a Long each time; with the heap near its 256 MB limit that was the allocation that
 * failed (imelog 2026-12-03 22:30, NativeGpuRenderer.path:504). GL-thread only; no removals needed
 * (a tile's whole map is dropped on eviction). */
final class LongLongMap {
    static final long MISSING = Long.MIN_VALUE;
    private long[] keys = new long[16], values = new long[16];
    private boolean[] used = new boolean[16];
    private int size;

    long get(long key) {
        int mask = keys.length - 1, i = slot(key, mask);
        while (used[i]) { if (keys[i] == key) return values[i]; i = (i + 1) & mask; }
        return MISSING;
    }
    boolean containsKey(long key) { return get(key) != MISSING; }
    void put(long key, long value) {
        if (value == MISSING) throw new IllegalArgumentException("Reserved GPU id");
        if ((size + 1) * 2 > keys.length) grow();
        int mask = keys.length - 1, i = slot(key, mask);
        while (used[i]) { if (keys[i] == key) { values[i] = value; return; } i = (i + 1) & mask; }
        used[i] = true; keys[i] = key; values[i] = value; size++;
    }
    void forEachValue(java.util.function.LongConsumer consumer) {
        for (int i = 0; i < keys.length; i++) if (used[i]) consumer.accept(values[i]);
    }
    int size() { return size; }
    private void grow() {
        long[] oldKeys = keys, oldValues = values; boolean[] oldUsed = used;
        keys = new long[oldKeys.length * 2]; values = new long[oldKeys.length * 2]; used = new boolean[oldKeys.length * 2];
        size = 0;
        for (int i = 0; i < oldKeys.length; i++) if (oldUsed[i]) put(oldKeys[i], oldValues[i]);
    }
    private static int slot(long key, int mask) { return (int) ((key * 0x9E3779B97F4A7C15L) >>> 40) & mask; }
}
