package com.iosmaps.renderer.demo;

import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.opengl.GLES30;
import android.os.Handler;
import android.os.Looper;
import com.iosmaps.rea.flyover.FlyoverRules;
import java.io.File;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/** Purpose: pure satellite raster pipeline, using the vector view's selected XYZ placements.
 * Invocation: NativeMapView plans on UI; one worker fetches/caches/decodes; the active backend draws through Gpu
 * (GLES: NativeGpuRenderer via GlesGpu; Vulkan: VulkanMapPlanner via VulkanSatelliteGpu — Build 2 Step 9 split, 2026-12-10).
 * Contract: no IO/decode on UI/GL; short lock protects metadata/ready handoff only. One active decode,
 * 24 MiB ready payload ceiling, byte-bounded GPU/disk LRUs, and generation rejection on mode/scale changes.
 * iOS evidence supplied in task: mode 3, RasterRenderLayer type 2, opaque textured quad, RGB5551,
 * four-byte EMPTY marker with a 150-entry parent LRU, no CLUT or time fade.
 * Visual: opaque imagery, cropped nearest ancestor while detail loads, linear gray uncovered background.
 * Verification: source/syntax checks only; Android driver, actual imagery and gestures require runtime testing. */
final class SatelliteTiles {
    /** Purpose: immutable UI-to-GL placement including the unwrapped world copy.
     * Invocation: existing visibility loop. Contract: z12 world units, XYZ top-down Y. */
    static final class Placement {
        final TileKey key;
        final double x, y, span;
        Placement(TileKey key, double x, double y, double span) {
            this.key = key; this.x = x; this.y = y; this.span = span;
        }
    }

    /** Purpose: transfer already packed pixels to GL with per-request timing provenance.
     * Invocation: loader only. Contract: buffers are immutable after publication; alpha always one. */
    private static final class Decoded {
        final TileKey key;
        final long generation, fetchMs, decodeMs;
        final int width, height, code, bytes;
        final ByteBuffer rgb, rgba;
        Decoded(TileKey key, long generation, int width, int height, ByteBuffer rgb, ByteBuffer rgba,
                int code, int bytes, long fetchMs, long decodeMs) {
            this.key = key; this.generation = generation; this.width = width; this.height = height;
            this.rgb = rgb; this.rgba = rgba; this.code = code; this.bytes = bytes;
            this.fetchMs = fetchMs; this.decodeMs = decodeMs;
        }
        long size() { return (long) width * height * 6; }
    }

    /** Purpose: one backend texture (GL name or Vulkan id) and its full mip-chain bytes. Invocation: successful upload. */
    static final class Texture {
        final long handle;
        final long bytes;
        Texture(long handle, long bytes) { this.handle = handle; this.bytes = bytes; }
    }

    /** Purpose: the backend half of the raster pass (Build 2 Step 9 split, 2026-12-10; plan: "separate CPU placement/bitmap
     * data from GL submission and port each GPU pass"). Every policy stays in SatelliteTiles; only these calls differ per API.
     * Invocation: draw(scene, gpu) on that backend's render thread. Contract: upload returns the texture with its full
     * mip-chain bytes or throws (logged and retried like any upload failure); delete and dispose(true) make backend calls;
     * dispose(false) only forgets (context/device already gone). Implementations: GlesGpu below, VulkanSatelliteGpu. */
    interface Gpu {
        void clear();
        Texture upload(TileKey key, int width, int height, ByteBuffer rgb5551, ByteBuffer rgba8);
        void delete(Texture texture);
        void begin();
        void quad(Texture texture, float x, float y, float span, float u, float v, float du, float dv);
        void end();
        void dispose(boolean current);
    }

