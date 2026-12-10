package com.iosmaps.renderer.demo;

import java.io.File;
import java.io.IOException;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Purpose: iOS 3D tree models + colours for the native test app's 3D mode (Claude 2026-12-04).
 * Source (VERIFIED on the box 2026-12-04, see claude-review/rea-trees/TREES_JOURNAL.md):
 * - tile instances name a DVas model (asset kind 8, style-59 asset tileset) and a material map; the model binds each
 *   part (canopy, trunk) of that map to a DvMt material (style-60 asset tileset);
 * - assets: GET https://gspe19-ssl.ls.apple.com/asset/v3/{model|material}/{u64}/{tileset version}?style={59|60}&amp;preflight=2,
 *   signed like the Flyover requests (sid = 40 random digits inside the signed text), gzip body;
 * - DvMt grammar from VectorKit MaterialSheet::decodeMaterial / decodeProperty (Codex parse of both tree materials
 *   consumes every byte). Sheet property key 8 kind 0 is the base RGBA (foliage #d0dea6, trunk #dfc6be).
 * NOT verified: which DvMt material variant iOS picks by day (selected by style attributes). Default = sheet base
 * colour; live key TESTAPP_TREE_MATERIAL_VARIANT (index, -1 = sheet) picks a variant, TESTAPP_TREE_COLOUR_ZOOM picks
 * the zoom range of a ranged colour. Lighting in the shader is ours.
 * Textures (Claude 2026-12-04): each DvMt ends with a texture table (u32 flags, u8 format, u8 tag, varint length, payload;
 * VectorKit MaterialSheet::decodeMaterial, Codex inspect_materials.py consumed all 105 surveyed materials to the last
 * byte). Format 1 = an .astc file (all surveyed: 8x8 blocks, square 128..1024). Texture 0 is used (statue host render:
 * texture 0 + UVs = green statue, gold flame, beige pedestal); what texture 1 is for is NOT known. the atlas (engine/dvmt.cpp) stacks the
 * mesh's material textures vertically into one ASTC 8x8 file (block rows concatenate; narrower images pad each row with
 * their last block) and returns per-material rects for buildMesh. Live key TESTAPP_TREE_TEXTURES (1 on, 0 off) in
 * NativeGpuRenderer switches sampling off without a rebuild.
 * Invocation: NativeTileClient publishes the manifest token + style 59/60 versions; NativeGpuRenderer asks mesh() on
 * the GL thread (never blocks); one background worker downloads, caches on disk and builds meshes natively (dvas.cpp).
 * Contract: mesh() returns 28-byte-vertex bytes or null while loading/failed; failures retry after 30 s.
 * Native engine W3 (Claude 2026-12-10): asset URL signing, gzip unwrap and every DvMt question (building/crosswalk
 * colours, ground values, tree base colours, texture-0 atlas) run in C++ (engine/apple_asset.cpp + engine/dvmt.cpp via
 * engine_jni.cpp), one parse per file instead of one per zoom. Java keeps the HTTP call, disk cache, worker and caches.
 * Host check: cx-impl-b2/engine-keep/w3 (the removed Java methods, verbatim, vs the native calls on real DvMt files).
 */
final class TreeAssets {
    static final TreeAssets INSTANCE = new TreeAssets();
    static final int LODS = 3;
    private static final long RETRY_NS = 30_000_000_000L;
    private static final okhttp3.OkHttpClient HTTP = new okhttp3.OkHttpClient.Builder()
            .connectTimeout(30, java.util.concurrent.TimeUnit.SECONDS)
            .readTimeout(30, java.util.concurrent.TimeUnit.SECONDS)
            .callTimeout(45, java.util.concurrent.TimeUnit.SECONDS).build();

