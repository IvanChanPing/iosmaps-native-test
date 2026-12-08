package com.iosmaps.renderer.demo;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.net.URL;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.security.GeneralSecurityException;
import java.security.MessageDigest;
import java.security.SecureRandom;
import java.util.Base64;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;
import javax.crypto.Cipher;
import javax.crypto.spec.IvParameterSpec;
import javax.crypto.spec.SecretKeySpec;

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
 * texture 0 + UVs = green statue, gold flame, beige pedestal); what texture 1 is for is NOT known. atlas() stacks the
 * mesh's material textures vertically into one ASTC 8x8 file (block rows concatenate; narrower images pad each row with
 * their last block) and returns per-material rects for buildMesh. Live key TESTAPP_TREE_TEXTURES (1 on, 0 off) in
 * NativeGpuRenderer switches sampling off without a rebuild.
 * Invocation: NativeTileClient publishes the manifest token + style 59/60 versions; NativeGpuRenderer asks mesh() on
 * the GL thread (never blocks); one background worker downloads, caches on disk and builds meshes natively (dvas.cpp).
 * Contract: mesh() returns 28-byte-vertex bytes or null while loading/failed; failures retry after 30 s.
 */
final class TreeAssets {
    static final TreeAssets INSTANCE = new TreeAssets();
    static final int LODS = 3;
    private static final String SALT = "4cjLaD4jGRwlQ9U";
    private static final String HOST = "https://gspe19-ssl.ls.apple.com/asset/v3/";
    private static final long RETRY_NS = 30_000_000_000L;
    private static final okhttp3.OkHttpClient HTTP = new okhttp3.OkHttpClient.Builder()
            .connectTimeout(30, java.util.concurrent.TimeUnit.SECONDS)
            .readTimeout(30, java.util.concurrent.TimeUnit.SECONDS)
            .callTimeout(45, java.util.concurrent.TimeUnit.SECONDS).build();

    private final SecureRandom random = new SecureRandom();
    private final String sid;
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
                e.value = nativeGround(fetch("material", id, version, 60));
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

