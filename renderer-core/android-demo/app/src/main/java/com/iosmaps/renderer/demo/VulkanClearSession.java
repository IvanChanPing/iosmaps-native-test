package com.iosmaps.renderer.demo;

import android.view.Surface;

/** Purpose: serial Java/JNI lifetime for one diagnostic Vulkan surface generation.
 * Invocation: VulkanMapSurface's render owner after API29 and development-gate checks.
 * Contract: create/initialize/draw/drain/close stay on that thread; pending close retains
 * its handle/window and must finish before child replacement. The sole UI query reads an
 * atomic present-in-flight flag under a short pointer-lifetime monitor; it performs no GPU
 * wait. Retirement runs outside that monitor, final release inside it. No loader runs at class init.
 * Native records are bounded, contain no coordinates, and reuse DiagLog's background uploader.
 * Verification: host JNI/Java syntax and WSI injected matrix; Android presentation via CI.
 */
final class VulkanClearSession {
    static final int PRESENTED = 0, DEFERRED = 1, RECREATE = 2, SURFACE_LOST = 3, FATAL = 4;
    private long handle;
    private final long generation;

    VulkanClearSession(Surface surface, boolean validation, long generation) {
        this.generation = generation;
        VulkanProbe.load();
        handle = create(surface, validation, VulkanProbe.allowCpu());
        if (handle == 0) throw new IllegalStateException("Vulkan native owner unavailable");
    }
    int start(int width, int height, boolean forceFailure) {
        int action = initialize(handle, width, height, forceFailure); drain(); return action;
    }
    int render(int width, int height) {
        int action = draw(handle, width, height); drain(); return action;
    }
    /** Purpose: reuse prepared compact map bytes with camera-only frame updates.
     * Invocation: adopted surface-owner start/draw. Contract: geometry once before native
     * initialize, then numeric camera only. Handle remains owned even if configuration throws.
     * Verification: native real-data payload/guard and viewport tests, JNI syntax checks. */
    void geometry(VulkanFlatScene scene) {
        long start = System.nanoTime();
        flatGeometry(handle,scene.vertices,scene.indices,scene.wide,scene.stroke);
        DiagLog.log("vk.input geometry=" + scene.identity + " jni_prepare_us=" + ((System.nanoTime()-start)/1000) +
                " jni_copied_bytes=" + ((long)scene.vertices.length+(scene.indices == null ? 0 : scene.indices.length)));
    }
    void camera(float pitch, float bearing, double x, double y, float unit, float[] clip, float radius, int colour) {
        flatCamera(handle,pitch,bearing,x,y,unit,clip,radius,colour);
    }
    /** Purpose: Step 6a map mode — the full ordered flat map (native VulkanMapPass) on this session.
     * Invocation: VulkanMapPlanner on the render owner; mapCreate once before start(), the rest per frame.
     * Contract: ids are TilePath.gpuId + 1, tile keys NativeMapGeometry.gpuId + 1 (native rejects 0). mapOffer: 1
     * queued/published, 0 busy (retry next frame), -1 rejected geometry. mapEvents: +id published / -id failed, each once.
     * mapFrame values = 12 floats per draw (tx, ty, unit, radius, clip[4], stripe[4]). Step 6b (2026-12-10): plus the frame's
     * fade layer (layerKind 0 none / 1 fading tiles on a transparent layer / 2 outgoing scene on an opaque one; its own
     * ordered list in the same format, id 0 = a tile's ground cover) and blends (9 floats each: alpha, tx, ty, unit,
     * clip[4], full 0/1). Residency is native (2026-12-09):
     * mapBegin per planned frame, mapTouch per tile the frame may use, mapEvicted = tile keys native dropped (LRU over
     * cacheMb/maxPaths, stale incomplete, mapTrim), mapPending bit0 = published since last call, bit1 = uploads pending.
     * Verification: JNI strict syntax (host); Android behaviour via the emulator CI gate (pending). */
    void mapCreate(long mapGeneration, int physicalMb, int logicalMb, int entries, int cacheMb, int maxPaths) {
        mapCreate(handle, mapGeneration, physicalMb, logicalMb, entries, cacheMb, maxPaths);
    }
    int mapOffer(long tile, long id, TilePath path) {
        return mapOffer(handle, tile, id, path.vertexBytes(), path.indexBytes(), path.wideIndices(), path.isStroke(), path.isTriangles());
    }
    void mapBegin() { mapBegin(handle); }
    void mapTouch(long tile) { mapTouch(handle, tile); }
    long[] mapEvicted() { return mapEvicted(handle); }
    int mapPending() { return mapPending(handle); }
    int mapTrim() { return mapTrim(handle); }
    void mapFrame(float pitch, float bearing, int background, long[] ids, float[] values, int[] colours, int layerKind,
                  long[] layerIds, float[] layerValues, int[] layerColours, float[] composites, long uploadBudgetNs) {
        mapFrame(handle, pitch, bearing, background, ids, values, colours, layerKind, layerIds, layerValues, layerColours,
                 composites, uploadBudgetNs);
    }
    void mapRetire(long[] ids) { mapRetire(handle, ids); }
    /** Purpose: Step 9 Satellite mode on the Vulkan map (2026-12-10) — VulkanSatelliteGpu's texture/quad calls.
     * Invocation: render owner, inside VulkanMapPlanner.plan after mapFrame (SatelliteTiles.draw).
     * Contract: satUpload takes the worker's DIRECT buffers (RGB5551 native-order shorts + RGBA8), returns the image's full
     * mip-chain bytes, throws IllegalStateException on bad input / Vulkan failure (SatelliteTiles retries the tile). Ids are
     * the caller's (> 0, unique). satFrame = 7 floats per quad (x, y, span, u, v, du, dv); mapFrame clears the previous list.
     * Verification: native verify_vulkan_satellite (pass + map wiring); Android via CI/phone. */
    long satUpload(long id, int width, int height, java.nio.ByteBuffer rgb5551, java.nio.ByteBuffer rgba8) {
        return satUpload(handle, id, width, height, rgb5551, rgba8);
    }
    void satDelete(long id) { satDelete(handle, id); }
    void satFrame(long[] ids, float[] values) { satFrame(handle, ids, values); }
    long[] mapEvents() { return mapEvents(handle); }
    /** Purpose: Step 7b 3D buildings on the Vulkan map (2026-12-10) — the GLES upload3d/drawBuildingPass calls.
     * Invocation: VulkanMapPlanner in MODE_3D on the render owner. mapOfferBuildings once per tile mesh (legacy 12-byte or
     * terrain 32-byte NativeMapGeometry building bytes; ids from the building id space, never a TilePath id): 1 queued or
     * published, 0 busy, -1 rejected. mapBuildings once per frame AFTER mapFrame: lighting = the GLES setDaVinciLighting
     * array (16 floats), 5 floats per draw (tx, ty, unit, lift, aoRadius) + paletteCounts[i] ARGB colours from palette,
     * for the main pass and the fade layer. Publication arrives through mapEvents like paths.
     * Verification: native verify_vulkan_map_buildings (host); Android via CI/phone. */
    int mapOfferBuildings(long tile, long id, byte[] mesh, boolean terrain) {
        return mapOfferBuildings(handle, tile, id, mesh, terrain);
    }
    void mapBuildings(float[] lighting, long[] ids, float[] values, int[] paletteCounts, int[] palette,
                      long[] layerIds, float[] layerValues, int[] layerPaletteCounts, int[] layerPalette) {
        mapBuildings(handle, lighting, ids, values, paletteCounts, palette, layerIds, layerValues, layerPaletteCounts, layerPalette);
    }
    /** Material ids of an offered terrain building mesh, in palette order (empty for an unknown id). */
    long[] mapBuildingMaterials(long id) { return mapBuildingMaterials(handle, id); }
    /** Purpose: Step 7d 3D trees on the Vulkan map (2026-12-10) — the GLES addTreeMesh / addTreeInstances / drawTrees calls.
     * Invocation: VulkanMapPlanner in MODE_3D on the render owner. mapOfferTreeMesh once per (model, material map, variant,
     * colour zoom, LOD) mesh under the shared tree tile key (TreeAssets.mesh bytes + TreeAssets.atlas .astc file, null = no
     * texture); mapOfferTreeInstances once per tile group (NativeMapGeometry.TreeInstances.groupBytes, 28-byte records);
     * both answer as mapOffer and publish through mapEvents. mapTrees once per frame AFTER mapFrame: 6 floats per draw (tx,
     * ty, unit, lift, ambient, sun), flags (bits 0-1 height mode = GLES uTerrain, bit 2 textured), before = index of the
     * building draw it precedes (non-decreasing), for the main pass and the fade layer. Ids from the building id space.
     * Verification: native verify_vulkan_map_buildings tree cases (host); Android via CI/phone. */
    int mapOfferTreeMesh(long tile, long id, byte[] mesh, byte[] atlas) { return mapOfferTreeMesh(handle, tile, id, mesh, atlas); }
    int mapOfferTreeInstances(long tile, long id, byte[] instances) { return mapOfferTreeInstances(handle, tile, id, instances); }
    void mapTrees(long[] meshes, long[] instances, float[] values, int[] flags, int[] before, long[] layerMeshes,
                  long[] layerInstances, float[] layerValues, int[] layerFlags, int[] layerBefore) {
        mapTrees(handle, meshes, instances, values, flags, before, layerMeshes, layerInstances, layerValues, layerFlags, layerBefore);
    }
    boolean close() {
        if (handle == 0) return true;
        drain();
        int action = destroy(handle);
        if (action == PRESENTED) {
            // Read native retirement/fence records before final handle deletion.
            drain();
            // Retirement may wait for the driver; final deletion cannot. Keep observation
            // independent of GPU waits while pinning the pointer against its short deletion.
            synchronized (this) { release(handle); handle = 0; }
            DiagLog.log("vk.lifecycle generation=" + generation + " op=destroy result=0");
            return true;
        }
        drain(); return false;
    }
    /** Purpose: report actual executing presentation without waiting for its dispatch lock.
     * Invocation: surfaceDestroyed diagnostic. Contract: this monitor pins the native handle
     * against deletion; draw never holds it. Verification: native stalled-present matrix. */
    synchronized boolean presentInFlight() { return handle != 0 && presenting(handle); }
    private void drain() {
        String text = records(handle);
        if (text == null) return;
        for (String line : text.split("\n")) if (!line.isEmpty()) DiagLog.log(line + " generation=" + generation);
    }
    private static native long create(Surface surface, boolean validation, boolean allowCpu);
    private static native int initialize(long handle, int width, int height, boolean forceFailure);
    private static native int draw(long handle, int width, int height);
    private static native String records(long handle);
    private static native int destroy(long handle);
    private static native void release(long handle);
    private static native boolean presenting(long handle);
    private static native void flatGeometry(long handle, byte[] vertices, byte[] indices, boolean wide, boolean stroke);
    private static native void flatCamera(long handle, float pitch, float bearing, double x, double y, float unit, float[] clip, float radius, int colour);
    private static native void mapCreate(long handle, long generation, int physicalMb, int logicalMb, int entries, int cacheMb, int maxPaths);
    private static native int mapOffer(long handle, long tile, long id, byte[] vertices, byte[] indices, boolean wide, boolean stroke, boolean triangles);
    private static native void mapBegin(long handle);
    private static native void mapTouch(long handle, long tile);
    private static native long[] mapEvicted(long handle);
    private static native int mapPending(long handle);
    private static native int mapTrim(long handle);
    private static native void mapFrame(long handle, float pitch, float bearing, int background, long[] ids, float[] values, int[] colours,
                                        int layerKind, long[] layerIds, float[] layerValues, int[] layerColours, float[] composites,
                                        long uploadBudgetNs);
    private static native void mapRetire(long handle, long[] ids);
    private static native long[] mapEvents(long handle);
    private static native long satUpload(long handle, long id, int width, int height, java.nio.ByteBuffer rgb5551, java.nio.ByteBuffer rgba8);
    private static native void satDelete(long handle, long id);
    private static native void satFrame(long handle, long[] ids, float[] values);
    private static native int mapOfferBuildings(long handle, long tile, long id, byte[] mesh, boolean terrain);
    private static native long[] mapBuildingMaterials(long handle, long id);
    private static native void mapBuildings(long handle, float[] lighting, long[] ids, float[] values, int[] paletteCounts,
                                            int[] palette, long[] layerIds, float[] layerValues, int[] layerPaletteCounts,
                                            int[] layerPalette);
    private static native int mapOfferTreeMesh(long handle, long tile, long id, byte[] mesh, byte[] atlas);
    private static native int mapOfferTreeInstances(long handle, long tile, long id, byte[] instances);
    private static native void mapTrees(long handle, long[] meshes, long[] instances, float[] values, int[] flags, int[] before,
                                        long[] layerMeshes, long[] layerInstances, float[] layerValues, int[] layerFlags,
                                        int[] layerBefore);
}
