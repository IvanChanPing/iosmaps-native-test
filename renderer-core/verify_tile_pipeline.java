package com.iosmaps.renderer.demo;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.MessageDigest;
import java.util.Arrays;

/** Purpose: validate place-only enrichment against unmodified real iOS parent/child tile decodes.
 * Invocation: host JVM with production NativeMapGeometry/TilePath, existing style classes and assets;
 * args: assets-directory child.nxyp parent.nxyp child-z child-x child-y parent-z parent-x parent-y.
 * Contract: no network/UI/mock geometry; all cache bytes come from the supplied real tiles. Verifies
 * cached points, GPU identities, immutable base bytes, deduplication and cache7 roundtrip.
 * Verification: prints actual source digest/counts; this is a host data test, not Android UI proof. */
public final class verify_tile_pipeline {
    private static byte[] cache(NativeMapGeometry geometry) throws Exception {
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        try (DataOutputStream out = new DataOutputStream(bytes)) { geometry.writeCache(out); }
        return bytes.toByteArray();
    }

    private static void require(boolean value, String message) {
        if (!value) throw new AssertionError(message);
    }

    public static void main(String[] args) throws Exception {
        Path assets = Path.of(args[0]);
        byte[] roads = Files.readAllBytes(assets.resolve("ios_road_styles.bin"));
        var constructor = IosRoadStyles.class.getDeclaredConstructor(ByteBuffer.class, byte[].class, byte[].class, byte[].class);
        constructor.setAccessible(true);
        IosRoadStyles styles = constructor.newInstance(ByteBuffer.wrap(roads).order(ByteOrder.LITTLE_ENDIAN),
                Files.readAllBytes(assets.resolve("ios_palette_conditions.bin")),
                Files.readAllBytes(assets.resolve("ios_label_visibility.bin")), MessageDigest.getInstance("SHA-256").digest(roads));
        byte[] childBytes = Files.readAllBytes(Path.of(args[1]));
        NativeMapGeometry original = NativeMapGeometry.read(new ByteArrayInputStream(childBytes), styles);
        NativeMapGeometry parent = NativeMapGeometry.read(Files.newInputStream(Path.of(args[2])), styles);
        original.prepareGpu();
        byte[] originalCache = cache(original);
        NativeMapGeometry base = NativeMapGeometry.readCache(new DataInputStream(new ByteArrayInputStream(originalCache)), styles);
        TileKey childKey = new TileKey(Integer.parseInt(args[3]), Integer.parseInt(args[4]), Integer.parseInt(args[5]));
        TileKey parentKey = new TileKey(Integer.parseInt(args[6]), Integer.parseInt(args[7]), Integer.parseInt(args[8]));
        byte[] before = cache(base);
        NativeMapGeometry enriched = base.withPlaceCompletion(true).withParentPlaces(parent.places, parentKey, childKey);
        require(enriched != base, "Metadata wrapper must not mutate published base");
        require(enriched.gpuId == base.gpuId && enriched.pointPath == base.pointPath, "GPU identities changed");
        require(enriched.pointPath.gpuId == base.pointPath.gpuId, "Packed point path would upload again");
        require(enriched.water == base.water && enriched.roads == base.roads && enriched.polygons == base.polygons
                && enriched.surfaces == base.surfaces && enriched.lanes == base.lanes
                && enriched.crosswalks == base.crosswalks && enriched.buildings == base.buildings, "Geometry was rebuilt");
        require(enriched.places.length > base.places.length, "Real parent fixture did not add names");
        require(Arrays.equals(before, cache(base)), "Published base bytes changed");
        require(enriched.withParentPlaces(parent.places, parentKey, childKey).places.length == enriched.places.length,
                "Repeated enrichment duplicated names");
        enriched.prepareGpu();
        NativeMapGeometry reopened = NativeMapGeometry.readCache(
                new DataInputStream(new ByteArrayInputStream(cache(enriched))), styles);
        require(reopened.places.length == enriched.places.length, "Enriched names lost on cache roundtrip");
        require(Arrays.equals(reopened.pointPath.vertexBytes(), base.pointPath.vertexBytes()), "Cached points changed");
        require(!base.placeSourcesComplete && enriched.placeSourcesComplete, "Stage completeness leaked into base");
        System.out.println("REAL_TILE_PIPELINE_PASS basePlaces=" + base.places.length + " enrichedPlaces=" + enriched.places.length
                + " parentPlaces=" + parent.places.length + " pointBytes=" + base.pointPath.vertexBytes().length
                + " cachedBytes=" + before.length + " childSHA256="
                + java.util.HexFormat.of().formatHex(MessageDigest.getInstance("SHA-256").digest(childBytes)));
    }
}