    // Lane dashes (Claude 2026-12-08): one LaneDash.Pattern per integer zoom 0..26 for each lane DvMt material.
    private final ConcurrentHashMap<String, LaneDash.Pattern[]> lanePatterns = new ConcurrentHashMap<>();
    /** Purpose: bounded, shared paint texture/visibility metadata, decoded on tile workers.
     * Invocation: lanePattern and GroundPaint preparation; peekPaint is GL-safe, no I/O.
     * Contract: existing signed style60 disk cache, ordinary ribbon client0=3; 96 entries,
     * one RGBA glyph shared across all records/zooms. Missing asset stays absent and logs.
     * Verification: real DvMt fixture boundary and PNG tests. */
    static final class PaintMaterial {
        final DaVinciMaterial[] zooms = new DaVinciMaterial[27];
        byte[] rgba;
        int width, height;
        DaVinciMaterial at(float z) { return zooms[Math.max(0, Math.min(26, (int) Math.floor(z)))]; }
    }
    private final java.util.Map<String, PaintMaterial> paintMaterials = java.util.Collections.synchronizedMap(
            new java.util.LinkedHashMap<String, PaintMaterial>(16, 0.75f, true) {
                @Override protected boolean removeEldestEntry(java.util.Map.Entry<String, PaintMaterial> e) { return size() > 96; }
            });
    private final java.util.Map<String, Long> paintFailures = java.util.Collections.synchronizedMap(
            new java.util.LinkedHashMap<String, Long>(16, 0.75f, true) {
                @Override protected boolean removeEldestEntry(java.util.Map.Entry<String, Long> e) { return size() > 96; }
            });
    PaintMaterial peekPaint(long id) { return paintMaterials.get(version60 + ":" + Long.toUnsignedString(id)); }
    PaintMaterial paintMaterial(long id) {
        String version = version60, key = version + ":" + Long.toUnsignedString(id);
        PaintMaterial ready = paintMaterials.get(key);
        if (ready != null || version == null || token == null || id == 0) return ready;
        Long failure = paintFailures.get(key);
        if (failure != null && System.nanoTime() - failure < RETRY_NS) return null;
        try {
            byte[] data = fetch("material", id, version, 60);
            PaintMaterial p = new PaintMaterial();
            for (int z = 0; z < 27; z++) p.zooms[z] = DaVinciMaterial.decode(data, z, java.util.Collections.emptyMap(), 3);
            byte[] texture = p.zooms[17].texture;
            if (texture != null) {
                android.graphics.Bitmap b = android.graphics.BitmapFactory.decodeByteArray(texture, 0, texture.length);
                if (b == null) throw new IOException("Undecodable paint texture");
                try {
                    p.width = b.getWidth(); p.height = b.getHeight();
                    if ((long) p.width * p.height > (1 << 20)) throw new IOException("Paint texture too large");
                    int[] argb = new int[p.width * p.height]; b.getPixels(argb, 0, p.width, 0, 0, p.width, p.height);
                    p.rgba = new byte[argb.length * 4];
                    for (int i = 0; i < argb.length; i++) {
                        p.rgba[4*i] = p.rgba[4*i+1] = p.rgba[4*i+2] = (byte) 255;
                        p.rgba[4*i+3] = (byte) (argb[i] >>> 24);
                    }
                } finally { b.recycle(); }
            }
            paintMaterials.put(key, p);
            paintFailures.remove(key);
            return p;
        } catch (IOException | RuntimeException error) {
            paintFailures.put(key, System.nanoTime());
            DiagLog.log("paint material=" + Long.toHexString(id) + " missing=" + error.getClass().getSimpleName());
            return null;
        }
    }
    boolean paintVisible(long id, float zoom) {
        if (id == 0) return true;
        PaintMaterial p = peekPaint(id); return p != null && p.at(zoom).visible;
    }
    private final ConcurrentHashMap<String, Long> laneFailedAt = new ConcurrentHashMap<>();
    /** Purpose: the dash/stripe layout of one lane material (style-60 DvMt, ribbon selector client0=3).
     * Invocation: tile workers while building lane geometry (NativeMapGeometry / DetailedSurface), never the GL thread.
     * Contract: blocking fetch through the signed disk cache on first use, cached per material; null while assets are
     * unavailable or after a failure (30 s retry) -> the caller draws the lane solid as before. Width absent -> 0.2 m
     * (native live default, 8781e79 TESTAPP_RIBBON_DEFAULT_WIDTH_M). Logs one lanePattern line per material.
     * Verification: host decode of the 9 real Manhattan lane materials (/tmp/lanedash); device UNVERIFIED. */
    LaneDash.Pattern lanePattern(long id, int zoom) {
        paintMaterial(id);
        String version = version60;
        if (version == null || token == null || id == 0) return null;
        String key = version + ":" + Long.toUnsignedString(id);
        LaneDash.Pattern[] ready = lanePatterns.get(key);
        int z = Math.max(0, Math.min(26, zoom));
        if (ready != null) return ready[z];
        Long failed = laneFailedAt.get(key);
        if (failed != null && System.nanoTime() - failed < RETRY_NS) return null;
        try {
            byte[] data = fetch("material", id, version, 60);
            LaneDash.Pattern[] all = new LaneDash.Pattern[27];
            byte[] lastTexture = null; boolean[] mask = null; int w = 0, h = 0;
            for (int zoomLevel = 0; zoomLevel < 27; zoomLevel++) {
                DaVinciMaterial m = DaVinciMaterial.decode(data, zoomLevel, java.util.Collections.emptyMap(), 3);
                float width = m.lineWidth == null ? 0.2f : m.lineWidth;
                if (m.texture == null) { all[zoomLevel] = LaneDash.solid(width); continue; }
                if (lastTexture == null || !java.util.Arrays.equals(lastTexture, m.texture)) {
                    android.graphics.Bitmap bitmap = android.graphics.BitmapFactory.decodeByteArray(m.texture, 0, m.texture.length);
                    if (bitmap == null) throw new IOException("Undecodable lane texture format " + m.textureFormat);
                    try {
                        w = bitmap.getWidth(); h = bitmap.getHeight();
                        int[] argb = new int[Math.multiplyExact(w, h)];
                        bitmap.getPixels(argb, 0, w, 0, 0, w, h);
                        mask = new boolean[argb.length];
                        for (int i = 0; i < argb.length; i++) mask[i] = ((argb[i] >> 16) & 0xff) > 127;
                    } finally { bitmap.recycle(); }
                    lastTexture = m.texture;
                }
                all[zoomLevel] = LaneDash.fromMask(width, w, h, mask);
            }
            lanePatterns.put(key, all);
            laneFailedAt.remove(key);
            DiagLog.log("lanePattern id=" + Long.toHexString(id) + " z17 " + all[17] + " z" + z + " " + all[z]);
            return all[z];
        } catch (IOException | RuntimeException error) {
            laneFailedAt.put(key, System.nanoTime());
            DiagLog.log("lanePattern id=" + Long.toHexString(id) + " fail " + error.getClass().getSimpleName() + ":" + error.getMessage());
            return null;
        }
    }

