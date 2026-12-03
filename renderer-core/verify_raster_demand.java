package com.iosmaps.renderer.demo;

import java.io.InputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.LinkedHashSet;

/** Purpose: reproduce completed-result saturation and test changed demand with real tile names.
 * Invocation: host Java with the existing geometry/style fixture classes, assets and NXYP path.
 * Contract: test production admission owner only; no fabricated map records, Android bitmaps or UI claim.
 * Verification: old guard witness, completed-only eviction, active-work protection, coalescing,
 * transfer/recycle ownership, retention and reset. Test bound is reported explicitly.
 */
final class VerifyRasterDemand {
    public static void main(String[] args) throws Exception {
        Path assets = Path.of(args[0]);
        byte[] roads = Files.readAllBytes(assets.resolve("ios_road_styles.bin"));
        var ctor = IosRoadStyles.class.getDeclaredConstructor(ByteBuffer.class, byte[].class, byte[].class, byte[].class);
        ctor.setAccessible(true);
        IosRoadStyles styles = ctor.newInstance(ByteBuffer.wrap(roads).order(ByteOrder.LITTLE_ENDIAN),
                Files.readAllBytes(assets.resolve("ios_palette_conditions.bin")),
                Files.readAllBytes(assets.resolve("ios_label_visibility.bin")), MessageDigest.getInstance("SHA-256").digest(roads));
        NativeMapGeometry geometry;
        try (InputStream in = Files.newInputStream(Path.of(args[1]))) { geometry = NativeMapGeometry.read(in, styles); }
        LinkedHashSet<String> unique = new LinkedHashSet<>();
        for (var label : geometry.labels) unique.add(label.text);
        ArrayList<String> names = new ArrayList<>(unique);
        if (names.size() < 2) throw new AssertionError("Insufficient real names");
        int limit = Math.min(32, names.size() - 1);
        String fresh = names.get(limit);
        HashSet<String> oldPending = new HashSet<>(names.subList(0, limit));
        if (!Files.readString(Path.of(args[2])).contains("if (pending.size() >= 32 || !pending.add(text)) return null;"))
            throw new AssertionError("Baseline guard changed");
        if (limit == 32 && !(oldPending.size() >= 32 || !oldPending.add(fresh)))
            throw new AssertionError("Old saturation witness missing");
        ArrayList<String> recycled = new ArrayList<>();
        RasterRequestCache<String> cache = new RasterRequestCache<>(limit, recycled::add);
        for (int i = 0; i < limit; i++) { require(cache.begin(names.get(i))); cache.complete(names.get(i), names.get(i)); }
        cache.retain(unique); // same source names remain wanted after placement eligibility changes
        require(cache.begin(fresh));
        require(cache.size() == limit && cache.readyCount() == limit - 1 && recycled.size() == 1);
        require(!cache.begin(fresh)); // active duplicate must not evict another result
        require(recycled.size() == 1);
        cache.complete(fresh, fresh); require(fresh.equals(cache.take(fresh)));
        require(recycled.size() == 1); // take transfers ownership
        cache.clear(); require(cache.size() == 0 && cache.readyCount() == 0 && recycled.size() == limit);
        recycled.clear();
        for (int i = 0; i < limit; i++) require(cache.begin(names.get(i)));
        require(!cache.begin(fresh) && recycled.isEmpty()); // no active job may be evicted
        require(!cache.recycleOldestReady()); // byte pressure cannot evict active jobs either
        cache.complete(names.get(0), names.get(0)); require(cache.begin(fresh));
        require(recycled.size() == 1 && cache.size() == limit);
        cache.cancel(fresh); require(cache.begin(fresh));
        cache.complete(fresh, fresh); cache.retain(java.util.Set.of());
        require(cache.readyCount() == 0 && recycled.size() == 2);
        cache.clear(); require(cache.size() == 0);
        recycled.clear(); require(cache.begin(fresh)); cache.complete(fresh, fresh);
        require(cache.recycleOldestReady() && cache.size() == 0 && recycled.equals(java.util.List.of(fresh)));
        require(cache.begin(fresh)); cache.cancel(fresh); require(cache.size() == 0);
        System.out.println("PASS realLabels=" + geometry.labels.length + " uniqueNames=" + names.size()
                + " bound=" + limit + " changedDemandAdmitted=true activeJobsProtected=true ownershipChecks=true");
    }
    private static void require(boolean value) { if (!value) throw new AssertionError("Raster demand invariant"); }
}