    private final ExecutorService worker = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(() -> { android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_BACKGROUND); r.run(); }, "tree-assets"); t.setDaemon(true); return t;   // background priority like TileStore workers (iosmaps-rea perf playbook 2026-12-05)
    });
    private final ConcurrentHashMap<String, Entry> entries = new ConcurrentHashMap<>();
    private final ConcurrentHashMap<String, ColourEntry> materialColours = new ConcurrentHashMap<>();
    private final java.util.Set<Long> materialSourceMissing = ConcurrentHashMap.newKeySet();
    private volatile String token, version59, version60;
    private volatile File dir;
    private volatile Runnable renderAgain;
    private final AtomicInteger netFetches = new AtomicInteger(), diskHits = new AtomicInteger(),
            built = new AtomicInteger(), failures = new AtomicInteger();
    private final AtomicLong buildMsMax = new AtomicLong();
    private volatile String lastError = "";

    private static final class Entry {
        volatile byte[][] lods;          // built meshes per LOD (null = not ready)
        volatile byte[] atlas;           // ASTC 8x8 atlas of the materials' texture 0 (.astc file), null = untextured
        volatile boolean queued;
        volatile long failedAt;          // System.nanoTime() of the last failure, 0 = none
    }

    private static final class ColourEntry {
        volatile int[] colours;
        volatile boolean queued;
        volatile long failedAt;
    }

    /** One DvMt ground material resolved for every integer zoom 0..26 (Claude 2026-12-07, iOS ground raster):
     *  rgb = DvMt key 27 albedoFactorRGB (ARGB, alpha byte ff), alpha = key 26 (default 1), z = key 9 zIndex (default 0).
     *  Keys proven from VectorKit getMaterialFromCodec 0x1b6927f18 (9 -> addZIndex, 26 -> addAlpha, 27 -> addAlbedoFactorRGB). */
    static final class GroundMaterial {
        final int[] rgb = new int[27]; final float[] alpha = new float[27]; final int[] z = new int[27];
    }
    private static final class GroundEntry {
        volatile GroundMaterial value;
        volatile boolean queued;
        volatile long failedAt;
    }
    private final ConcurrentHashMap<String, GroundEntry> groundMaterials = new ConcurrentHashMap<>();

    /** Purpose: asynchronously resolve one iOS ground material (style-60 DvMt) for the 3D ground raster.
     * Invocation: NativeGpuRenderer 3D detailed pass (GL thread, never blocks). Contract: null while loading, unavailable
     * or failed (30 s retry); the caller keeps the flat terrain colour until every material of the tile is ready.
     * Verification: host parse of 18 real ground materials == /tmp/cem/blend.py; device UNVERIFIED. */
    GroundMaterial groundMaterial(long id) {
        String version = version60;
        if (version == null || token == null) return null;
        GroundEntry e = groundMaterials.computeIfAbsent(version + ":" + Long.toUnsignedString(id), k -> new GroundEntry());
        GroundMaterial ready = e.value;
        if (ready != null) return ready;
        if (e.queued || e.failedAt != 0 && System.nanoTime() - e.failedAt < RETRY_NS) return null;
        e.queued = true;
        worker.execute(() -> {
            try {
                e.value = groundOf(engineGround(fetch("material", id, version, 60)));
                e.failedAt = 0;
                DiagLog.log("groundMaterial id=" + Long.toHexString(id) + " z16 rgb=" + Integer.toHexString(e.value.rgb[16])
                        + " a=" + e.value.alpha[16] + " z=" + e.value.z[16]);
                Runnable again = renderAgain;
                if (again != null) again.run();
            } catch (IOException | RuntimeException error) {
                e.failedAt = System.nanoTime();
                DiagLog.log("groundMaterial id=" + Long.toHexString(id) + " fail " + error.getClass().getSimpleName()
                        + ":" + error.getMessage());
            } finally { e.queued = false; }
        });
        return null;
    }

    /** engineGround layout: [0..26] rgb ARGB, [27..53] alpha float bits, [54..80] z index (zooms 0..26). */
    private static GroundMaterial groundOf(int[] values) {
        GroundMaterial out = new GroundMaterial();
        for (int z = 0; z < 27; z++) {
            out.rgb[z] = values[z]; out.alpha[z] = Float.intBitsToFloat(values[27 + z]); out.z[z] = values[54 + z];
        }
        return out;
    }

    /** Purpose: asynchronously resolve native building/crosswalk albedo through the existing signed cache.
     * Invocation: 3D renderer only; zero means retain the old colour while loading or after failure.
     * Contract: version-qualified cache, one worker, 30-second retry, no GL-thread IO or parsing.
     * Integer zoom boundaries are sampled half-open; selectors are day=0, emphasis=1, GroundMode=1.
     * Verification: actual pinned DvMt host fixtures; Android rendering remains a separate check. */
    int materialColour(long id, float zoom) {
        String version = version60;
        if (version == null || token == null) {
            if (materialSourceMissing.add(id))
                DiagLog.log("nativeMaterial id=" + Long.toUnsignedString(id) + " fallback=manifest-unavailable");
            return 0;
        }
        ColourEntry e = materialColours.computeIfAbsent(version + ":" + Long.toUnsignedString(id), k -> new ColourEntry());
        int[] ready = e.colours;
        if (ready != null) return ready[Math.max(0, Math.min(26, (int) Math.floor(zoom)))];
        if (e.queued || e.failedAt != 0 && System.nanoTime() - e.failedAt < RETRY_NS) return 0;
        e.queued = true;
        DiagLog.log("nativeMaterial id=" + Long.toUnsignedString(id) + " fallback=loading");
        worker.execute(() -> {
            try {
                int[] colours = engineColours(fetch("material", id, version, 60));   // zooms 0..26, one parse
                e.colours = colours; e.failedAt = 0;
                DiagLog.log("nativeMaterial id=" + Long.toUnsignedString(id) + " resolved z16="
                        + Integer.toHexString(colours[16]) + " z17=" + Integer.toHexString(colours[17]));
                Runnable again = renderAgain;
                if (again != null) again.run();
            } catch (IOException | RuntimeException error) {
                e.failedAt = System.nanoTime();
                DiagLog.log("nativeMaterial id=" + Long.toUnsignedString(id) + " fallback=fetch-or-decode-failed "
                        + error.getClass().getSimpleName());
            } finally { e.queued = false; }
        });
        return 0;
    }

    /** Purpose (Claude 2026-12-07, user video: buildings flash DARK BROWN ~0.5 s after the 3D tilt): true while this
     * material's colour is still being fetched (never requested, or queued with no result and no failure yet).
     * Why: materialColour returns 0 while loading and the native pass then keeps the mesh's own (dark) vertex colour;
     * phone log fae5bad: nativeMaterial loading 29.643 -> resolved 30.017-30.126 = the flash. iOS sets a render item up
     * only once its resources are ready (PendingRenderItemSetup). Failed / manifest-unavailable = false, so those
     * buildings still draw with the old fallback colour instead of vanishing. Any thread; no IO. */
    boolean materialPending(long id) {
        String version = version60;
        if (version == null || token == null) return false;
        ColourEntry e = materialColours.get(version + ":" + Long.toUnsignedString(id));
        return e == null || (e.colours == null && e.failedAt == 0);
    }

    private TreeAssets() { }

    void setDir(File value) { dir = value; }
    void setRenderAgain(Runnable value) { renderAgain = value; }
    /** Called by NativeTileClient after each manifest refresh; null versions mean the tileset is absent. */
    void setSource(String manifestToken, String style59, String style60) {
        token = manifestToken; version59 = style59; version60 = style60;
    }
    boolean available() { return token != null && version59 != null && version60 != null; }

    static int variant() { return (int) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TREE_MATERIAL_VARIANT", -1d); }
    static int colourZoom() { return (int) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TREE_COLOUR_ZOOM", 16d); }
    static String key(long asset, long map, int variant, int zoom) {
        return Long.toHexString(asset) + ":" + Long.toHexString(map) + ":" + variant + ":" + zoom;
    }

    /** GL thread: the built mesh for this key/LOD, or null (queues the build once; never blocks). */
    byte[] mesh(String key, long asset, long map, int variant, int zoom, int lod) {
        Entry e = entries.computeIfAbsent(key, k -> new Entry());
        byte[][] ready = e.lods;
        if (ready != null) return ready[Math.max(0, Math.min(lod, ready.length - 1))];
        if (e.queued || !available()) return null;
        if (e.failedAt != 0 && System.nanoTime() - e.failedAt < RETRY_NS) return null;
        e.queued = true;
        worker.execute(() -> build(e, asset, map, variant, zoom));
        return null;
    }

    /** GL thread: the atlas for a key whose mesh() is ready, or null (no textures). */
    byte[] atlas(String key) { Entry e = entries.get(key); return e == null ? null : e.atlas; }

    private void build(Entry e, long asset, long map, int variant, int zoom) {
        long started = System.nanoTime();
        try {
            ensureNative();
            byte[] model = fetch("model", asset, version59, 59);
            long[] materials = modelMaterials(model, map);
            if (materials == null || materials.length == 0) throw new IOException("Model " + Long.toHexString(asset) + " binds nothing for map " + Long.toHexString(map));
            byte[][] materialFiles = new byte[materials.length][];
            for (int i = 0; i < materials.length; i++) materialFiles[i] = fetch("material", materials[i], version60, 60);
            // Textured: shader = texture x this colour (tree textures are pure grey, all 43 surveyed); a textured
            // material without a colour (landmarks: no sheet key 8) gets white, not the grey fallback (now in C++).
            int[] argb = new int[materials.length];
            float[] rects = new float[materials.length * 4];
            byte[] atlas = engineTreeMaterials(materialFiles, variant, zoom, argb, rects);
            byte[][] lods = new byte[LODS][];
            for (int lod = 0; lod < LODS; lod++) {
                lods[lod] = buildMesh(model, map, lod, materials, argb, rects);
                if (lods[lod] == null) throw new IOException("Empty tree mesh lod " + lod);
            }
            e.atlas = atlas; e.lods = lods; e.failedAt = 0;
            built.incrementAndGet();
            buildMsMax.accumulateAndGet((System.nanoTime() - started) / 1_000_000, Math::max);
            Runnable again = renderAgain;
            if (again != null) again.run();
        } catch (IOException | RuntimeException failed) {
            e.failedAt = System.nanoTime();
            failures.incrementAndGet();
            String message = failed.getClass().getSimpleName() + ":" + failed.getMessage();
            lastError = message.length() > 160 ? message.substring(0, 160) : message;
            DiagLog.log("treeAssets fail asset=" + Long.toHexString(asset) + " map=" + Long.toHexString(map) + " " + lastError);
        } finally { e.queued = false; }
    }

    /** One asset: disk cache, else signed GET (gzip unwrapped), written back to disk. */
    private byte[] fetch(String kind, long id, String version, int style) throws IOException {
        File folder = dir;
        File file = folder == null ? null : new File(folder, kind + "_" + Long.toHexString(id) + "_" + version + ".bin");
        if (file != null && file.isFile()) {
            try { byte[] bytes = java.nio.file.Files.readAllBytes(file.toPath()); diskHits.incrementAndGet(); return bytes; }
            catch (IOException unreadable) { file.delete(); }
        }
        ensureNative();
        // style is implied by kind (model 59, material 60); the native URL builder writes it.
        okhttp3.Request request = new okhttp3.Request.Builder()
                .url(engineAssetUrl("model".equals(kind) ? 0 : 1, id, version, token)).build();
        byte[] body;
        try (okhttp3.Response response = HTTP.newCall(request).execute()) {
            if (response.code() != 200 || response.body() == null)
                throw new IOException(kind + " " + Long.toHexString(id) + " HTTP " + response.code());
            body = response.body().bytes();
        }
        body = engineUnwrapAsset(body);   // gzip inflated in C++ (16 MiB cap), other bodies unchanged
        netFetches.incrementAndGet();
        if (file != null) {
            File temp = new File(file.getPath() + ".tmp");
            try { java.nio.file.Files.write(temp.toPath(), body); if (!temp.renameTo(file)) temp.delete(); }
            catch (IOException ignored) { temp.delete(); }
        }
        return body;
    }

    private static void ensureNative() throws IOException {
        try { System.loadLibrary("iosmaps_renderer"); }
        catch (UnsatisfiedLinkError error) { throw new IOException("Native decoder unavailable", error); }
    }

    String diag() {
        return "src=" + (available() ? "ok" : "none") + " net=" + netFetches.get() + " disk=" + diskHits.get()
                + " built=" + built.get() + " fail=" + failures.get() + " buildMsMax=" + buildMsMax.get()
                + (lastError.isEmpty() ? "" : " lastErr=" + lastError);
    }

    static native long[] modelMaterials(byte[] dvas, long mapKey) throws IOException;
    static native byte[] buildMesh(byte[] dvas, long mapKey, int lod, long[] materialIds, int[] argb, float[] rects) throws IOException;
    // Native engine W3 (engine_jni.cpp). kind 0 = model, 1 = material.
    static native String engineAssetUrl(int kind, long id, String version, String token) throws IOException;
    static native byte[] engineUnwrapAsset(byte[] body) throws IOException;
    static native int[] engineGround(byte[] dvmt) throws IOException;
    static native int[] engineColours(byte[] dvmt) throws IOException;
    static native byte[] engineTreeMaterials(byte[][] materials, int variant, int zoom, int[] argbOut, float[] rectsOut)
            throws IOException;
}
