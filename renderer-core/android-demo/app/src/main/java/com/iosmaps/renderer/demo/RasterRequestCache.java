package com.iosmaps.renderer.demo;

import java.util.HashSet;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.Set;
import java.util.function.Consumer;

/** Purpose: bound raster work without letting unconsumed results block changed viewport demand.
 * Invocation: LabelRasterQueue under its existing monitor; no internal threads or graphics calls.
 * Contract: active requests are never evicted. At capacity, a new key reclaims the oldest completed
 * result synchronously through the owner's recycler. Duplicate requests coalesce; take transfers
 * ownership without recycling. All mutations require the same caller lock, including completion.
 * Verification: saturated completed/active transitions using actual saved-tile road names.
 */
final class RasterRequestCache<T> {
    private final int limit;
    private final Consumer<T> recycle;
    private final HashSet<String> pending = new HashSet<>();
    private final LinkedHashMap<String, T> ready = new LinkedHashMap<>();
    RasterRequestCache(int limit, Consumer<T> recycle) {
        if (limit <= 0) throw new IllegalArgumentException("Raster request limit");
        this.limit = limit; this.recycle = java.util.Objects.requireNonNull(recycle);
    }
    boolean begin(String key) {
        if (pending.contains(key)) return false;
        if (pending.size() >= limit && !recycleOldestReady()) return false;
        return pending.add(key);
    }
    // Purpose/invocation: reclaim completed storage for either count or byte-budget admission.
    // Contract: caller holds owner lock; false preserves all active work when no result is ready.
    // Verification: byte-pressure cleanup and active-only saturation in the host demand regression.
    boolean recycleOldestReady() {
        Iterator<Map.Entry<String, T>> it = ready.entrySet().iterator();
        if (!it.hasNext()) return false;
        Map.Entry<String, T> old = it.next();
        pending.remove(old.getKey()); T value = old.getValue(); it.remove(); recycle.accept(value);
        return true;
    }
    void complete(String key, T value) {
        if (!pending.contains(key) || ready.containsKey(key)) throw new IllegalStateException("Unowned raster completion");
        ready.put(key, java.util.Objects.requireNonNull(value));
    }
    T take(String key) {
        T value = ready.remove(key);
        if (value != null) pending.remove(key);
        return value;
    }
    void cancel(String key) {
        if (ready.containsKey(key)) throw new IllegalStateException("Completed raster cancellation");
        pending.remove(key);
    }
    void retain(Set<String> wanted) {
        Iterator<Map.Entry<String, T>> it = ready.entrySet().iterator();
        while (it.hasNext()) {
            Map.Entry<String, T> entry = it.next();
            if (wanted.contains(entry.getKey())) continue;
            pending.remove(entry.getKey()); T value = entry.getValue(); it.remove(); recycle.accept(value);
        }
    }
    void clear() {
        for (T value : ready.values()) recycle.accept(value);
        ready.clear(); pending.clear();
    }
    int size() { return pending.size(); }
    int readyCount() { return ready.size(); }
}
