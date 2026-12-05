package com.iosmaps.renderer.demo;

import java.util.List;
import java.util.Map;
import java.util.Set;

/** Purpose: check the production admission owner against the byte-size loss behind real disk reloads.
 * Invocation: host javac/java with TileKey.java and TileAdmission.java; no Android compilation.
 * Contract: captured XYZ/byte measurements are metadata inputs, never substitute rendered map data.
 * The assertions exercise repeated planning, concurrent reservations and actual-size completion gates;
 * they establish cache policy behavior only. Phone loading/blanking and UI remain separately untested. */
public final class TileAdmissionHostTest {
    private static final TileKey VISIBLE = new TileKey(14, 4825, 6156);
    private static final TileKey PARENT = new TileKey(12, 1206, 1539);
    private static final TileKey COARSE = new TileKey(10, 301, 384);
    // Recorded c86b125 phone session: cache eviction and decodedCache done lines, 2026-12-05 11:20 UTC.
    private static final long VISIBLE_BYTES = 12406542, PARENT_BYTES = 13089096, COARSE_BYTES = 3412314;
    private static final long UNKNOWN_BYTES = 3L << 20;
    private static final List<TileKey> PRIORITY = List.of(VISIBLE, PARENT, COARSE);

    private static void check(boolean value, String message) {
        if (!value) throw new AssertionError(message);
    }
    private static Set<TileKey> plan(TileAdmission admission, long capacity, Map<TileKey, Long> resident) {
        return admission.plan(PRIORITY, Set.of(VISIBLE), capacity, UNKNOWN_BYTES,
                key -> resident.getOrDefault(key, 0L));
    }
    private static void evictionAndCompletion() {
        TileAdmission admission = new TileAdmission();
        long capacity = VISIBLE_BYTES + PARENT_BYTES;
        check(plan(admission, capacity, Map.of(VISIBLE, VISIBLE_BYTES)).contains(COARSE),
                "initial unknown sizes may admit speculation");
        admission.remember(PARENT, PARENT_BYTES);
        admission.remember(COARSE, COARSE_BYTES);
        Map<TileKey, Long> resident = Map.of(VISIBLE, VISIBLE_BYTES, COARSE, COARSE_BYTES);
        for (int i = 0; i < 1000; i++) {
            Set<TileKey> admitted = plan(admission, capacity, resident);
            check(admitted.contains(PARENT), "earlier missing parent keeps its reservation after eviction");
            check(!admitted.contains(COARSE), "completed/later coarse tile must not steal parent's bytes");
        }
        check(plan(admission, VISIBLE_BYTES + PARENT_BYTES + COARSE_BYTES,
                Map.of(VISIBLE, VISIBLE_BYTES)).contains(COARSE), "capacity recovery must release admission");
        System.out.println("PASS captured sizes retain eviction weight and reject over-budget completion");
    }
    private static void parallelReservations() {
        TileAdmission admission = new TileAdmission();
        admission.remember(PARENT, PARENT_BYTES);
        admission.remember(COARSE, COARSE_BYTES);
        Set<TileKey> admitted = plan(admission, PARENT_BYTES + COARSE_BYTES,
                Map.of(VISIBLE, VISIBLE_BYTES));
        check(admitted.equals(Set.of(VISIBLE)), "pending parent must reserve bytes even when absent/in flight");
        check(plan(admission, 1, Map.of(VISIBLE, VISIBLE_BYTES)).equals(Set.of(VISIBLE)),
                "visible tile larger than pressure capacity must still be admitted");
        System.out.println("PASS parallel reservations and visible oversize admission");
    }
    private static void demandAndRevision() {
        TileAdmission admission = new TileAdmission();
        admission.remember(PARENT, PARENT_BYTES); admission.remember(COARSE, COARSE_BYTES);
        Set<TileKey> reordered = admission.plan(List.of(VISIBLE, COARSE, PARENT), Set.of(VISIBLE),
                VISIBLE_BYTES + COARSE_BYTES, UNKNOWN_BYTES, key -> key.equals(VISIBLE) ? VISIBLE_BYTES : 0);
        check(reordered.equals(Set.of(VISIBLE, COARSE)), "new camera priority must take effect");
        admission.retain(Set.of(VISIBLE));
        check(plan(admission, VISIBLE_BYTES + UNKNOWN_BYTES * 2, Map.of(VISIBLE, VISIBLE_BYTES)).contains(COARSE),
                "obsolete measurements must be released");
        admission.remember(PARENT, PARENT_BYTES); admission.clear();
        check(plan(admission, VISIBLE_BYTES + UNKNOWN_BYTES * 2, Map.of(VISIBLE, VISIBLE_BYTES)).contains(COARSE),
                "dataset revision must reset old measurements");
        check(admission.plan(List.of(), Set.of(), 0, UNKNOWN_BYTES, key -> 0).isEmpty(), "empty demand");
        System.out.println("PASS camera reprioritization, obsolete-key release and revision reset");
    }
    private static void sizeChangesAndOverflow() {
        TileAdmission admission = new TileAdmission();
        admission.remember(PARENT, UNKNOWN_BYTES);
        check(!plan(admission, VISIBLE_BYTES + PARENT_BYTES - 1,
                Map.of(VISIBLE, VISIBLE_BYTES, PARENT, PARENT_BYTES)).contains(PARENT),
                "new completion must be weighed before admission even if old resident was smaller");
        admission.remember(PARENT, PARENT_BYTES * 2);
        check(plan(admission, VISIBLE_BYTES + PARENT_BYTES,
                Map.of(VISIBLE, VISIBLE_BYTES, PARENT, PARENT_BYTES)).contains(PARENT),
                "current resident measurement must replace obsolete size");
        admission.remember(PARENT, Long.MAX_VALUE);
        check(!plan(admission, 128L << 20, Map.of(VISIBLE, VISIBLE_BYTES)).contains(COARSE),
                "byte arithmetic must not wrap into available capacity");
        System.out.println("PASS resident size refresh and overflow bound");
    }
    public static void main(String[] args) {
        evictionAndCompletion(); parallelReservations(); demandAndRevision(); sizeChangesAndOverflow();
        System.out.println("4/4 production admission policy cases passed; Android UI untested");
    }
}
