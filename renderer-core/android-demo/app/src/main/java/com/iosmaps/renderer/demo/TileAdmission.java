package com.iosmaps.renderer.demo;

import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.function.ToLongFunction;

/** Purpose: stop variable-size prefetched tiles from evicting and immediately reloading one another.
 * Invocation: TileStore plans loads and checks actual completed bytes before LRU publication.
 * Contract: UI-thread metadata only, bounded by the current wanted keys; no geometry or IO retained.
 * Visible keys always remain admissible. Every preceding priority key reserves bytes, including
 * in-flight/missing keys, so a lower-priority load cannot consume its promised space. Measured sizes
 * survive eviction until demand or dataset changes; the caller supplies the existing unknown-size average.
 * Verification: TileAdmissionHostTest uses captured tile sizes and changing capacity/completion order;
 * these are host policy checks, not Android rendering or phone blanking verification. */
final class TileAdmission {
    private final Map<TileKey, Long> measured = new HashMap<>();

    void retain(Set<TileKey> wanted) { measured.keySet().retainAll(wanted); }
    void remember(TileKey key, long bytes) { measured.put(key, Math.max(1, bytes)); }
    void clear() { measured.clear(); }
    /** Last measured decoded size of this key, else the caller's estimate (MemoryGovernor job reservation, 2026-12-08). */
    long measuredOr(TileKey key, long fallback) { return measured.getOrDefault(key, Math.max(1, fallback)); }

    /** Purpose: compute a stable admitted prefix using current residency and remembered missing sizes.
     * Invocation: TileStore before starting work and after learning a completion's actual size.
     * Contract: priority is deduplicated and visible-first; resident sizes supersede remembered values.
     * Saturating addition keeps malformed/very large estimates from wrapping into spare capacity.
     * Verification: host cases cover immediate eviction, parallel reservations, reprioritization and overflow. */
    Set<TileKey> plan(List<TileKey> priority, Set<TileKey> visible, long capacity, long unknownBytes,
            ToLongFunction<TileKey> residentBytes) {
        Set<TileKey> admitted = new HashSet<>();
        long used = 0;
        for (TileKey key : priority) {
            long resident = residentBytes.applyAsLong(key);
            if (resident > 0) remember(key, resident);
            long bytes = measured.getOrDefault(key, Math.max(1, unknownBytes));
            used = bytes > Long.MAX_VALUE - used ? Long.MAX_VALUE : used + bytes;
            if (visible.contains(key) || used <= capacity) admitted.add(key);
        }
        return admitted;
    }
}