    private final NativeTileClient source;
    private final File disk;
    private final Runnable changed, render;
    private final Object lock = new Object();
    private final Handler main = new Handler(Looper.getMainLooper());
    // Parallel fetchers (Claude 2026-12-05): one serial loader needed ~20 round trips before a view filled;
    // the shared OkHttp client is pooled HTTP/2 and keeps per-thread interest, so N pumps run side by side.
    // Contract: each pump claims its tile in `fetching` under the lock, so no tile is fetched twice.
    private final int fetchers = (int) tune("TESTAPP_SAT_FETCHERS", 4, 1, 8);
    private final ExecutorService worker = Executors.newFixedThreadPool(fetchers, r -> {
        Thread t = new Thread(() -> {
            android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_BACKGROUND);
            r.run();
        }, "satellite-loader");
        t.setDaemon(true); return t;
    });
    private int pumps;   // running pump count, guarded by lock
    private final Set<TileKey> fetching = new HashSet<>();   // tiles claimed by a running pump
    // A wake during pump exit must survive until the lock-protected final handoff.
    private boolean wakeAgain;
    private final LinkedHashMap<TileKey, Decoded> ready = new LinkedHashMap<>();
    private final LinkedHashMap<TileKey, TileKey> empty = new LinkedHashMap<>(150, 0.75f, true);
    private final Map<TileKey, TileRetryPolicy> failures = new HashMap<>();
    private final Set<TileKey> resident = new HashSet<>(), budgetHeld = new HashSet<>();
    private final Set<TileKey> uploading = new HashSet<>();
    private List<TileKey> wanted = Collections.emptyList();
    private Set<TileKey> wantedSet = Collections.emptySet();
    private long generation, readyBytes;
    private boolean active, closed;
    private int scale = 1;
    private String version;
    private static final long READY_BYTES = 24L << 20;
    private final Runnable retry = this::wake;
    private volatile int drawn, standins, queued;
    private volatile long gpuBytes;
    private final LinkedHashMap<TileKey, Texture> textures = new LinkedHashMap<>(64, 0.75f, true);
    private long glGeneration = -1, lastBudget;
    private Gpu owner;                                // backend that created `textures` (one at a time)
    private final GlesGpu gles = new GlesGpu();

    /** Purpose: report even a stationary viewport without continuous GL frames.
     * Invocation: main-thread two-second timer. Contract: numeric gauges only, existing DiagLog uploader. */
    private final Runnable summary = new Runnable() {
        @Override public void run() {
            synchronized (lock) {
                if (closed) return;
                if (active) DiagLog.log("sat summary wanted=" + wanted.size() + " ready=" + resident.size()
                        + " drawn=" + drawn + " stand-ins=" + standins + " empty=" + empty.size()
                        + " queue=" + queued + " staged=" + ready.size() + " GPU MB=" + gpuBytes / 1048576.0);
            }
            main.postDelayed(this, 2000);
        }
    };

    /** Purpose/Invocation: bind raster lifetime to the map view; construction performs no file access.
     * Contract: source is borrowed from TileStore; this owner never closes the shared transport. */
    SatelliteTiles(NativeTileClient source, File disk, Runnable changed, Runnable render) {
        this.source = source; this.disk = disk; this.changed = changed; this.render = render;
        main.postDelayed(summary, 2000);
    }

    /** Purpose: apply bounded live numeric tuning. Invocation: planning/upload/storage.
     * Contract: invalid numbers use defaults; caps protect arithmetic and device memory. */
    private static double tune(String key, double fallback, double min, double max) {
        double value = FlyoverRules.INSTANCE.dbl(key, fallback);
        return Double.isFinite(value) ? Math.max(min, Math.min(max, value)) : fallback;
    }
    /** Purpose/Invocation: choose raster level through shared manifest floor lookup, without IO. */
    int levelFor(int desired) { return source.satelliteLevelFor(desired, (int) tune("TESTAPP_SAT_SCALE", 1, 1, 2)); }

    /** Purpose: replace stale demand, preserving the existing center-first visible order within levels.
     * Invocation: UI visibility refresh. Contract: ancestors are requested coarse first to ensure fill;
     * exact visible selection is supplied, never recomputed. EMPTY follows parent, not an HTTP heuristic. */
    void plan(List<TileKey> visible) {
        LinkedHashSet<TileKey> keys = new LinkedHashSet<>();
        // Ancestors only a few levels up (Claude 2026-12-05): requesting every level from z1 cost ~16 round trips
        // before detail; a tile 3 levels up already covers 64 detail tiles as a stand-in. Coarse first is kept.
        int up = (int) tune("TESTAPP_SAT_ANCESTORS", 3, 0, 21);
        for (int d = up; d >= 0; d--) for (TileKey key : visible)
            if (key.z - d >= 1) keys.add(new TileKey(key.z - d, key.x >> d, key.y >> d));
        synchronized (lock) {
            if (closed) return;
            int nextScale = (int) tune("TESTAPP_SAT_SCALE", 1, 1, 2);
            if (!active || scale != nextScale) {
                generation++; ready.clear(); readyBytes = 0; resident.clear(); empty.clear(); failures.clear();
                scale = nextScale; version = null;
            }
            if (!wanted.equals(new ArrayList<>(keys))) budgetHeld.clear();
            active = true; wanted = new ArrayList<>(keys); wantedSet = new HashSet<>(keys);
            failures.keySet().retainAll(keys);
            Iterator<Decoded> it = ready.values().iterator();
            while (it.hasNext()) { Decoded d = it.next(); if (!keys.contains(d.key)) { readyBytes -= d.size(); it.remove(); } }
        }
        source.cancelObsolete(); wake();
    }

    /** Purpose: invalidate all producer results on mode exit, without waiting on IO.
     * Invocation: UI setMode/close. Contract: generation check gates publication; GL deletion is separate. */
    void deactivate() {
        synchronized (lock) {
            active = false; generation++; wanted = Collections.emptyList(); wantedSet = Collections.emptySet();
            ready.clear(); readyBytes = 0; resident.clear(); budgetHeld.clear(); failures.clear(); empty.clear(); queued = 0;
        }
        main.removeCallbacks(retry); source.cancelObsolete();
    }
    /** Purpose/Invocation: detach teardown. Contract: no joins on UI and shared source stays owned by TileStore. */
    void close() {
        deactivate(); synchronized (lock) { closed = true; }
        main.removeCallbacksAndMessages(null); worker.shutdownNow();
    }
    /** Purpose: coalesce worker wakeups. Invocation: plan, upload and retry deadline; no historical job queue. */
    private void wake() {
        synchronized (lock) {
            if (closed || !active) return;
            if (pumps >= fetchers) { wakeAgain = true; return; }
            wakeAgain = false;
            while (pumps < fetchers) { pumps++; worker.execute(this::pump); }
        }
    }
    /** Purpose: verify interest after every blocking stage. Invocation: transport and loader checkpoints. */
    private boolean wanted(TileKey key, long epoch) {
        synchronized (lock) { return active && !closed && generation == epoch && wantedSet.contains(key); }
    }

    /** Purpose: serial bounded fetch/decode pump; all filesystem and JPEG work is here.
     * Invocation: coalesced worker. Contract: full-resolution bounds checked before allocation; stale
     * work never publishes. Failures use existing minimum 10-second retry policy, not terminal removal.
     * Verification: source/syntax only; real HTTP/decode latency remains unmeasured. */
    private void pump() {
        long retryMs = Long.MAX_VALUE;
        try {
            while (true) {
                TileKey key = null; long epoch; int requestedScale;
                synchronized (lock) {
                    if (closed || !active || readyBytes >= READY_BYTES || ready.size() >= 4) return;
                    epoch = generation; requestedScale = scale; queued = 0;
                    long now = TileRetryPolicy.now();
                    for (TileKey candidate : wanted) {
                        if (resident.contains(candidate) || uploading.contains(candidate) || ready.containsKey(candidate) || empty.get(candidate) != null
                                || budgetHeld.contains(candidate) || fetching.contains(candidate)) continue;
                        queued++;
                        TileRetryPolicy failed = failures.get(candidate);
                        if (failed != null && failed.until > now) { retryMs = Math.min(retryMs, failed.until - now); continue; }
                        if (key == null) key = candidate;
                    }
                    if (key == null) return;
                    fetching.add(key);
                }
                final TileKey selected = key;
                int code = 0, bytes = 0; long started = System.nanoTime(), fetched = started;
                try {
                    NativeTileClient.SatelliteSpec spec = source.satelliteSpec(requestedScale);
                    synchronized (lock) {
                        if (!wanted(key, epoch)) continue;
                        if (!spec.version.equals(version)) {
                            if (version != null) {
                                generation++; ready.clear(); readyBytes = 0; resident.clear(); empty.clear(); budgetHeld.clear();
                            }
                            version = spec.version; changed.run();
                        }
                        if (epoch != generation) continue;
                    }
                    if (!disk.isDirectory() && !disk.mkdirs()) throw new IOException("sat cache directory unavailable");
                    trimDisk(0);
                    File file = new File(disk, "s7_" + spec.version + "_" + requestedScale + "_" + key.z + "_" + key.x + "_" + key.y + ".jpg");
                    byte[] raw;
                    if (file.isFile()) {
                        if (file.length() > 32L << 20) throw new IOException("sat cached response exceeds limit");
                        raw = Files.readAllBytes(file.toPath()); code = -1;
                        if (!file.setLastModified(System.currentTimeMillis())) DiagLog.log("sat cache touch FAILED");
                    } else { raw = source.fetchSatellite(spec, key, () -> wanted(selected, epoch)); code = 200; }
                    bytes = raw.length; fetched = System.nanoTime();
                    if (!wanted(key, epoch)) continue;
                    if (raw.length == 4) {
                        synchronized (lock) {
                            if (wanted(key, epoch)) {
                                empty.put(key, new TileKey(key.z - 1, key.x >> 1, key.y >> 1));
                                while (empty.size() > 150) empty.remove(empty.keySet().iterator().next());
                            }
                        }
                        DiagLog.log("sat tile " + label(key) + " empty http=" + code + " bytes=4 fetchMs="
                                + (fetched - started) / 1000000 + " decodeMs=0 uploadMs=0");
                        render.run(); continue;
                    }
                    Decoded d;
                    try { d = decode(key, epoch, raw, code, (fetched - started) / 1000000); }
                    catch (IOException invalid) {
                        if (file.exists() && !file.delete()) DiagLog.log("sat corrupt cache removal FAILED " + label(key));
                        throw invalid;
                    }
                    if (code == 200) store(file, raw);
                    synchronized (lock) {
                        if (wanted(key, epoch) && readyBytes + d.size() <= READY_BYTES) {
                            ready.put(key, d); readyBytes += d.size(); failures.remove(key);
                        } else if (wanted(key, epoch)) {
                            // Do not repeatedly decode a large tile while awaiting GL capacity.
                            render.run(); return;
                        }
                    }
                    render.run();
                } catch (IOException | RuntimeException error) {
                    if (!wanted(key, epoch)) continue;
                    if (fetched == started) fetched = System.nanoTime();
                    if (error instanceof NativeTileClient.HttpFailure) code = ((NativeTileClient.HttpFailure) error).status;
                    long delay = error instanceof NativeTileClient.HttpFailure
                            ? ((NativeTileClient.HttpFailure) error).retryAfterMillis : 0;
                    synchronized (lock) {
                        TileRetryPolicy policy = new TileRetryPolicy(failures.get(key), TileRetryPolicy.now(), delay);
                        failures.put(key, policy); retryMs = Math.min(retryMs, policy.until - TileRetryPolicy.now());
                    }
                    DiagLog.log("sat tile " + label(key) + " FAILED http=" + code + " bytes=" + bytes
                            + " fetchMs=" + (fetched - started) / 1000000 + " decodeMs="
                            + (System.nanoTime() - fetched) / 1000000 + " uploadMs=0 error=" + error.getClass().getSimpleName());
                } finally { synchronized (lock) { fetching.remove(selected); } }
            }
        } finally {
            synchronized (lock) {
                pumps--;
                if (!closed && active) {
                    if (retryMs != Long.MAX_VALUE) { main.removeCallbacks(retry); main.postDelayed(retry, Math.max(1, retryMs)); }
                    if (wakeAgain) wake();
                }
            }
        }
    }

    /** Purpose: JPEG to explicit RGB5551 and RGBA8 fallback, off GL, retaining original resolution.
     * Invocation: worker after successful non-empty fetch. Contract: bounds <=4M pixels; no density scaling;
     * top-down row zero maps to texture v=0. iOS evidence: (RGB555 << 1) | 1, requirement 3. */
    private static Decoded decode(TileKey key, long epoch, byte[] raw, int code, long fetchMs) throws IOException {
        long started = System.nanoTime();
        BitmapFactory.Options options = new BitmapFactory.Options(); options.inJustDecodeBounds = true;
        BitmapFactory.decodeByteArray(raw, 0, raw.length, options);
        long pixels = (long) options.outWidth * options.outHeight;
        if (options.outWidth <= 0 || options.outHeight <= 0 || pixels > 4L * 1024 * 1024)
            throw new IOException("sat JPEG dimensions invalid");
        options.inJustDecodeBounds = false; options.inScaled = false; options.inPreferredConfig = Bitmap.Config.ARGB_8888;
        Bitmap bitmap = BitmapFactory.decodeByteArray(raw, 0, raw.length, options);
        if (bitmap == null) throw new IOException("sat JPEG decode returned null");
        try {
            int w = bitmap.getWidth(), h = bitmap.getHeight();
            ByteBuffer rgb = ByteBuffer.allocateDirect(w * h * 2).order(ByteOrder.nativeOrder());
            ByteBuffer rgba = ByteBuffer.allocateDirect(w * h * 4);
            int[] row = new int[w];
            for (int y = 0; y < h; y++) {
                bitmap.getPixels(row, 0, w, 0, y, w, 1);
                for (int pixel : row) {
                    int r = pixel >> 16 & 255, g = pixel >> 8 & 255, b = pixel & 255;
                    rgb.putShort((short) ((r >> 3) << 11 | (g >> 3) << 6 | (b >> 3) << 1 | 1));
                    rgba.put((byte) r).put((byte) g).put((byte) b).put((byte) 255);
                }
            }
            rgb.flip(); rgba.flip();
            return new Decoded(key, epoch, w, h, rgb, rgba, code, raw.length, fetchMs, (System.nanoTime() - started) / 1000000);
        } finally { bitmap.recycle(); }
    }

    /** Purpose: versioned raw-JPEG LRU using app cache conventions. Invocation: sole worker after decode.
     * Contract: trim BEFORE writing, atomic rename, bounded to live disk budget; errors are logged. */
    private synchronized void store(File file, byte[] raw) {
        File temp = new File(disk, file.getName() + ".tmp");   // per tile: parallel pumps never share a temp file
        try {
            long cap = (long) tune("TESTAPP_SAT_DISK_MB", 150, 1, 1024) << 20;
            if (raw.length > cap) return;
            trimDisk(raw.length);
            Files.write(temp.toPath(), raw);
            if (!temp.renameTo(file)) throw new IOException("sat cache rename failed");
        } catch (IOException error) {
            DiagLog.log("sat cache FAILED " + error.getMessage());
        } finally { if (temp.exists() && !temp.delete()) DiagLog.log("sat cache temp cleanup FAILED"); }
    }

    /** Purpose: enforce disk budget on reopen, hits and writes, including lowered live limits.
     * Invocation: sole IO worker. Contract: bytes are subtracted only after successful deletion. */
    private synchronized void trimDisk(long incoming) throws IOException {
        long cap = (long) tune("TESTAPP_SAT_DISK_MB", 150, 1, 1024) << 20;
        File[] files = disk.listFiles((dir, name) -> name.endsWith(".jpg"));
        if (files == null) throw new IOException("sat cache listing failed");
        java.util.Arrays.sort(files, java.util.Comparator.comparingLong(File::lastModified));
        long total = 0; for (File f : files) total += f.length();
        for (File f : files) {
            if (total + incoming <= cap) break;
            long n = f.length(); if (!f.delete()) throw new IOException("sat cache eviction failed"); total -= n;
        }
    }

    /** Purpose: opaque raster pass with the existing camera on GLES. Invocation: GL thread before vector paths. */
    void draw(MapScene.Scene scene, float[] camera) { gles.camera = camera; draw(scene, gles); }

    /** Purpose: opaque raster pass, backend-neutral. Invocation: the backend's render thread before vector paths.
     * Contract: release on generation changes; upload budget; full mip-chain GPU accounting includes RGBA fallback.
     * Each visible cell walks nearest loaded ancestor and crops its UVs; no fade, reverse alpha or CLUT. One backend owns
     * `textures` at a time: a different backend's textures died with it and are forgotten without GPU calls. */
    void draw(MapScene.Scene scene, Gpu gpu) {
        gpu.clear();
        long epoch;
        synchronized (lock) { if (!active) return; epoch = generation; }
        if (owner != gpu) { if (owner != null) release(owner, false); owner = gpu; }
        if (glGeneration != epoch) { release(gpu, true); glGeneration = epoch; }
        long cap = (long) tune("TESTAPP_SAT_GPU_MB", 96, 1, 512) << 20;
        if (cap != lastBudget) { synchronized (lock) { budgetHeld.clear(); } lastBudget = cap; }
        trim(cap, 0);
        long until = System.nanoTime() + (long) (tune("TESTAPP_SAT_UPLOAD_MS", 4, 1, 16) * 1000000);
        while (true) {
            Decoded d;
            synchronized (lock) {
                Iterator<Decoded> it = ready.values().iterator(); if (!it.hasNext()) break;
                d = it.next(); it.remove(); readyBytes -= d.size();
                if (d.generation == epoch) uploading.add(d.key);
            }
            if (d.generation != epoch) continue;
            long reserve = mipBytes(d.width, d.height, 4);
            if (reserve > cap) {
                synchronized (lock) { budgetHeld.add(d.key); uploading.remove(d.key); }
                DiagLog.log("sat tile " + label(d.key) + " FAILED http=" + d.code + " bytes=" + d.bytes
                        + " fetchMs=" + d.fetchMs + " decodeMs=" + d.decodeMs + " uploadMs=0 error=GPU-budget");
                continue;
            }
            trim(cap, reserve);
            long started = System.nanoTime();
            try {
                Texture texture = gpu.upload(d.key, d.width, d.height, d.rgb, d.rgba);
                Texture previous = textures.put(d.key, texture);
                if (previous != null) { gpu.delete(previous); gpuBytes -= previous.bytes; }
                gpuBytes += texture.bytes;
                synchronized (lock) { resident.add(d.key); }
                DiagLog.log("sat tile " + label(d.key) + " ok http=" + d.code + " bytes=" + d.bytes
                        + " fetchMs=" + d.fetchMs + " decodeMs=" + d.decodeMs + " uploadMs=" + (System.nanoTime() - started) / 1000000);
            } catch (RuntimeException error) {
                synchronized (lock) { failures.put(d.key, new TileRetryPolicy(failures.get(d.key), TileRetryPolicy.now(), 0)); }
                DiagLog.log("sat tile " + label(d.key) + " FAILED http=" + d.code + " bytes=" + d.bytes
                        + " fetchMs=" + d.fetchMs + " decodeMs=" + d.decodeMs + " uploadMs=" + (System.nanoTime() - started) / 1000000
                        + " error=" + error.getMessage());
            } finally { synchronized (lock) { uploading.remove(d.key); } }
            if (System.nanoTime() >= until) break;
        }
        try { gpu.begin(); }
        catch (RuntimeException error) { DiagLog.log("sat program FAILED " + error.getMessage()); throw error; }
        drawn = standins = 0;
        // Stand-ins first, exact detail on top. Cells are disjoint, including world-wrap copies.
        for (int pass = 0; pass < 2; pass++) for (Placement p : scene.satelliteTiles) {
            TileKey sourceKey = p.key; Texture texture = textures.get(sourceKey);
            while (texture == null && sourceKey.z > 1) {
                sourceKey = new TileKey(sourceKey.z - 1, sourceKey.x >> 1, sourceKey.y >> 1);
                texture = textures.get(sourceKey);
            }
            if (texture == null) continue;
            if ((sourceKey.z == p.key.z ? 1 : 0) != pass) continue;
            int factor = 1 << (p.key.z - sourceKey.z);
            float u = (p.key.x - sourceKey.x * factor) / (float) factor;
            float v = (p.key.y - sourceKey.y * factor) / (float) factor;
            gpu.quad(texture, (float) ((p.x - scene.x) * scene.unit), (float) ((scene.y - p.y) * scene.unit),
                    (float) (p.span * scene.unit), u, v, 1f / factor, 1f / factor);
            drawn++; if (sourceKey.z != p.key.z) standins++;
        }
        gpu.end();
        wake();
        synchronized (lock) { if (!ready.isEmpty()) render.run(); }
    }

    /** Purpose: count every mip level exactly. Invocation: admission and texture accounting. */
    private static long mipBytes(int w, int h, int bpp) {
        long bytes = 0;
        while (true) { bytes += (long) w * h * bpp; if (w == 1 && h == 1) return bytes; w = Math.max(1, w / 2); h = Math.max(1, h / 2); }
    }
    /** Purpose: enforce strict GPU bound before allocation. Invocation: GL admission/live budget change.
     * Contract: evicted wanted keys wait until demand changes, avoiding budget-driven download loops. */
    private void trim(long cap, long incoming) {
        Iterator<Map.Entry<TileKey, Texture>> it = textures.entrySet().iterator();
        while (gpuBytes + incoming > cap && it.hasNext()) {
            Map.Entry<TileKey, Texture> e = it.next(); owner.delete(e.getValue());
            gpuBytes -= e.getValue().bytes;
            synchronized (lock) { resident.remove(e.getKey()); if (wantedSet.contains(e.getKey())) budgetHeld.add(e.getKey()); }
            it.remove();
        }
    }
    /** Purpose: the GLES30 half (the unchanged pre-split texture/program calls, moved here). Invocation: GL thread via
     * draw(scene, camera). Contract: identical call order to the pre-split draw: clear, uploads, program/VAO/camera/texture
     * unit, per-quad tile+uv uniforms and strip, VAO unbind + error check. */
    private static final class GlesGpu implements Gpu {
        float[] camera;
        private int program, vao, cameraUniform, tileUniform, uvUniform;
        @Override public void clear() {
            GLES30.glDisable(GLES30.GL_BLEND); GLES30.glDisable(GLES30.GL_DEPTH_TEST);
            GLES30.glDisable(GLES30.GL_STENCIL_TEST); GLES30.glDisable(GLES30.GL_SCISSOR_TEST);
            GLES30.glClearColor(0.3176f, 0.3176f, 0.3176f, 1f); GLES30.glClear(GLES30.GL_COLOR_BUFFER_BIT);
        }
        @Override public void delete(Texture texture) { GLES30.glDeleteTextures(1, new int[] {(int) texture.handle}, 0); }
        @Override public void begin() {
            ensureProgram();
            GLES30.glUseProgram(program); GLES30.glBindVertexArray(vao);
            GLES30.glUniformMatrix4fv(cameraUniform, 1, false, camera, 0); GLES30.glActiveTexture(GLES30.GL_TEXTURE0);
        }
        @Override public void quad(Texture texture, float x, float y, float span, float u, float v, float du, float dv) {
            GLES30.glUniform4f(tileUniform, x, y, span, 0);
            GLES30.glUniform4f(uvUniform, u, v, du, dv);
            GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, (int) texture.handle); GLES30.glDrawArrays(GLES30.GL_TRIANGLE_STRIP, 0, 4);
        }
        @Override public void end() { GLES30.glBindVertexArray(0); check("draw"); }
        @Override public void dispose(boolean current) {
            if (current) {
                if (program != 0) GLES30.glDeleteProgram(program);
                if (vao != 0) GLES30.glDeleteVertexArrays(1, new int[] {vao}, 0);
            }
            program = vao = 0;
        }
        /** Purpose: upload RGB5551, fall back explicitly to RGBA8 on driver failure.
         * Invocation: GL only, worker-packed buffers. Contract: linear mipmaps/clamp, no decode or pixel loops here. */
        @Override public Texture upload(TileKey key, int width, int height, ByteBuffer rgb, ByteBuffer rgba) {
            int[] id = new int[1]; GLES30.glGenTextures(1, id, 0);
            boolean success = false;
            try {
                GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, id[0]); GLES30.glPixelStorei(GLES30.GL_UNPACK_ALIGNMENT, 1);
                GLES30.glBindBuffer(GLES30.GL_PIXEL_UNPACK_BUFFER, 0);
                GLES30.glPixelStorei(GLES30.GL_UNPACK_ROW_LENGTH, 0);
                GLES30.glPixelStorei(GLES30.GL_UNPACK_SKIP_ROWS, 0); GLES30.glPixelStorei(GLES30.GL_UNPACK_SKIP_PIXELS, 0);
                GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_MIN_FILTER, GLES30.GL_LINEAR_MIPMAP_LINEAR);
                GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_MAG_FILTER, GLES30.GL_LINEAR);
                GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_WRAP_S, GLES30.GL_CLAMP_TO_EDGE);
                GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_WRAP_T, GLES30.GL_CLAMP_TO_EDGE);
                check("texture setup");
                GLES30.glTexImage2D(GLES30.GL_TEXTURE_2D, 0, GLES30.GL_RGB5_A1, width, height, 0,
                        GLES30.GL_RGBA, GLES30.GL_UNSIGNED_SHORT_5_5_5_1, rgb);
                int error = GLES30.glGetError(), bpp = 2;
                if (error != GLES30.GL_NO_ERROR) {
                    DiagLog.log("sat tile " + label(key) + " RGB5551 FAILED gl=" + error + " fallback=RGBA8");
                    GLES30.glTexImage2D(GLES30.GL_TEXTURE_2D, 0, GLES30.GL_RGBA8, width, height, 0,
                            GLES30.GL_RGBA, GLES30.GL_UNSIGNED_BYTE, rgba); bpp = 4; check("RGBA8 upload");
                }
                GLES30.glGenerateMipmap(GLES30.GL_TEXTURE_2D); check("mipmaps"); success = true;
                return new Texture(id[0], mipBytes(width, height, bpp));
            } finally { if (!success) GLES30.glDeleteTextures(1, id, 0); }
        }
        /** Purpose: create one unit quad program using the existing shader compiler and native camera.
         * Invocation: first GL raster frame. Contract: gl_VertexID needs no per-tile vertex buffers;
         * texture row zero is north; no color lookup, alpha inversion or fade. */
        private void ensureProgram() {
            if (program != 0) return;
            String vs = "#version 300 es\nuniform mat4 camera; uniform vec4 tile; uniform vec4 uv; out highp vec2 tex;\n"
                    + "void main(){ vec2 p=vec2(float(gl_VertexID&1),float(gl_VertexID>>1));"
                    + "tex=uv.xy+p*uv.zw; gl_Position=camera*vec4(tile.xy+vec2(p.x,-p.y)*tile.z,0.,1.);}";
            String fs = "#version 300 es\nprecision highp float; in vec2 tex; uniform sampler2D image; out vec4 colour;"
                    + "void main(){colour=vec4(texture(image,tex).rgb,1.);}";
            int vertex = MapRoadLabels.shader(GLES30.GL_VERTEX_SHADER, vs), fragment = 0, candidate = 0;
            try {
                fragment = MapRoadLabels.shader(GLES30.GL_FRAGMENT_SHADER, fs); candidate = GLES30.glCreateProgram();
                GLES30.glAttachShader(candidate, vertex); GLES30.glAttachShader(candidate, fragment); GLES30.glLinkProgram(candidate);
                int[] status = new int[1]; GLES30.glGetProgramiv(candidate, GLES30.GL_LINK_STATUS, status, 0);
                if (status[0] == 0) throw new IllegalStateException("sat link " + GLES30.glGetProgramInfoLog(candidate));
                GLES30.glUseProgram(candidate); cameraUniform = GLES30.glGetUniformLocation(candidate, "camera");
                tileUniform = GLES30.glGetUniformLocation(candidate, "tile"); uvUniform = GLES30.glGetUniformLocation(candidate, "uv");
                GLES30.glUniform1i(GLES30.glGetUniformLocation(candidate, "image"), 0);
                GLES30.glGenVertexArrays(1, status, 0); vao = status[0]; check("program"); program = candidate; candidate = 0;
            } finally {
                GLES30.glDeleteShader(vertex); if (fragment != 0) GLES30.glDeleteShader(fragment);
                if (candidate != 0) GLES30.glDeleteProgram(candidate);
            }
        }
    }
    /** Purpose: surface GL errors through NativeGpuRenderer's existing visible error callback and DiagLog. */
    private static void check(String stage) {
        int error = GLES30.glGetError();
        if (error != GLES30.GL_NO_ERROR) { DiagLog.log("sat FAILED " + stage + " gl=" + error); throw new IllegalStateException("sat " + stage + " gl=" + error); }
    }
    /** Purpose/Invocation: compact noncredential tile identity in automatic diagnostics. */
    private static String label(TileKey key) { return key.z + "/" + key.x + "/" + key.y; }

    /** Purpose: drop every satellite GL object on mode exit or confirmed context loss (GLES entry).
     * Invocation: GL queue/draw with current=true, or renderer abandon after context destruction.
     * Contract: false makes no GL calls; CPU decoded buffers may be reused after context recreation. */
    void release(boolean current) { release(gles, current); }

    /** Purpose: free (current=true) or forget (false) the textures of `caller`'s backend (Step 9 split, 2026-12-10).
     * Invocation: that backend's render thread (GLES: GL thread; Vulkan: VulkanMapPlanner on the render worker).
     * Contract: only the backend that owns `textures` acts; any other caller changes nothing, so the GL thread never
     * touches Vulkan-owned textures (or the reverse). */
    void release(Gpu caller, boolean current) {
        if (owner != caller) return;
        if (current) for (Texture texture : textures.values()) caller.delete(texture);
        caller.dispose(current);
        textures.clear(); gpuBytes = 0; glGeneration = -1;
        synchronized (lock) { resident.clear(); budgetHeld.clear(); uploading.clear(); }
    }
}