    /** DvMt ground values for zooms 0..26 with nativeColour's variant choice (day 0, emphasis 1: keys 0/1 -> 0, 69/81 -> 1,
     *  most specific match) and one-based parent inheritance falling back to the sheet; half-open zoom ranges. */
    static GroundMaterial nativeGround(byte[] data) throws IOException {
        GroundMaterial out = new GroundMaterial();
        for (int zoom = 0; zoom < 27; zoom++) {
            ByteBuffer in = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN);
            try {
                if (data.length < 20 || in.getInt() != 0x744d7644) throw new IOException("Not a DvMt material");
                int version = in.getInt(); in.getLong(); in.getShort();
                long[] sheet = scalars(in, version, zoom);   // consumes the sheet block
                int count = in.getShort() & 65535;
                int[] parents = new int[count]; long[][] values = new long[count][];
                int chosen = -1, specificity = -1;
                for (int m = 0; m < count; m++) {
                    parents[m] = version >= 19 ? (in.getShort() & 65535) - 1 : -1;
                    if (parents[m] >= count) throw new IOException("DvMt parent index");
                    int pairs = in.getShort() & 65535;
                    boolean matches = true;
                    for (int p = 0; p < pairs; p++) {
                        int key = in.getShort() & 65535, value = in.getInt();
                        int wanted = key == 1 || key == 0 ? 0 : key == 69 || key == 81 ? 1 : -1;
                        if (wanted < 0 || wanted != value) matches = false;
                    }
                    values[m] = scalars(in, version, zoom);
                    if (version >= 20) varint(in);
                    if (matches && pairs > specificity) { chosen = m; specificity = pairs; }
                }
                long rgb = inheritedScalar(values, parents, chosen, sheet, 0);
                long alpha = inheritedScalar(values, parents, chosen, sheet, 1);
                long z = inheritedScalar(values, parents, chosen, sheet, 2);
                out.rgb[zoom] = rgb != Long.MIN_VALUE ? (int) rgb | 0xff000000 : 0xffffffff;
                out.alpha[zoom] = alpha != Long.MIN_VALUE ? Float.intBitsToFloat((int) alpha) : 1f;
                out.z[zoom] = z != Long.MIN_VALUE ? (int) z : 0;
            } catch (java.nio.BufferUnderflowException | IllegalArgumentException bad) {
                throw new IOException("Truncated DvMt material", bad);
            }
        }
        return out;
    }

    private static long inheritedScalar(long[][] values, int[] parents, int selected, long[] sheet, int slot) throws IOException {
        for (int hops = 0; selected >= 0; hops++, selected = parents[selected]) {
            if (hops >= values.length) throw new IOException("DvMt parent cycle");
            if (values[selected][slot] != Long.MIN_VALUE) return values[selected][slot];
        }
        return sheet[slot];
    }

    /** One property block: {key 27 RGB (0x00RRGGBB), key 26 alpha float bits, key 9 int}; Long.MIN_VALUE = absent.
     *  Same grammar and half-open zoom-range rule as {@link #properties}; consumes the block. */
    private static long[] scalars(ByteBuffer in, int version, int zoom) throws IOException {
        long[] out = {Long.MIN_VALUE, Long.MIN_VALUE, Long.MIN_VALUE};
        int count = in.getShort() & 0xffff;
        for (int p = 0; p < count; p++) {
            int kind = in.get() & 0xff;
            long size = version >= 21 ? varint(in) : 0;
            if (kind >= 10) { in.position(in.position() + (int) size); continue; }
            int key = in.get() & 0xff, flag = in.get() & 0xff;
            int ranges = flag == 0 ? 1 : in.get() & 0xff;
            long first = Long.MIN_VALUE, inRange = Long.MIN_VALUE;
            for (int r = 0; r < ranges; r++) {
                int start = 0, end = 24;
                if (flag != 0) { start = in.get() & 0xff; end = in.get() & 0xff; }
                long raw;
                if (kind == 7) { int rr = in.get() & 0xff, g = in.get() & 0xff, b = in.get() & 0xff; raw = (rr << 16) | (g << 8) | b; }
                else if (kind == 2 || kind == 3) raw = in.getInt();
                else { value(in, kind); continue; }
                if (r == 0) first = raw;
                if (inRange == Long.MIN_VALUE && zoom >= start && (zoom < end || zoom == end && r == ranges - 1)) inRange = raw;
            }
            long v = inRange != Long.MIN_VALUE ? inRange : first;
            if (key == 27 && kind == 7) out[0] = v;
            else if (key == 26 && kind == 3) out[1] = v;
            else if (key == 9 && kind == 2) out[2] = v;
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
                byte[] data = fetch("material", id, version, 60);
                int[] colours = new int[27];
                for (int z = 0; z < colours.length; z++) colours[z] = nativeColour(data, z);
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

    /** Purpose: select ordinary daytime DaVinci material colour, preserving one-based parent inheritance.
     * Invocation: material worker and host fixture probe. Contract: most-specific matching selector record;
     * absent RGB key 27 inherits independently of RGBA key 8; missing both resolves white. Parent cycles and
     * invalid references fail explicitly. Existing numeric tree-variant selection remains unchanged.
     * Verification: both Queensboro materials and the crosswalk at native zoom boundaries. */
    static int nativeColour(byte[] data, int zoom) throws IOException {
        ByteBuffer in = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN);
        try {
            if (data.length < 20 || in.getInt() != 0x744d7644) throw new IOException("Not a DvMt material");
            int version = in.getInt(); in.getLong(); in.getShort();
            int start = in.position();
            int sheetRgb = properties(in, version, zoom, 27, true);
            in.position(start);
            int sheetRgba = properties(in, version, zoom, 8, true);
            int count = in.getShort() & 65535;
            int[] parents = new int[count], rgb = new int[count], rgba = new int[count];
            int chosen = -1, specificity = -1;
            for (int m = 0; m < count; m++) {
                parents[m] = version >= 19 ? (in.getShort() & 65535) - 1 : -1;
                if (parents[m] >= count) throw new IOException("DvMt parent index");
                int pairs = in.getShort() & 65535;
                boolean matches = true;
                for (int p = 0; p < pairs; p++) {
                    int key = in.getShort() & 65535, value = in.getInt();
                    int wanted = key == 1 || key == 0 ? 0 : key == 69 || key == 81 ? 1 : -1;
                    if (wanted < 0 || wanted != value) matches = false;
                }
                start = in.position();
                rgb[m] = properties(in, version, zoom, 27, true);
                in.position(start);
                rgba[m] = properties(in, version, zoom, 8, true);
                if (version >= 20) varint(in);
                if (matches && pairs > specificity) { chosen = m; specificity = pairs; }
            }
            int colour = inherited(rgb, parents, chosen, sheetRgb);
            int factor = inherited(rgba, parents, chosen, sheetRgba);
            return colour != 0 ? (colour & 0x00ffffff) | (factor != 0 ? factor & 0xff000000 : 0xff000000)
                    : factor != 0 ? factor : 0xffffffff;
        } catch (java.nio.BufferUnderflowException | IllegalArgumentException bad) {
            throw new IOException("Truncated DvMt material", bad);
        }
    }

    private static int inherited(int[] values, int[] parents, int selected, int sheet) throws IOException {
        for (int hops = 0; selected >= 0; hops++, selected = parents[selected]) {
            if (hops >= values.length) throw new IOException("DvMt parent cycle");
            if (values[selected] != 0) return values[selected];
        }
        return sheet;
    }

    private TreeAssets() {
        StringBuilder digits = new StringBuilder(40);
        for (int i = 0; i < 40; i++) digits.append((char) ('0' + random.nextInt(10)));
        sid = digits.toString();
    }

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
            try { System.loadLibrary("iosmaps_renderer"); } catch (UnsatisfiedLinkError error) { throw new IOException("Native decoder unavailable", error); }
            byte[] model = fetch("model", asset, version59, 59);
            long[] materials = modelMaterials(model, map);
            if (materials == null || materials.length == 0) throw new IOException("Model " + Long.toHexString(asset) + " binds nothing for map " + Long.toHexString(map));
            int[] argb = new int[materials.length];
            byte[][] textures = new byte[materials.length][];
            for (int i = 0; i < materials.length; i++) {
                byte[] material = fetch("material", materials[i], version60, 60);
                textures[i] = firstTexture(material);
                // Textured: shader = texture x this colour (tree textures are pure grey, all 43 surveyed); a textured
                // material without a colour (landmarks: no sheet key 8) gets white, not the grey fallback.
                argb[i] = baseColour(material, variant, zoom, textures[i] != null ? 0xffffffff : 0xff808080);
            }
            float[] rects = new float[materials.length * 4];
            byte[] atlas = atlas(textures, rects);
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
        String url = HOST + kind + "/" + Long.toUnsignedString(id) + "/" + version + "?style=" + style + "&preflight=2";
        okhttp3.Request request = new okhttp3.Request.Builder().url(sign(url)).build();
        byte[] body;
        try (okhttp3.Response response = HTTP.newCall(request).execute()) {
            if (response.code() != 200 || response.body() == null)
                throw new IOException(kind + " " + Long.toHexString(id) + " HTTP " + response.code());
            body = response.body().bytes();
        }
        if (body.length > 2 && (body[0] & 0xff) == 0x1f && (body[1] & 0xff) == 0x8b) {
            try (InputStream in = new java.util.zip.GZIPInputStream(new java.io.ByteArrayInputStream(body));
                 ByteArrayOutputStream out = new ByteArrayOutputStream()) {
                byte[] buffer = new byte[8192];
                for (int n; (n = in.read(buffer)) != -1;) {
                    if (out.size() + n > (16 << 20)) throw new IOException("Asset too large");
                    out.write(buffer, 0, n);
                }
                body = out.toByteArray();
            }
        }
        netFetches.incrementAndGet();
        if (file != null) {
            File temp = new File(file.getPath() + ".tmp");
            try { java.nio.file.Files.write(temp.toPath(), body); if (!temp.renameTo(file)) temp.delete(); }
            catch (IOException ignored) { temp.delete(); }
        }
        return body;
    }

    /** Apple asset URL signer (same scheme as AppleFlyoverSource.sign, plus the sid parameter inside the signed text). */
    private String sign(String url) throws IOException {
        String alphabet = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
        StringBuilder nonce = new StringBuilder(16);
        for (int i = 0; i < 16; i++) nonce.append(alphabet.charAt(random.nextInt(alphabet.length())));
        long expiry = System.currentTimeMillis() / 1000 + 4200;
        URL parsed = new URL(url);
        String signed = parsed.getPath() + "?" + parsed.getQuery() + "&sid=" + sid;
        String access;
        try {
            byte[] key = MessageDigest.getInstance("SHA-256").digest((SALT + token + nonce).getBytes(StandardCharsets.US_ASCII));
            Cipher cipher = Cipher.getInstance("AES/CBC/PKCS5Padding");
            cipher.init(Cipher.ENCRYPT_MODE, new SecretKeySpec(key, "AES"), new IvParameterSpec(new byte[16]));
            byte[] enc = cipher.doFinal((signed + expiry + nonce).getBytes(StandardCharsets.US_ASCII));
            access = expiry + "_" + nonce + "_" + Base64.getEncoder().encodeToString(enc);
        } catch (GeneralSecurityException error) { throw new IOException("Asset signing unavailable", error); }
        StringBuilder encoded = new StringBuilder();
        for (char ch : access.toCharArray()) {
            if ((ch < 128 && Character.isLetterOrDigit(ch)) || "_.-~".indexOf(ch) >= 0) encoded.append(ch);
            else encoded.append('%').append(String.format(java.util.Locale.US, "%02X", (int) ch));
        }
        return url + "&sid=" + sid + "&accessKey=" + encoded;
    }

    /** DvMt base colour: material[variant] key 8 (kind 0 RGBA / kind 7 RGB) if variant >= 0 and present, else the
     *  sheet's key 8, else grey. A ranged colour uses the range containing {@code zoom}, else its first range. */
    static int baseColour(byte[] data, int variant, int zoom, int fallback) throws IOException {
        ByteBuffer in = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN);
        try {
            if (data.length < 20 || data[0] != 'D' || data[1] != 'v' || data[2] != 'M' || data[3] != 't') throw new IOException("Not a DvMt material");
            in.position(4);
            int version = in.getInt();
            in.getLong(); in.getShort();
            int sheet = properties(in, version, zoom);
            int count = in.getShort() & 0xffff, chosen = 0;
            for (int m = 0; m < count; m++) {
                if (version >= 19) in.getShort();
                int pairs = in.getShort() & 0xffff;
                in.position(in.position() + pairs * 6);
                int colour = properties(in, version, zoom);
                if (version >= 20) varint(in);
                if (m == variant) chosen = colour;
            }
            if (chosen != 0) return chosen;
            return sheet != 0 ? sheet : fallback;
        } catch (java.nio.BufferUnderflowException | IllegalArgumentException bad) { throw new IOException("Truncated DvMt material", bad); }
    }

    /** DvMt texture table entry 0 if it is an ASTC 8x8 file (magic 13 AB A1 5C), else null. Walks the same grammar as
     *  baseColour, then the table: u8 count; per texture u32 flags, u8 format (1 = ASTC), u8 tag, varint length, bytes. */
    static byte[] firstTexture(byte[] data) {
        ByteBuffer in = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN);
        try {
            if (data.length < 20 || data[0] != 'D' || data[1] != 'v' || data[2] != 'M' || data[3] != 't') return null;
            in.position(4);
            int version = in.getInt();
            in.getLong(); in.getShort();
            properties(in, version, 16);
            int count = in.getShort() & 0xffff;
            for (int m = 0; m < count; m++) {
                if (version >= 19) in.getShort();
                int pairs = in.getShort() & 0xffff;
                in.position(in.position() + pairs * 6);
                properties(in, version, 16);
                if (version >= 20) varint(in);
            }
            if (!in.hasRemaining()) return null;
            int textures = in.get() & 0xff;
            if (textures == 0) return null;
            in.getInt();
            int format = in.get() & 0xff;
            in.get();
            long length = varint(in);
            if (format != 1 || length < 16 || length > in.remaining()) return null;
            byte[] payload = new byte[(int) length];
            in.get(payload);
            boolean astc8 = (payload[0] & 0xff) == 0x13 && (payload[1] & 0xff) == 0xab && (payload[2] & 0xff) == 0xa1
                    && (payload[3] & 0xff) == 0x5c && payload[4] == 8 && payload[5] == 8 && payload[6] == 1;
            return astc8 ? payload : null;
        } catch (IOException | java.nio.BufferUnderflowException | IllegalArgumentException bad) { return null; }
    }

    private static int le24(byte[] b, int o) { return (b[o] & 0xff) | (b[o + 1] & 0xff) << 8 | (b[o + 2] & 0xff) << 16; }

    /** Stacks the ASTC 8x8 textures (null = none) top to bottom into one .astc file; rects[4i..] = u0, v0, du, dv of
     *  texture i inset by half a texel (0 = untextured). Height capped at 8192 px (later textures stay untextured). */
    static byte[] atlas(byte[][] textures, float[] rects) {
        int width = 0, height = 0;
        for (int i = 0; i < textures.length; i++) {
            byte[] t = textures[i];
            if (t == null) continue;
            int w = le24(t, 7), h = le24(t, 10);
            if (w <= 0 || h <= 0 || w % 8 != 0 || h % 8 != 0 || t.length != 16 + (w / 8) * (h / 8) * 16 || height + h > 8192) {
                textures[i] = null; continue;
            }
            width = Math.max(width, w); height += h;
        }
        if (height == 0) return null;
        int bw = width / 8;
        byte[] out = new byte[16 + bw * (height / 8) * 16];
        int y = 0;
        for (int i = 0; i < textures.length; i++) {
            byte[] t = textures[i];
            if (t == null) continue;
            if (y == 0) System.arraycopy(t, 0, out, 0, 16);
            int w = le24(t, 7), h = le24(t, 10), tw = w / 8;
            for (int r = 0; r < h / 8; r++) {
                int src = 16 + r * tw * 16, dst = 16 + ((y / 8 + r) * bw) * 16;
                System.arraycopy(t, src, out, dst, tw * 16);
                for (int c = tw; c < bw; c++) System.arraycopy(t, src + (tw - 1) * 16, out, dst + c * 16, 16);
            }
            rects[i * 4] = 0.5f / width; rects[i * 4 + 1] = (y + 0.5f) / height;
            rects[i * 4 + 2] = (w - 1f) / width; rects[i * 4 + 3] = (h - 1f) / height;
            y += h;
        }
        for (int k = 0; k < 3; k++) {   // header dims: 24-bit LE width, height, depth 1
            int v = k == 0 ? width : k == 1 ? height : 1;
            out[7 + k * 3] = (byte) v; out[8 + k * 3] = (byte) (v >> 8); out[9 + k * 3] = (byte) (v >> 16);
        }
        return out;
    }

    private static int properties(ByteBuffer in, int version, int zoom) throws IOException {
        return properties(in, version, zoom, 8, false);
    }

    // Purpose: share the existing property grammar with native RGB selection.
    // Contract: legacy tree calls retain inclusive range edges; DaVinci ranges use
    // [start,end), with the final endpoint included. Invocation: both colour readers.
    private static int properties(ByteBuffer in, int version, int zoom, int wantedKey, boolean halfOpen) throws IOException {
        int count = in.getShort() & 0xffff, colour = 0;
        for (int p = 0; p < count; p++) {
            int kind = in.get() & 0xff;
            long size = version >= 21 ? varint(in) : 0;
            if (kind >= 10) { in.position(in.position() + (int) size); continue; }
            int key = in.get() & 0xff, flag = in.get() & 0xff;
            int ranges = flag == 0 ? 1 : in.get() & 0xff;
            int first = 0, inRange = 0;
            for (int r = 0; r < ranges; r++) {
                int start = 0, end = 24;
                if (flag != 0) { start = in.get() & 0xff; end = in.get() & 0xff; }
                int value = value(in, kind);
                if (key == wantedKey && (kind == 0 || kind == 7)) {
                    if (r == 0) first = value;
                    if (inRange == 0 && zoom >= start && (zoom < end || zoom == end && (!halfOpen || r == ranges - 1))) inRange = value;
                }
            }
            if (key == wantedKey && (kind == 0 || kind == 7)) colour = inRange != 0 ? inRange : first;
        }
        return colour;
    }

    /** Reads one property value; returns ARGB for colour kinds 0/7, else 0 (skipped by exact size per kind). */
    private static int value(ByteBuffer in, int kind) throws IOException {
        switch (kind) {
            case 0: { int r = in.get() & 0xff, g = in.get() & 0xff, b = in.get() & 0xff, a = in.get() & 0xff;
                      return (a << 24) | (r << 16) | (g << 8) | b; }
            case 7: { int r = in.get() & 0xff, g = in.get() & 0xff, b = in.get() & 0xff;
                      return 0xff000000 | (r << 16) | (g << 8) | b; }
            case 1: case 4: in.get(); return 0;
            case 2: case 3: in.getInt(); return 0;
            case 5: in.position(in.position() + 8); return 0;
            case 9: in.position(in.position() + 12); return 0;
            case 6: { int n = in.get() & 0xff; in.position(in.position() + n * 8); return 0; }
            case 8: { int n = in.get() & 0xff; in.position(in.position() + n * 7); return 0; }
            default: throw new IOException("Unknown DvMt property kind " + kind);
        }
    }

    private static long varint(ByteBuffer in) throws IOException {
        long value = 0;
        for (int shift = 0; shift < 70; shift += 7) {
            int b = in.get() & 0xff;
            value |= (long) (b & 127) << shift;
            if (b < 128) return value;
        }
        throw new IOException("Unterminated varint");
    }

    String diag() {
        return "src=" + (available() ? "ok" : "none") + " net=" + netFetches.get() + " disk=" + diskHits.get()
                + " built=" + built.get() + " fail=" + failures.get() + " buildMsMax=" + buildMsMax.get()
                + (lastError.isEmpty() ? "" : " lastErr=" + lastError);
    }

    static native long[] modelMaterials(byte[] dvas, long mapKey) throws IOException;
    static native byte[] buildMesh(byte[] dvas, long mapKey, int lod, long[] materialIds, int[] argb, float[] rects) throws IOException;
}
