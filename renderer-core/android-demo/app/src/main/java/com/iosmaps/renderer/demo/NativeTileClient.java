package com.iosmaps.renderer.demo;

import android.content.res.AssetManager;
import com.google.protobuf.CodedInputStream;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.security.GeneralSecurityException;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Base64;
import java.util.List;
import java.util.TreeSet;
import javax.crypto.Mac;
import javax.crypto.spec.SecretKeySpec;

/**
 * Purpose: fetch native geod manifests and authenticated native VMP4 tiles.
 * Invocation: TileStore's base workers and separate parent-name worker; no box tile relay.
 * Contract: credentials stay in an immutable manifest snapshot, never logs/assets.
 * Manifest selects native style1/size2/scale0/requestStyle1 and advertised zooms.
 * A 401/403 permits one generation-aware, cooldown-limited refresh, without claiming
 * its cause is expiration. Close cancels all calls. 30s call/I/O deadlines and
 * 32MiB response ceiling bound each request. Failed optional names never block base caching.
 * Verification: matching request fetched adjacent z12/1206/1539 HTTP200; JNI and
 * Android transport have not been executed. Curve tiles fail until LOD is ported.
 * Roads (Claude 2026-11-30): the style-1 tileset carries almost no streets; streets are the
 * style-20 VECTOR_ROADS tileset (manifest, same token, its own version + HMAC). fetch() decodes
 * both tiles of a key and keeps style-1 polygons/water/place names with the style-20 roads, each road matched
 * to its Apple style by IosRoadStyles. Box-side: python fetch_tile.py got s20 z15/9647/12320 HTTP200
 * (320 roads); this Java path is compile-only.
 * Server pause (Claude 2026-12-04, user: "1,000 refusals in 2 minutes? It needs to not go so hard"): phone log
 * 06:18-06:20 UTC showed 1,071 tile 403s for 248 keys (up to 134/s) while the same key replayed from the box got 200;
 * per-key retries never slowed the app as a whole. Any refusal (401/403/429/5xx) now pauses that map layer's (style's) tile requests
 * (10 s, doubling with jitter, max 5 min, longer if the server sends Retry-After); when the pause ends exactly one probe
 * request goes out, and only its success resumes normal traffic. A refusal no longer triggers an immediate re-request
 * unless the manifest refresh really produced new credentials. Logged as "tilePause ..." (auto-uploaded DiagLog).
 */
public final class NativeTileClient {
    // Server pause state, one per map layer (style). Claude 2026-12-05: the phone log showed Apple's edge refusing
    // only style 1 (empty 403 from Fastly) while style 58 kept loading with the same login; one app-wide pause then
    // blocked every layer and left half the map blank. Each style now pauses alone; shared by all clients.
    private static final Object PAUSE_LOCK = new Object();
    static final long PAUSE_FIRST_MS = 10_000, PAUSE_MAX_MS = 300_000, PAUSE_PROBE_WAIT_MS = 2_000;
    private static final class PauseState { long pauseUntil; int strikes, skipped; boolean probeInFlight; }
    private static final java.util.HashMap<String, PauseState> PAUSES = new java.util.HashMap<>();
    /** Decoded ground rasters of ancestor style-58 tiles (z/x/y), shared by their children; ~3 KB each, 64 kept. */
    private static final java.util.LinkedHashMap<String, GroundRaster> ANCESTOR_GROUND =
            new java.util.LinkedHashMap<String, GroundRaster>(16, 0.75f, true) {
                @Override protected boolean removeEldestEntry(java.util.Map.Entry<String, GroundRaster> eldest) { return size() > 64; }
            };
    private static PauseState pauseFor(String style) {
        return PAUSES.computeIfAbsent(style == null ? "" : style, k -> new PauseState());
    }

    /** Paused: tile requests are refused locally (no network) until pauseUntil; then one probe at a time. */
    static final class ServerPause extends HttpFailure {
        ServerPause(long waitMs) {
            super("Apple tile server refused requests; paused, retry in " + (waitMs + 999) / 1000 + " s", 0, waitMs);
        }
    }

    // Returns true when this request is the single probe sent after a pause; throws ServerPause while paused.
    private static boolean admitThroughPause(String style) throws ServerPause {
        synchronized (PAUSE_LOCK) {
            PauseState p = pauseFor(style);
            if (p.strikes == 0) return false;
            long now = TileRetryPolicy.now();
            if (now < p.pauseUntil) { p.skipped++; throw new ServerPause(p.pauseUntil - now); }
            if (p.probeInFlight) { p.skipped++; throw new ServerPause(PAUSE_PROBE_WAIT_MS); }
            p.probeInFlight = true;
            DiagLog.log("tilePause probe " + style + " strikes=" + p.strikes + " skipped=" + p.skipped);
            return true;
        }
    }

    // One strike per pause: requests already in flight when a pause began do not lengthen it.
    private static void serverAnswered(String style, int status, boolean probe, String retryAfter) {
        boolean refused = status == 401 || status == 403 || status == 429 || status >= 500;
        synchronized (PAUSE_LOCK) {
            PauseState p = pauseFor(style);
            if (probe) p.probeInFlight = false;
            if (!refused) {
                if (probe) {
                    DiagLog.log("tilePause resumed " + style + " status=" + status + " strikes=" + p.strikes + " skipped=" + p.skipped);
                    p.strikes = 0; p.pauseUntil = 0;
                }
                return;
            }
            if (!probe && p.strikes > 0) return;
            p.strikes = Math.min(10, p.strikes + 1);
            long delay = Math.min(PAUSE_MAX_MS, PAUSE_FIRST_MS << Math.min(5, p.strikes - 1));
            delay = (long) (delay * (0.8 + 0.4 * java.util.concurrent.ThreadLocalRandom.current().nextDouble()));
            delay = Math.max(delay, new HttpFailure(status, retryAfter).retryAfterMillis);
            p.pauseUntil = TileRetryPolicy.now() + delay;
            DiagLog.log("tilePause start " + style + " status=" + status + " strikes=" + p.strikes + " pauseMs=" + delay
                    + " probe=" + probe + " skipped=" + p.skipped);
        }
    }

    private static void releaseProbe(String style) { synchronized (PAUSE_LOCK) { pauseFor(style).probeInFlight = false; } }
    private static final String MANIFEST = "https://gspe35-ssl.ls.apple.com/geo_manifest/dynamic/config?application=geod&application_version=1&country_code=US&hardware=iPhone17,1&os=ios&os_build=24B156&os_version=27.2.1";
    private static final int MAX_RESPONSE = 32 * 1024 * 1024;
    // Parallel loading (Claude 2026-12-01): TileStore now runs several fetch() calls at once, so every
    // in-flight connection is tracked (close() disconnects all) and credentials are volatile, replaced
    // under one lock by refresh(); a 401/403 refreshes at most once per credential generation.
    // Purpose: reuse the existing OkHttp dependency for pooled HTTP/2 and per-interest cancellation.
    // Invocation: request on base/name workers; cancelObsolete on viewport changes, close on teardown.
    // Contract: no URL-only HTTP cache: tile identity is in Maps-* headers, not the URL. Existing
    // version/style/XYZ disk cache remains authoritative. Cancellation never becomes a retry failure.
    // Verification: source and host checks; phone transport execution pending.
    private static final okhttp3.OkHttpClient HTTP = new okhttp3.OkHttpClient.Builder()
            .connectTimeout(30, java.util.concurrent.TimeUnit.SECONDS)
            .readTimeout(30, java.util.concurrent.TimeUnit.SECONDS)
            .callTimeout(30, java.util.concurrent.TimeUnit.SECONDS).build();
    private final java.util.concurrent.ConcurrentHashMap<okhttp3.Call, RequestInterest> active =
            new java.util.concurrent.ConcurrentHashMap<>();
    private final ThreadLocal<java.util.function.BooleanSupplier> interest = new ThreadLocal<>();
    private static final class RequestInterest {
        final java.util.function.BooleanSupplier wanted;
        volatile boolean abandoned;
        RequestInterest(java.util.function.BooleanSupplier wanted) { this.wanted = wanted; }
    }
    private volatile boolean closed;
    // Purpose: separate fine paint demand from unchanged base/ground source selection.
    // Invocation: NativeMapView viewport -> TileStore -> this immutable snapshot.
    // Contract: at most 64 visible-nearest z15/16/17 tiles globally, overzoom17;
    // raw response disk cache and existing request-interest cancellation are reused.
    // A changed per-parent signature cancels obsolete workers and refreshes that tile.
    // Verification: host window tests, z17 decode and cache separation checks.
    private volatile java.util.Map<TileKey, java.util.List<TileKey>> paintWindow = java.util.Collections.emptyMap();
    void setPaintWindow(double zoom, double cx, double cy, double left, double top, double right, double bottom) {
        int z = Math.max(14, Math.min(17, (int) Math.floor(zoom)));
        java.util.Map<TileKey, java.util.List<TileKey>> next = new java.util.HashMap<>();
        if (z >= 15) {
            double span = Math.scalb(1.0, 12-z);
            int n = 1 << z, mx = (int) Math.floor(cx/span), my = (int) Math.floor(cy/span);
            java.util.List<TileKey> picked = new java.util.ArrayList<>();
            for (int y = Math.max(0, Math.max(my-8, (int) Math.floor(top/span)));
                 y <= Math.min(n-1, Math.min(my+8, (int) Math.floor(bottom/span))); y++)
                for (int x = Math.max(mx-8, (int) Math.floor(left/span)); x <= Math.min(mx+8, (int) Math.floor(right/span)); x++)
                    picked.add(new TileKey(z, x, y));
            picked.sort(java.util.Comparator.comparingDouble(k -> Math.pow((k.x+.5)*span-cx,2) + Math.pow((k.y+.5)*span-cy,2)));
            for (int i=0; i<Math.min(64,picked.size());i++) {
                TileKey raw=picked.get(i), child=new TileKey(z,Math.floorMod(raw.x,n),raw.y);
                TileKey parent=new TileKey(14,child.x>>(z-14),child.y>>(z-14));
                next.computeIfAbsent(parent,k -> new java.util.ArrayList<>()).add(child);
            }
            for (java.util.List<TileKey> list:next.values()) {
                list.sort(java.util.Comparator.comparingInt((TileKey k)->k.y).thenComparingInt(k->k.x));
            }
        }
        paintWindow = java.util.Collections.unmodifiableMap(next);
    }
    String paintSignature(TileKey key) {
        java.util.List<TileKey> keys=paintWindow.get(key);
        if (keys==null) return "";
        StringBuilder s=new StringBuilder();
        for (TileKey k:keys) s.append(k.z).append('/').append(k.x).append('/').append(k.y).append(';');
        return s.toString();
    }
    private volatile int[] levels = {12};
    private volatile Manifest manifest;
    private volatile int generation;
    private long nextAuthRefresh;
    private final java.util.concurrent.atomic.AtomicInteger diagnosticRequests = new java.util.concurrent.atomic.AtomicInteger();
    // Purpose: bound refusal detail across all clients in this process, without changing request admission.
    // Invocation: request workers after a non-200 response. Contract: first 20 get detail, then count only.
    // Verification: source review and javac parse; actual server capture requires a later app run.
    private static final java.util.concurrent.atomic.AtomicLong diagnosticFailures = new java.util.concurrent.atomic.AtomicLong();
    private final java.util.concurrent.atomic.AtomicInteger diagnosticSuccesses = new java.util.concurrent.atomic.AtomicInteger();
    private final AssetManager assets;
    /** Raw-response disk cache (Claude 2026-12-01): one file per style/version/z/x/y, so revisiting an area
     *  or reopening the app skips the network. The tileset version is in the name, so a new Apple version
     *  never reads old bytes. Trimmed oldest-first to DISK_BUDGET. Null = no disk cache. */
    private volatile java.io.File disk;
    private static final long DISK_BUDGET = 256L * 1024 * 1024;
    /** Decoded, GPU-ready tiles (permanent cache, Claude 2026-12-01): reopening skips download AND decode. */
    private static final long DECODED_BUDGET = 512L * 1024 * 1024;
    private volatile java.io.File decodedDir;
    private final java.util.concurrent.atomic.AtomicInteger decodedWrites = new java.util.concurrent.atomic.AtomicInteger();
    private final java.util.concurrent.atomic.AtomicInteger diskWrites = new java.util.concurrent.atomic.AtomicInteger();
    private final java.util.concurrent.atomic.AtomicLongArray decodedDiagnosticCounts = new java.util.concurrent.atomic.AtomicLongArray(7);
    private final java.util.concurrent.atomic.AtomicLong decodedDiagnosticWindow = new java.util.concurrent.atomic.AtomicLong();
    private final java.util.concurrent.atomic.AtomicLong decodedDiagnosticMax = new java.util.concurrent.atomic.AtomicLong();
    /** Versioned, coalesced parent-place decodes; workers share names without retaining parent geometry. */
    private final java.util.concurrent.ConcurrentHashMap<String,
            java.util.concurrent.FutureTask<NativeMapGeometry.PlaceLabel[]>> placeSources = new java.util.concurrent.ConcurrentHashMap<>();
    private final java.util.concurrent.ConcurrentHashMap<String, TileRetryPolicy> placeFailures = new java.util.concurrent.ConcurrentHashMap<>();
    private static native byte[] decode(byte[] tile, int zoom) throws IOException;
    /** One decode returns unchanged MAP mesh and the 32-byte absolute-Z terrain stream
     * (native material ID, AO base and normal included), in that order. The worker
     * joins these opaque streams; material fetching stays in TreeAssets. */
    private static native byte[][] decodeBuildings(byte[][] tiles, double[] placement) throws IOException;
    private static native byte[] bridgeMesh(byte[] tile, float halfWidth, float deckMetres, int rgb) throws IOException;
    /** iOS 3D trees of one finer style-58 tile: NXYP/9 tree trailer only (tile_wire.hpp tile_trees). */
    private static native byte[] decodeTrees(byte[] tile) throws IOException;
    /** Finer-tile tree fetches run in parallel so 4-16 child requests do not serialise a map tile's load. */
    private static final java.util.concurrent.ExecutorService TREE_CHILDREN = java.util.concurrent.Executors.newFixedThreadPool(4, r -> {
        Thread thread = new Thread(() -> { android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_BACKGROUND); r.run(); }, "tree-children"); thread.setDaemon(true); return thread;   // background priority (perf playbook)
    });
    /** Map-tile level that carries 3D buildings: the deepest style-1 level (14). Its four z15 building children are
     *  merged (z14 building tiles are Apple's simplified LOD: 4020 vs 5532 buildings, 20925 vs 37814 vertices on
     *  midtown 4824/6158). Shallower map tiles get none (our choice: Apple's close-zoom feature, keeps z12 light). */
    static final int BUILDING_MAP_LEVEL = 14;

    NativeTileClient(AssetManager assets) {
        this.assets = assets;
        // Start the map style load now, not when the first tile worker needs it (phone log 2026-12-04: the first six
        // visible tiles from the disk cache all finished together at 1.1-1.25 s, while later ones took ~0.1 s; the
        // tile workers wait on this same synchronized load). Logs how long it takes.
        Thread preload = new Thread(() -> {
            long started = System.nanoTime();
            try { IosRoadStyles.load(assets); IosBuildingAppearance.load(assets);
                DiagLog.log(String.format(java.util.Locale.US, "styles loaded ms=%.0f", (System.nanoTime() - started) / 1e6));
            } catch (IOException | RuntimeException failed) { DiagLog.log("styles preload failed " + failed); }
        }, "style-preload");
        preload.setDaemon(true);
        preload.start();
    }
    void setDiskCache(java.io.File dir) {
        if (dir == null || !(dir.isDirectory() || dir.mkdirs())) return;
        disk = dir;
        java.io.File decoded = new java.io.File(dir, "decoded");
        if (decoded.isDirectory() || decoded.mkdirs()) decodedDir = decoded;
        java.io.File footprints = new java.io.File(dir, "footprints");
        if (footprints.isDirectory() || footprints.mkdirs()) FootprintDiskCache.dir = footprints;
        java.io.File trees = new java.io.File(dir, "trees");   // iOS tree DVas/DvMt assets (TreeAssets, 2026-12-04)
        if (trees.isDirectory() || trees.mkdirs()) TreeAssets.INSTANCE.setDir(trees);
        // Last manifest zoom levels, so a reopened app asks for the right level before the manifest arrives.
        try {
            String text = new String(java.nio.file.Files.readAllBytes(new java.io.File(dir, "levels.txt").toPath()),
                    StandardCharsets.UTF_8).trim();
            if (!text.isEmpty()) levels = java.util.Arrays.stream(text.split(",")).mapToInt(Integer::parseInt).toArray();
        } catch (IOException | RuntimeException ignored) { }
    }

    /** Versions of the three tilesets once the manifest is known; null before. Part of every decoded-cache entry. */
    /** True when this tile's decoded-cache entry is a full (3D-capable) copy for the current tileset versions.
     *  Reads only the version line. Tile worker only (file IO). Used by TileStore's idle 3D warm-up. */
    boolean hasFullDecoded(TileKey key) {
        java.io.File file = decodedFile(key);
        if (file == null || !file.isFile()) return false;
        try (java.io.DataInputStream in = new java.io.DataInputStream(new java.io.FileInputStream(file))) {
            String stored = in.readUTF(), current = versionKey();
            if (stored.endsWith(LOW_DETAIL)) {
                if (wantsDetail(key)) return false;
                stored = stored.substring(0, stored.length() - LOW_DETAIL.length());
            }
            return !stored.endsWith(FLAT_ONLY) && (current == null || current.equals(stored));
        } catch (IOException bad) { return false; }
    }
    /** Suffix on a decoded-cache entry's version line: written from a Map-mode (keep3d=false) fetch. */
    private static final String FLAT_ONLY = "|flat";
    // Zoomed-out tiles skip street-level 3D detail (Claude 2026-12-08, user: "far less shape from the ground when you're
    // looking at it from high up"). Sources: iOS VectorKit gives every data type a visibleZoomRange/downloadZoomRange
    // (md::SingleGEOResourceDataRequester, TiledGEOResourceFetcher; DaVinci ground raster capped at z11) and fetches
    // nothing outside it; MapLibre skips layers with nothing visible at the zoom; tippecanoe drops sub-pixel features.
    // Our coarse levels (z10/z12) are drawn only while zoomed out, where kerbs, sidewalk shapes and single trees are
    // sub-pixel, so a 3D tile below TESTAPP_DETAIL_MIN_TILE_Z (14) skips its detailed street surfaces and below
    // TESTAPP_TREE_MIN_TILE_Z (14) its finer tree tiles. Phone log 11:01: such z12 tiles spent 135-158 ms on detailed
    // surfaces and 133-551 ms waiting for z14 tree tiles. Marked "|lowdetail" in the decoded cache so a later threshold
    // change re-fetches instead of reusing a tile built without detail. Trace: " lowDetail" on the tile line.
    private static final String LOW_DETAIL = "|lowdetail";
    static int detailMinTileZ() { return (int) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_DETAIL_MIN_TILE_Z", 14d); }
    static int treeMinTileZ() { return (int) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TREE_MIN_TILE_Z", 14d); }
    static boolean wantsDetail(TileKey key) { return key.z >= detailMinTileZ() || key.z >= treeMinTileZ(); }
    String versionKey() {
        Manifest current = manifest;
        return current == null ? null : current.identity;
    }
    private java.io.File decodedFile(TileKey key) {
        java.io.File dir = decodedDir;
        return dir == null ? null : new java.io.File(dir, key.z + "_" + key.x + "_" + key.y + ".nmg");
    }
    /** A cached decoded tile, or null. Before the manifest is known any cached copy is used (offline reopen);
     *  once known, only a copy made from the same tileset versions. */
    /** keep3d=false (Claude 2026-12-07 OOM fix): flat-map modes skip the 3D-only sections instead of loading them. */
    NativeMapGeometry readDecoded(TileKey key, boolean keep3d) {
        if (!paintSignature(key).isEmpty()) return null; // fine demand is viewport-specific; raw cache still reused
        long diagnosticStarted = System.nanoTime();
        java.io.File file = decodedFile(key);
        if (file == null || !file.isFile()) { decodedDiagnostic(0, diagnosticStarted); return null; }
        // Roads-missing-on-reopen fix (Claude 2026-12-01; user: "every time I open it the roads don't show for a min").
        // Build-12 log: all startup tiles came from this cache and gl direct/f stayed 0 for ~10 s, because the renderer
        // draws roads only once IosRoadStyles.loaded() != null and load() was reached only from fetch() (network path).
        // Purpose: require matching native road, conditional and label style assets before publishing cached geometry.
        // Invocation: readDecoded on a tile worker, before NMG5 restores variants, road names and zoom bounds.
        // Contract: an asset failure falls through to fetch, whose error reaches the visible status owner.
        // Verification: source call path and host cache probe; Android offline reopen remains UNVERIFIED.
        IosRoadStyles styles;
        try { styles = IosRoadStyles.load(assets); IosBuildingAppearance.load(assets); }
        catch (IOException styleError) {
            decodedDiagnostic(1, diagnosticStarted);
            DiagLog.log("map styles load failed " + styleError);
            return null;  // fetch reports the same missing/mismatched asset to the visible status owner
        }
        try (java.io.DataInputStream in = new java.io.DataInputStream(new java.io.BufferedInputStream(
                new java.io.FileInputStream(file), 1 << 16))) {
            String stored = in.readUTF();
            // Flat-only entry (Map-mode load fix 2026-12-07): usable for flat modes; in 3D it counts as absent so the
            // tile is fetched in full (its 3D surfaces and finer trees were never built).
            boolean lowDetail = stored.endsWith(LOW_DETAIL);
            if (lowDetail) stored = stored.substring(0, stored.length() - LOW_DETAIL.length());
            if (lowDetail && keep3d && wantsDetail(key)) { decodedDiagnostic(0, diagnosticStarted); return null; }
            boolean flatOnly = stored.endsWith(FLAT_ONLY);
            if (flatOnly) stored = stored.substring(0, stored.length() - FLAT_ONLY.length());
            if (flatOnly && keep3d) { decodedDiagnostic(0, diagnosticStarted); return null; }
            String current = versionKey();
            if (current != null && !current.equals(stored)) { decodedDiagnostic(2, diagnosticStarted); return null; }
            NativeMapGeometry g = NativeMapGeometry.readCache(in, styles, keep3d);
            // Purpose: cache reopen restores geometry, not process-local material state.
            // Invocation: decoded-cache worker. Contract: unique material fetches use
            // the existing disk cache; GL never repairs a missing texture synchronously.
            // Verification: cold material-cache host reopen and paint visibility tests.
            java.util.Set<Long> paintMaterials = new java.util.HashSet<>();
            for (NativeMapGeometry.LaneGroup lane : g.lanes) if (lane.materialId != 0) paintMaterials.add(lane.materialId);
            for (GroundPaint glyph : g.paint) paintMaterials.add(glyph.material);
            for (long id : paintMaterials) TreeAssets.INSTANCE.paintMaterial(id);
            g.sourceVersion = stored;
            g.detailSkipped = lowDetail;
            file.setLastModified(System.currentTimeMillis());
            decodedDiagnostic(3, diagnosticStarted);
            return g;
        } catch (IOException | RuntimeException bad) {
            // readCache uses this exact message for a magic OR format mismatch; do not call it format-only.
            int reason = "Old decoded-tile cache".equals(bad.getMessage()) ? 4 : 5;
            decodedDiagnostic(reason, diagnosticStarted);
            if (!file.delete()) decodedDiagnosticCounts.incrementAndGet(6);
            return null;
        }
    }
    /** Purpose: distinguish cold/revision/header failures from successful decoded-cache rereads.
     * Invocation: existing base workers after readDecoded outcomes. Contract: cumulative atomic counters,
     * at most one short automatic upload line per second, no paths/credentials/error bodies or new I/O;
     * headerRejected includes bad magic as well as old format. Verification: source-only, phone untested. */
    private void decodedDiagnostic(int reason, long started) {
        decodedDiagnosticCounts.incrementAndGet(reason);
        long now = System.nanoTime(), elapsed = now - started;
        decodedDiagnosticMax.accumulateAndGet(elapsed, Math::max);
        long before = decodedDiagnosticWindow.get();
        if (now - before < 1_000_000_000L || !decodedDiagnosticWindow.compareAndSet(before, now)) return;
        DiagLog.log("decodedDiag v=1 absent=" + decodedDiagnosticCounts.get(0)
                + " styleFailed=" + decodedDiagnosticCounts.get(1) + " revision=" + decodedDiagnosticCounts.get(2)
                + " hit=" + decodedDiagnosticCounts.get(3) + " headerRejected=" + decodedDiagnosticCounts.get(4)
                + " otherReadFailure=" + decodedDiagnosticCounts.get(5) + " deleteFailed=" + decodedDiagnosticCounts.get(6)
                + " readWallMaxUs=" + decodedDiagnosticMax.get() / 1000);
    }
    /** Purpose: persist usable base geometry independently of optional name availability.
     * Invocation: base worker after UI hand-off; name workers never rewrite the base cache.
     * Contract: original source versions, atomic rename, bounded existing NMG7 cache; a superseded
     * worker cannot overwrite the current dataset's cache. Names are re-enriched on cache reopen.
     * Verification: real-tile NMG7 base immutability and enrichment roundtrip; phone reopen pending. */
    void writeDecoded(TileKey key, NativeMapGeometry g) {
        java.io.File file = decodedFile(key);
        // Base geometry is complete independently of names. Never stamp old bytes with a new manifest.
        String current = g.sourceVersion;
        if (file == null || current == null || !current.equals(versionKey()) || !g.diskCacheable || !g.paintDemand.isEmpty()) return;
        java.io.File temp = new java.io.File(file.getPath() + "." + Thread.currentThread().getId() + ".tmp");
        try (java.io.DataOutputStream out = new java.io.DataOutputStream(new java.io.BufferedOutputStream(
                new java.io.FileOutputStream(temp), 1 << 16))) {
            out.writeUTF(g.has3d ? (g.detailSkipped ? current + LOW_DETAIL : current) : current + FLAT_ONLY); g.writeCache(out);
        } catch (IOException | RuntimeException failed) { temp.delete(); return; }
        if (!current.equals(versionKey()) || !temp.renameTo(file)) { temp.delete(); return; }
        if (decodedWrites.incrementAndGet() % 32 == 0) trimDisk(file.getParentFile(), ".nmg", DECODED_BUDGET);
    }

    /** Purpose: retain a selected tileset and its exact manifest-record fingerprint for refusal diagnostics.
     * Invocation: refresh selects records, request workers read them. Contract: diagnosticIdentity contains
     * no credentials and never participates in selection/cache keys. Verification: source/parse checks. */
    private static final class Tileset {
        final String base, version, authorization; final TreeSet<Integer> zooms; final int style;
        final String diagnosticIdentity;
        Tileset(int style, String base, String version, String authorization, TreeSet<Integer> zooms, String diagnosticIdentity) {
            this.style = style; this.base = base; this.version = version; this.authorization = authorization; this.zooms = zooms;
            this.diagnosticIdentity = diagnosticIdentity;
        }
    }

    /** Purpose: atomically publish one fully validated manifest, avoiding mixed endpoint/version/auth reads.
     * Invocation: refresh constructs locally, then performs one volatile publication; workers snapshot it.
     * Contract: identity covers all four data versions; credential-only renewal keeps data caches usable.
     * diagnosticFetchedAt records HTTP completion for age logging only, independently of loadedAt.
     * Verification: source ownership checks; live phone manifest renewal remains pending. */
    private static final class Manifest {
        final Tileset base, roads, surface, buildings;
        Tileset elevated;   // style 66: roads with tag-20 heights (raised bridges/ramps in 3D), null if absent
        final java.util.Map<Integer, Tileset> satellite = new java.util.HashMap<>();
        final int[] levels;
        final String identity;
        // Diagnostic identity belongs to this exact immutable credential snapshot, not the latest global one.
        final String diagnosticIdentity;
        private final String diagnosticToken; // redaction only; never included in diagnosticIdentity or logs
        final long loadedAt = TileRetryPolicy.now();
        final long diagnosticFetchedAt;
        Manifest(Tileset base, Tileset roads, Tileset surface, Tileset buildings, String diagnosticIdentity, String diagnosticToken,
                long diagnosticFetchedAt) {
            this.diagnosticIdentity = diagnosticIdentity;
            this.diagnosticToken = diagnosticToken;
            this.diagnosticFetchedAt = diagnosticFetchedAt;
            this.base = base; this.roads = roads; this.surface = surface; this.buildings = buildings;
            levels = base.zooms.stream().mapToInt(Integer::intValue).toArray();
            identity = base.version + "_" + (roads == null ? "-" : roads.version) + "_"
                    + (surface == null ? "-" : surface.version) + "_" + (buildings == null ? "-" : buildings.version);
        }
    }

    public int levelFor(int desired) {
        Manifest current = manifest;
        int[] available = current == null ? levels : current.levels;
        int level = available[0];
        for (int candidate : available) if (candidate <= desired) level = candidate;
        return level;
    }
    public String revision() { return versionKey(); }
    /** Purpose: publish style-7 metadata from the same atomic geo manifest as vectors.
     * Invocation: satellite worker; never UI/GL. Contract: advertised scale/version only,
     * refreshed after 20 minutes; credentials remain private. iOS evidence: task requirement 2.
     * Verification: source review; network/runtime not executed. */
    SatelliteSpec satelliteSpec(int scale) throws IOException {
        Manifest current = manifest;
        if (current == null || TileRetryPolicy.now() - current.loadedAt >= 20 * 60_000L)
            refreshIfStale(generation);
        current = manifest;
        Tileset set = current.satellite.get(scale);
        if (set == null) throw new IOException("Manifest lacks satellite scale " + scale);
        return new SatelliteSpec(current, set, scale);
    }
    /** Purpose: select advertised raster LOD using the vector owner's floor-level rule.
     * Invocation: UI visibility selection. Contract: no IO; initial range is supplied iOS 1–22.
     * Verification: source-only; manifest publication triggers a new visibility pass. */
    int satelliteLevelFor(int desired, int scale) {
        Manifest current = manifest;
        Tileset set = current == null ? null : current.satellite.get(scale);
        if (set == null) return Math.max(1, Math.min(22, desired));
        Integer floor = set.zooms.floor(desired);
        return floor == null ? set.zooms.first() : floor;
    }
    /** Purpose: freeze endpoint/version/token together for one raster fetch and disk identity.
     * Invocation: satelliteSpec. Contract: opaque manifest reference; never serialize credentials. */
    static final class SatelliteSpec {
        private final Manifest manifest;
        private final Tileset set;
        final int scale;
        final String version;
        SatelliteSpec(Manifest manifest, Tileset set, int scale) {
            this.manifest = manifest; this.set = set; this.scale = scale; version = set.version;
        }
    }
    private final java.security.SecureRandom satelliteRandom = new java.security.SecureRandom();
    /** Purpose: fetch signed JPEGs with the existing bounded, cancellable HTTP and server pause.
     * Invocation: satellite worker. Contract: query parameters, no vector Maps-* headers;
     * exactly four bytes is interpreted by the raster owner, never by HTTP status.
     * Verification: signature/request source review; device requests untested. */
    byte[] fetchSatellite(SatelliteSpec spec, TileKey key, java.util.function.BooleanSupplier wanted) throws IOException {
        String base = spec.set.base;
        String url = base + (base.contains("?") ? "&" : "?") + "style=7&size=2&scale=" + spec.scale
                + "&v=" + spec.version + "&z=" + key.z + "&x=" + key.x + "&y=" + key.y;
        interest.set(wanted);
        try {
            String signed = com.iosmaps.rea.flyover.AppleFlyoverSource.Cdn.sign(url, spec.manifest.diagnosticToken, satelliteRandom);
            return request(signed, key, "style=7", spec.version, spec.manifest.diagnosticToken, spec.manifest, true);
        } catch (AuthenticationExpired rejected) {
            // Share the existing refresh cooldown; retry remains scheduled by TileRetryPolicy,
            // never an immediate second satellite request during the app-wide server pause.
            if (manifest == spec.manifest) refreshIfStale(generation);
            throw rejected;
        } finally { interest.remove(); }
    }
    public void close() {
        closed = true;
        for (okhttp3.Call call : active.keySet()) call.cancel();
        placeSources.clear();
        placeFailures.clear();
    }

    void cancelObsolete() {
        for (java.util.Map.Entry<okhttp3.Call, RequestInterest> entry : active.entrySet()) {
            if (!entry.getValue().wanted.getAsBoolean()) {
                entry.getValue().abandoned = true;
                entry.getKey().cancel();
            }
        }
    }

    /** Thrown when the camera moved away before decoding; the raw bytes are already in the disk cache. */
    static final class TileSkipped extends IOException { TileSkipped() { super("no longer wanted"); } }

    // stillWanted (Claude 2026-12-01 perf): decoding costs ~10x the download on the phone (trace: decode avg 223 ms,
    // network ~50 ms per tileset), so a tile the camera has left is not decoded; a later visit reads it from disk.
    public NativeMapGeometry fetch(TileKey key, java.util.function.BooleanSupplier stillWanted) throws IOException {
        return fetch(key, stillWanted, true);
    }
    /** keep3d=false (Claude 2026-12-07, Map-mode tile load): no 3D street surfaces and no finer tree tiles - both are
     *  drawn only in 3D, and they were the slowest parse (DBG/decode section 8) and a 46-367 ms network wait per tile.
     *  The result is flat (has3d=false), disk-cached with a flat marker; 3D mode fetches the tile again in full. */
    public NativeMapGeometry fetch(TileKey key, java.util.function.BooleanSupplier stillWanted, boolean keep3d) throws IOException {
        interest.set(stillWanted);
        try { return fetchGeometry(key, stillWanted, keep3d); }
        finally { interest.remove(); }
    }

    private NativeMapGeometry fetchGeometry(TileKey key, java.util.function.BooleanSupplier stillWanted, boolean keep3d) throws IOException {
        final String paintSignature = paintSignature(key);
        final java.util.List<TileKey> paintKeys = paintWindow.get(key);
        final boolean keepDetail = keep3d && key.z >= detailMinTileZ();   // zoomed-out tiles: no street-level surfaces (see LOW_DETAIL)
        final boolean keepTreeTiles = keep3d && key.z >= treeMinTileZ();
        if (closed) throw new IOException("Tile source closed");
        if (!stillWanted.getAsBoolean()) throw new TileSkipped();
        ensureDecoder();
        // Cold-start fix (phone log 2026-12-04 after "Clear data", build aed7bbe): the manifest refresh started only
        // once the 1.2 s style load finished ("styles loaded ms=1227" and "refresh=start" in the same millisecond), so
        // the first tiles waited for styles, then the manifest (0.4 s), then the download. Styles are needed only to
        // decode, so the manifest and the download now run while the styles load; the wait moved to just before read().
        if (manifest == null) refreshIfStale(generation);
        String sourceIdentity = versionKey();
        StringBuilder trace = new StringBuilder("tile ").append(key.z).append('/').append(key.x).append('/').append(key.y);
        long decodeNanos = 0;
        long[] split = new long[2];   // DEBUG perf: [0] native decode ns, [1] Java read ns
        java.util.Arrays.fill(NativeMapGeometry.DBG_DECODE.get(), 0);   // DBG/decode
        byte[] response;
        int seen = generation;
        try { response = request(1, key, trace); }
        catch (AuthenticationExpired expired) { if (!refreshIfStale(seen)) throw expired; response = request(1, key, trace); }
        if (!stillWanted.getAsBoolean()) throw new TileSkipped();
        IosRoadStyles styles = IosRoadStyles.load(assets);   // decode needs the styles (usually loaded by now)
        IosBuildingAppearance.load(assets);
        long t = System.nanoTime();
        LaneDash.Context laneCtx = LaneDash.Context.of(key);   // lane dashes: tile zoom + metres per tile unit
        boolean[] lanesIncomplete = {false};
        NativeMapGeometry tile = lanePart(read(response, styles, split, key.z, keep3d, keepDetail, laneCtx), lanesIncomplete);
        decodeNanos += System.nanoTime() - t;
        Tileset roadSet = manifest.roads;
        if (roadSet != null && roadSet.zooms.contains(key.z)) {
            byte[] roadResponse;
            seen = generation;
            try { roadResponse = request(20, key, trace); }
            catch (AuthenticationExpired expired) { if (!refreshIfStale(seen)) throw expired; roadResponse = request(20, key, trace); }
            if (!stillWanted.getAsBoolean()) throw new TileSkipped();
            t = System.nanoTime();
            tile = tile.withRoads(lanePart(read(roadResponse, styles, split, key.z, keep3d, keepDetail, laneCtx), lanesIncomplete));
            decodeNanos += System.nanoTime() - t;
        }
        // Crosswalks: style-58 street-surface tile of the same key (box-side: z17/38592/49264 HTTP200, 14 crosswalk meshes).
        Tileset surfaceSet = manifest.surface;
        boolean treesIncomplete = false;   // a finer tree child failed: keep this tile out of the decoded disk cache
        if (surfaceSet != null && surfaceSet.zooms.contains(key.z)) {
            byte[] surfaceResponse;
            seen = generation;
            try { surfaceResponse = request(58, key, trace); }
            catch (AuthenticationExpired expired) { if (!refreshIfStale(seen)) throw expired; surfaceResponse = request(58, key, trace); }
            if (!stillWanted.getAsBoolean()) throw new TileSkipped();
            t = System.nanoTime();
            tile = tile.withSurface(lanePart(read(surfaceResponse, styles, split, key.z, keep3d, keepDetail, laneCtx), lanesIncomplete));
            decodeNanos += System.nanoTime() - t;
            // Lane markings + crosswalks from z15 (ported from 21c2485, Claude 2026-12-07/08). Apple's z14 style-58 tile has
            // none (Cypress Hills probe: z14 0 lane records, its z15 child 563; phone log ee10015 2026-12-08: the map only
            // loads up to z14, so no lanes showed). A z14 map tile therefore takes ONLY the lanes and crosswalks of its four
            // z15 style-58 children, placed into its units; everything else stays its own. Children are fetched in parallel
            // on the tree-child pool; each child's lanes get their dashes in the child's own metres (LaneDash). A failed
            // child loses only its quarter and keeps the tile out of the decoded disk cache. Skipped for far 3D tiles.
            if (key.z == LANE_PARENT_LEVEL && !(keep3d && !keepDetail)) {
                // Below15 retain the existing four-child behaviour. At15+ fetch only
                // the bounded visible source-level demand, never all64 descendants per base tile.
                java.util.List<TileKey> children = paintKeys;
                if (children == null && paintWindow.isEmpty()) {
                    children = new java.util.ArrayList<>();
                    for (int i=0;i<4;i++) children.add(new TileKey(15,key.x*2+(i&1),key.y*2+(i>>1)));
                }
                if (children == null) children = java.util.Collections.emptyList();
                final IosRoadStyles laneStyles = styles;
                java.util.List<java.util.concurrent.Future<NativeMapGeometry>> laneJobs = new java.util.ArrayList<>();
                for (final TileKey child : children) {
                    if (!surfaceSet.zooms.contains(child.z)) continue;
                    final int laneZ=child.z, factor=1<<(laneZ-key.z);
                    final int col=child.x-key.x*factor, row=child.y-key.y*factor;
                    laneJobs.add(TREE_CHILDREN.submit(() -> {
                        interest.set(stillWanted);
                        try {
                            if (!stillWanted.getAsBoolean()) throw new TileSkipped();
                            StringBuilder childTrace = new StringBuilder();
                            byte[] childResponse;
                            int childSeen = generation;
                            try { childResponse = request(58, child, childTrace); }
                            catch (AuthenticationExpired expired) { if (!refreshIfStale(childSeen)) throw expired; childResponse = request(58, child, childTrace); }
                            return read(childResponse, laneStyles, new long[2], laneZ, keep3d, keepDetail, LaneDash.Context.of(child),
                                    1f/factor, col/(float)factor, (factor-1-row)/(float)factor).onlyPaint();
                        } finally { interest.remove(); }
                    }));
                }
                NativeMapGeometry[] laneParts = new NativeMapGeometry[laneJobs.size()];
                int laneFails = 0;
                String laneErr = null;
                for (int i = 0; i < laneParts.length; i++) {
                    try { laneParts[i] = laneJobs.get(i).get(); }
                    catch (InterruptedException interrupted) {
                        for (java.util.concurrent.Future<?> other : laneJobs) other.cancel(true);
                        Thread.currentThread().interrupt();
                        throw new TileSkipped();
                    } catch (java.util.concurrent.ExecutionException failed) {
                        laneFails++;
                        if (laneErr == null) laneErr = String.valueOf(failed.getCause());
                    }
                }
                if (!stillWanted.getAsBoolean()) throw new TileSkipped();
                tile = tile.withLanes(laneParts);
                lanesIncomplete[0] |= laneFails > 0 || tile.lanesIncomplete;
                int laneStrips = 0;
                for (DetailedSurface d : tile.detailed) if (d.lane) laneStrips++;
                trace.append(" paint source=").append(children.isEmpty()?0:children.get(0).z).append(" requested=").append(children.size())
                        .append(" decals=").append(tile.paint.length).append(" strips3d=").append(laneStrips).append(" flat=").append(tile.lanes.length)
                        .append(" crosswalks=").append(tile.crosswalks.length).append(" laneChildFail=").append(laneFails)
                        .append(" lanePatternMissing=").append(tile.lanesIncomplete);
                if (laneErr != null) trace.append(" laneChildErr=").append(laneErr.length() > 120 ? laneErr.substring(0, 120) : laneErr);
            }
            // Ground raster from an ancestor (Claude 2026-12-07, user: "I want ones like that to be green"). Apple ships the
            // chapter-155 ground raster only at z14/z15 (Queens probe: z16/z17 style-58 tiles colour PINETerrain with one flat
            // direct material 0x..df, so iOS itself turns parks/cemeteries beige when zooming in). Deliberate test-app choice,
            // not iOS behaviour: a tile with 3D ground but no raster borrows the nearest ancestor style-58 tile's raster (up to
            // 3 levels). Parents are decoded once and kept in a small cache shared by their children. A failed parent leaves
            // the flat colour and keeps this tile out of the decoded disk cache so it is retried.
            if (!tile.ground.present() && tile.detailed.length > 0) {
                for (int up = 1; up <= 3; up++) {
                    int pz = key.z - up;
                    if (!surfaceSet.zooms.contains(pz)) break;
                    TileKey parent = new TileKey(pz, key.x >> up, key.y >> up);
                    String id = pz + "/" + parent.x + "/" + parent.y;
                    GroundRaster found;
                    synchronized (ANCESTOR_GROUND) { found = ANCESTOR_GROUND.get(id); }
                    if (found == null) {
                        try {
                            StringBuilder parentTrace = new StringBuilder();
                            byte[] parentResponse;
                            int parentSeen = generation;
                            try { parentResponse = request(58, parent, parentTrace); }
                            catch (AuthenticationExpired expired) { if (!refreshIfStale(parentSeen)) throw expired; parentResponse = request(58, parent, parentTrace); }
                            if (!stillWanted.getAsBoolean()) throw new TileSkipped();
                            found = read(parentResponse, styles, new long[2], pz).ground;
                            synchronized (ANCESTOR_GROUND) { ANCESTOR_GROUND.put(id, found); }
                        } catch (TileSkipped skipped) { throw skipped; }
                        catch (Exception failed) {
                            treesIncomplete = true;
                            trace.append(" groundParentFail=").append(id).append(':').append(failed);
                            DiagLog.log("ground parent failed tile=" + key.z + "/" + key.x + "/" + key.y + " parent=" + id + " " + failed);
                            break;
                        }
                    }
                    if (found.present()) {
                        int span = 1 << up;
                        tile.ground = found.inAncestor(span, key.x - (parent.x << up), key.y - (parent.y << up));
                        trace.append(" groundFrom=").append(id);
                        break;
                    }
                }
            }
            // iOS 3D trees from finer style-58 tiles (Claude 2026-12-04; phone: "not a lot of trees"). The same Central Park
            // area carries 540 trees at z15, 1250 in its 4 z16 children, 1394 in its 16 z17 children (host count,
            // claude-review/rea-trees/TREES_JOURNAL.md). Trees are taken TESTAPP_TREE_ZOOM_DELTA levels finer (default 2,
            // 0 = this tile's own), capped at the finest style-58 level, and placed into this tile's units. A failed child
            // loses only its own trees and keeps the tile out of the decoded disk cache (retried next time).
            int treeDelta = (int) Math.round(com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TREE_ZOOM_DELTA", 2d));
            int treeZ = Math.min(surfaceSet.zooms.last(), key.z + Math.max(0, Math.min(3, treeDelta)));
            if (keepTreeTiles && treeZ > key.z && surfaceSet.zooms.contains(treeZ)) {   // finer trees: 3D, street-level tiles only
                long dbgTreeStart = System.nanoTime();   // DBG/decode
                final int scale = 1 << (treeZ - key.z);
                java.util.List<java.util.concurrent.Future<NativeMapGeometry.TreeInstances>> jobs = new java.util.ArrayList<>();
                for (int row = 0; row < scale; row++) for (int col = 0; col < scale; col++) {
                    final int c = col, r = row;
                    final TileKey child = new TileKey(treeZ, key.x * scale + col, key.y * scale + row);
                    jobs.add(TREE_CHILDREN.submit(() -> {
                        interest.set(stillWanted);
                        try {
                            StringBuilder childTrace = new StringBuilder();
                            byte[] childResponse;
                            int childSeen = generation;
                            try { childResponse = request(58, child, childTrace); }
                            catch (AuthenticationExpired expired) { if (!refreshIfStale(childSeen)) throw expired; childResponse = request(58, child, childTrace); }
                            return NativeMapGeometry.TreeInstances.readTerrainWire(new java.io.DataInputStream(
                                    new java.io.ByteArrayInputStream(decodeTrees(childResponse)))).placedIn(c, r, scale);
                        } finally { interest.remove(); }
                    }));
                }
                java.util.List<NativeMapGeometry.TreeInstances> parts = new java.util.ArrayList<>();
                int childFails = 0;
                String firstFail = null;
                for (java.util.concurrent.Future<NativeMapGeometry.TreeInstances> job : jobs) {
                    try { parts.add(job.get()); }
                    catch (InterruptedException interrupted) {
                        for (java.util.concurrent.Future<?> other : jobs) other.cancel(true);
                        Thread.currentThread().interrupt();
                        throw new TileSkipped();
                    } catch (java.util.concurrent.ExecutionException failed) {
                        childFails++;
                        if (firstFail == null) firstFail = String.valueOf(failed.getCause());
                    }
                }
                if (!stillWanted.getAsBoolean()) throw new TileSkipped();
                tile = tile.withTrees(NativeMapGeometry.TreeInstances.merge(parts));
                treesIncomplete = childFails > 0;
                trace.append(" DBG/decode treeWaitMs=").append((System.nanoTime() - dbgTreeStart) / 1_000_000);   // DBG/decode
                trace.append(" trees=z").append(treeZ).append(':').append(tile.trees.count())
                        .append(" treeChildFail=").append(childFails);
                if (firstFail != null) trace.append(" treeChildErr=").append(firstFail.length() > 120 ? firstFail.substring(0, 120) : firstFail);
            }
        }
        boolean buildingsIncomplete = false;   // local: tile workers fetch in parallel
        Tileset buildingSet = manifest.buildings;
        if (buildingSet != null && key.z == BUILDING_MAP_LEVEL && buildingSet.zooms.contains(key.z + 1)) {
            long dbgBuildStart = System.nanoTime();   // DBG/decode
            byte[][] parts = new byte[4][];
            double[] placement = new double[12];
            int got = 0;
            for (int i = 0; i < 4; i++) {
                int col = i & 1, row = i >> 1;
                TileKey child = new TileKey(key.z + 1, key.x * 2 + col, key.y * 2 + row);
                placement[3 * i] = 0.5; placement[3 * i + 1] = col * 0.5; placement[3 * i + 2] = (1 - row) * 0.5;
                try {
                    seen = generation;
                    try { parts[i] = request(73, child, trace); }
                    catch (AuthenticationExpired expired) { if (!refreshIfStale(seen)) throw expired; parts[i] = request(73, child, trace); }
                    got++;
                } catch (IOException missing) {
                    // one child failing must not lose the map tile; the trace records it (auto-uploaded DiagLog)
                    trace.append(" s73child").append(i).append("=fail:").append(missing.getMessage());
                    buildingsIncomplete = true;
                }
            }
            if (!stillWanted.getAsBoolean()) throw new TileSkipped();
            if (got > 0) {
                t = System.nanoTime();
                // Each z15 child decodes on its own (2026-12-04, user: "no buildings in Brooklyn"): one undecodable child
                // used to drop all four children's buildings, and that building-less tile was then kept in the decoded
                // disk cache for good. Failed children now only lose their own quarter, and the tile is not disk-cached.
                java.io.ByteArrayOutputStream joined = new java.io.ByteArrayOutputStream();
                java.io.ByteArrayOutputStream joinedTerrain = new java.io.ByteArrayOutputStream();
                // iOS 3D landmarks (Claude 2026-12-04, user: "CN Tower missing", Statue of Liberty): each s73 child's tag-147
                // single renderables (DVas models, inline transforms) are drawn like trees (decodeTrees reads ch147 too).
                java.util.List<NativeMapGeometry.TreeInstances> landmarkParts = new java.util.ArrayList<>();
                landmarkParts.add(tile.trees);
                int landmarks = 0;
                for (int i = 0; i < 4; i++) {
                    if (parts[i] == null) continue;
                    try {
                        NativeMapGeometry.TreeInstances lm = NativeMapGeometry.TreeInstances.readTerrainWire(new java.io.DataInputStream(
                                new java.io.ByteArrayInputStream(decodeTrees(parts[i])))).placedIn(i & 1, i >> 1, 2);
                        if (!lm.error.isEmpty()) trace.append(" s73child").append(i).append("=landmarkErr:").append(lm.error);
                        landmarks += lm.count();
                        if (lm.count() > 0) landmarkParts.add(lm);
                    } catch (IOException bad) {
                        trace.append(" s73child").append(i).append("=landmarkfail:").append(bad.getMessage());
                    }
                }
                if (landmarkParts.size() > 1) tile = tile.withTrees(NativeMapGeometry.TreeInstances.merge(landmarkParts));
                trace.append(" landmarks=").append(landmarks);
                for (int i = 0; i < 4; i++) {
                    if (parts[i] == null) continue;
                    try {
                        byte[][] part = decodeBuildings(new byte[][] { parts[i] }, java.util.Arrays.copyOfRange(placement, 3 * i, 3 * i + 3));
                        if (part != null) {
                            joined.write(part[0], 0, part[0].length);
                            joinedTerrain.write(part[1], 0, part[1].length);
                        }
                    } catch (IOException bad) {
                        buildingsIncomplete = true;
                        trace.append(" s73child").append(i).append("=decodefail:").append(bad.getMessage());
                    }
                }
                // iOS raised bridges/ramps (Claude 2026-12-04, user: Queensboro ramp missing): style-66 road shapes with
                // attribute 14 == 2 (Apple isBridge) raised by their tag-20 heights (tile_wire.cpp bridge_mesh), drawn as
                // building geometry so they share the 3D depth buffer. Experimental fallback, OFF by default:
                // supplied detailed XYZ is now authoritative. Live key TESTAPP_BRIDGES (1 on / 0 off),
                // TESTAPP_BRIDGE_WIDTH_M (9), TESTAPP_BRIDGE_DECK_M (1.5), TESTAPP_BRIDGE_RGB (0xd0cec8) - all OURS.
                Tileset elevated = manifest.elevated;
                com.iosmaps.rea.flyover.FlyoverRules rules = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE;
                if (rules.dbl("TESTAPP_BRIDGES", 0d) >= 0.5 && elevated != null && elevated.zooms.contains(key.z)) {
                    try {
                        seen = generation;
                        byte[] roads66;
                        try { roads66 = request(66, key, trace); }
                        catch (AuthenticationExpired expired) { if (!refreshIfStale(seen)) throw expired; roads66 = request(66, key, trace); }
                        double n = Math.pow(2, key.z), lat = Math.atan(Math.sinh(Math.PI * (1 - 2 * (key.y + 0.5) / n)));
                        double metresPerTile = 40075016.686 * Math.cos(lat) / n;
                        byte[] bridges = bridgeMesh(roads66, (float) (rules.dbl("TESTAPP_BRIDGE_WIDTH_M", 9d) / 2 / metresPerTile),
                                (float) rules.dbl("TESTAPP_BRIDGE_DECK_M", 1.5d), (int) rules.dbl("TESTAPP_BRIDGE_RGB", 0xd0cec8));
                        if (bridges != null) joined.write(bridges, 0, bridges.length);
                        trace.append(" bridges=").append(bridges == null ? 0 : bridges.length / 12).append("v");
                    } catch (IOException bad) {
                        buildingsIncomplete = true;
                        trace.append(" s66=fail:").append(bad.getMessage());
                    }
                }
                byte[] mesh = joined.toByteArray();
                tile = tile.withBuildings(mesh.length == 0 ? null : mesh);
                tile.terrainBuildings = joinedTerrain.toByteArray(); // worker-owned, before publication; slabs stay flat-fallback only
                trace.append(" buildings=").append(mesh.length / 12).append("v");
                trace.append(" DBG/decode buildWaitMs=").append((System.nanoTime() - dbgBuildStart) / 1_000_000);   // DBG/decode
                decodeNanos += System.nanoTime() - t;
            }
        }
        if (!java.util.Objects.equals(sourceIdentity, versionKey())) throw new TileSkipped();
        tile.sourceVersion = sourceIdentity;
        tile.has3d = keep3d;   // flat-only result (Map-mode load fix): TileStore re-fetches it in full for 3D
        tile.detailSkipped = keep3d && (!keepDetail || !keepTreeTiles);
        if (tile.detailSkipped) trace.append(" lowDetail");
        tile.paintDemand = paintSignature;
        tile.diskCacheable = !buildingsIncomplete && !treesIncomplete && !lanesIncomplete[0];   // lane patterns too (2026-12-08)   // retry missing buildings next time instead of saving the gap
        long[] dbgSec = NativeMapGeometry.DBG_DECODE.get();   // DBG/decode
        trace.append(" DBG/decode javaSecMs=");   // DBG/decode
        for (int i = 0; i < dbgSec.length; i++) trace.append(i == 0 ? "" : ",").append(dbgSec[i] / 1_000_000);   // DBG/decode
        DiagLog.log(trace.append(String.format(java.util.Locale.US, " decodeMs=%.1f nativeMs=%.1f javaMs=%.1f",
                decodeNanos / 1e6, split[0] / 1e6, split[1] / 1e6)).toString());
        return tile;
    }

    /** Purpose: enrich already drawable/cacheable geometry without occupying a base-tile slot.
     * Invocation: TileStore's bounded parent worker after base publication, including cache reopen.
     * Contract: immutable place-only copies; nearest parent wins; failures retain base and share a
     * resource cooldown. Viewport/version checks discard obsolete results, never erase shown tiles.
     * Verification: real saved-tile host checks; phone UI/recovery pending. */
    NativeMapGeometry enrichPlaces(TileKey key, NativeMapGeometry baseTile,
            java.util.function.BooleanSupplier stillWanted) throws IOException {
        interest.set(stillWanted);
        try {
            if (!stillWanted.getAsBoolean() || closed) throw new TileSkipped();
            ensureDecoder();
            if (manifest == null) refreshIfStale(generation);
            if (!java.util.Objects.equals(baseTile.sourceVersion, versionKey())) throw new TileSkipped();
            IosRoadStyles styles = IosRoadStyles.load(assets);
            IosBuildingAppearance.load(assets);   // numbers (type 190) need it even when the base tile came from cache
            NativeMapGeometry tile = baseTile.withPlaceCompletion(true);
            StringBuilder trace = new StringBuilder("places ").append(key.z).append('/').append(key.x).append('/').append(key.y);
            long[] split = new long[2];
            int[] placeLevels = manifest.levels;
            for (int level = placeLevels.length - 1; level >= 0; level--) {
                int sourceZ = placeLevels[level];
                if (sourceZ < 6 || sourceZ >= key.z) continue;
                if (!stillWanted.getAsBoolean()) throw new TileSkipped();
                int scale = 1 << (key.z - sourceZ);
                TileKey parent = new TileKey(sourceZ, key.x / scale, key.y / scale);
                try { tile = tile.withParentPlaces(readPlaceSource(parent, styles, split, trace), parent, key); }
                catch (IOException missing) {
                    if (missing instanceof TileSkipped || !stillWanted.getAsBoolean() || closed) throw new TileSkipped();
                    tile.placeSourcesComplete = false;
                    trace.append(" placeParent").append(sourceZ).append("=fail:").append(missing.getMessage());
                }
            }
            // House numbers (Apple tiles carry none for the US, research RE-008): OpenStreetMap housenumber points
            // from OpenFreeMap's z14 tile, merged as type-190 building-number labels (iOS look, z16+, switch-gated).
            // A failure keeps the tile and marks it incomplete so TileStore retries with its existing backoff.
            if (key.z == 14 && stillWanted.getAsBoolean()) {
                try {
                    NativeMapGeometry.PlaceLabel[] numbers = OsmHouseNumbers.load(HTTP, key);
                    tile = tile.withExtraPlaces(numbers);
                    trace.append(" osmHouseNumbers=").append(numbers.length);
                } catch (IOException osmFailure) {
                    tile.placeSourcesComplete = false;
                    trace.append(" osmHouseNumbers=fail:").append(osmFailure.getMessage());
                }
            }
            if (!java.util.Objects.equals(baseTile.sourceVersion, versionKey())) throw new TileSkipped();
            DiagLog.log(trace.append(" complete=").append(tile.placeSourcesComplete).toString());
            return tile;
        } finally { interest.remove(); }
    }

    // Purpose: reuse each versioned parent decode across visible children.
    // Invocation: independent enrichPlaces worker after base publication, including offline cache reopen.
    // Contract: successful same-version arrays only; failed tasks are removed and their retries coalesced
    // by resource identity. TileStore admits exactly one name job, so abandoned requests have no
    // simultaneous child waiters. The 64-key bounds retain records/deadlines, never full geometry.
    // Verification: real z12 Hoboken/z14 missing-child case and source/cache call-path review.
    private NativeMapGeometry.PlaceLabel[] readPlaceSource(TileKey key, IosRoadStyles styles,
            long[] split, StringBuilder trace) throws IOException {
        Manifest parentManifest = manifest;
        String identity = parentManifest.base.version + "/" + key.z + "/" + key.x + "/" + key.y;
        String sourceIdentity = parentManifest.identity;
        TileRetryPolicy blocked = placeFailures.get(identity);
        if (blocked != null && blocked.until > TileRetryPolicy.now()) throw new IOException("parent retry pending");
        java.util.concurrent.FutureTask<NativeMapGeometry.PlaceLabel[]> candidate = new java.util.concurrent.FutureTask<>(() -> {
            byte[] response;
            int seen = generation;
            try { response = request(1, key, trace); }
            catch (AuthenticationExpired expired) { if (!refreshIfStale(seen)) throw expired; response = request(1, key, trace); }
            NativeMapGeometry.PlaceLabel[] names = read(response, styles, split, key.z).places;
            if (!java.util.Objects.equals(sourceIdentity, versionKey())) throw new TileSkipped();
            return names;
        });
        java.util.concurrent.FutureTask<NativeMapGeometry.PlaceLabel[]> task = placeSources.putIfAbsent(identity, candidate);
        if (task == null) task = candidate;
        task.run();
        try {
            NativeMapGeometry.PlaceLabel[] places = task.get();
            placeFailures.remove(identity);
            if (placeSources.size() > 64) placeSources.keySet().stream().findFirst().ifPresent(placeSources::remove);
            return places;
        } catch (InterruptedException stopped) {
            Thread.currentThread().interrupt();
            throw new IOException("Parent place decode interrupted", stopped);
        } catch (java.util.concurrent.ExecutionException failed) {
            placeSources.remove(identity, task);
            Throwable cause = failed.getCause();
            java.util.function.BooleanSupplier wanted = interest.get();
            if (cause instanceof TileSkipped || closed || (wanted != null && !wanted.getAsBoolean())) throw new TileSkipped();
            placeFailures.compute(identity, (k, previous) -> new TileRetryPolicy(previous, TileRetryPolicy.now(),
                    cause instanceof HttpFailure ? ((HttpFailure) cause).retryAfterMillis : 0));
            if (placeFailures.size() > 64) placeFailures.keySet().stream().findFirst().ifPresent(placeFailures::remove);
            if (cause instanceof IOException) throw (IOException) cause;
            throw new IOException("Parent place decode failed", cause);
        }
    }

    private static NativeMapGeometry read(byte[] response, IosRoadStyles styles, long[] split, int zoom) throws IOException {
        return read(response, styles, split, zoom, true);
    }
    private static NativeMapGeometry read(byte[] response, IosRoadStyles styles, long[] split, int zoom, boolean keep3d) throws IOException {
        return read(response, styles, split, zoom, keep3d, keep3d);
    }
    private static NativeMapGeometry read(byte[] response, IosRoadStyles styles, long[] split, int zoom, boolean keep3d, boolean keepDetail) throws IOException {
        return read(response, styles, split, zoom, keep3d, keepDetail, null);
    }
    /** Lane dashes (2026-12-08): ORs a decoded part's missing-lane-pattern flag into the tile's flag. */
    private static NativeMapGeometry lanePart(NativeMapGeometry g, boolean[] lanesIncomplete) {
        lanesIncomplete[0] |= g.lanesIncomplete;
        return g;
    }
    private static NativeMapGeometry read(byte[] response, IosRoadStyles styles, long[] split, int zoom, boolean keep3d,
                                          boolean keepDetail, LaneDash.Context laneCtx) throws IOException {
        return read(response, styles, split, zoom, keep3d, keepDetail, laneCtx, 1f, 0f, 0f);
    }
    // Map level whose lane markings + crosswalks come from its z15 style-58 children (ported from 21c2485).
    private static final int LANE_PARENT_LEVEL = 14;
    private static NativeMapGeometry read(byte[] response, IosRoadStyles styles, long[] split, int zoom, boolean keep3d,
                                          boolean keepDetail, LaneDash.Context laneCtx, float scale, float offX, float offY)
            throws IOException {
        long t = System.nanoTime();
        byte[] geometry = decode(response, zoom);   // zoom selects Apple's curve LOD tolerance
        long t2 = System.nanoTime();
        if (geometry == null) throw new IOException("Native decoder returned no geometry");
        NativeMapGeometry g = NativeMapGeometry.read(new ByteArrayInputStream(geometry), styles, keep3d, keepDetail, laneCtx, scale, offX, offY);
        split[0] += t2 - t; split[1] += System.nanoTime() - t2;
        return g;
    }

    /** Purpose: initialize JNI on both cold-base and cached-base enrichment paths.
     * Invocation: workers before decode; never depends on GL surface callback ordering.
     * Contract: idempotent JVM library load; missing library becomes a recoverable stage error.
     * Verification: source reachability and host analysis; Android execution pending. */
    private static void ensureDecoder() throws IOException {
        try { System.loadLibrary("iosmaps_renderer"); }
        catch (UnsatisfiedLinkError error) { throw new IOException("Native decoder unavailable", error); }
    }

    // One tileset response for a key: disk cache first, then the network (written back to disk).
    // Reads the current credentials at call time, so a retry after refresh uses the new ones.
    private byte[] request(int style, TileKey key, StringBuilder trace) throws IOException {
        String address, tileVersion, auth;
        Manifest current = manifest;
        if (current == null) throw new IOException("Manifest unavailable");
        Tileset set = style == 1 ? current.base : style == 20 ? current.roads
                : style == 58 ? current.surface : style == 73 ? current.buildings : style == 66 ? current.elevated : null;
        if (set == null) throw new IOException("Tileset unavailable");
        address = set.base; tileVersion = set.version; auth = set.authorization;
        java.io.File dir = disk;
        java.io.File file = dir == null ? null
                : new java.io.File(dir, "s" + style + "_" + tileVersion + "_" + key.z + "_" + key.x + "_" + key.y + ".vmp4");
        long t = System.nanoTime();
        if (file != null && file.isFile()) {
            try {
                byte[] bytes = java.nio.file.Files.readAllBytes(file.toPath());
                file.setLastModified(System.currentTimeMillis());
                trace.append(String.format(java.util.Locale.US, " s%d=disk %.0fms %dB", style, (System.nanoTime() - t) / 1e6, bytes.length));
                return bytes;
            } catch (IOException unreadable) { file.delete(); }
        }
        byte[] bytes = request(address, key, "style=" + style, tileVersion, auth, current);
        trace.append(String.format(java.util.Locale.US, " s%d=net %.0fms %dB", style, (System.nanoTime() - t) / 1e6, bytes.length));
        if (file != null) storeOnDisk(file, bytes);
        return bytes;
    }

    private void storeOnDisk(java.io.File file, byte[] bytes) {
        java.io.File temp = new java.io.File(file.getPath() + "." + Thread.currentThread().getId() + ".tmp");
        try {
            java.nio.file.Files.write(temp.toPath(), bytes);
            if (!temp.renameTo(file)) temp.delete();
        } catch (IOException ignored) { temp.delete(); return; }
        if (diskWrites.incrementAndGet() % 64 == 0) trimDisk(file.getParentFile(), ".vmp4", DISK_BUDGET);
    }

    // Oldest-first trim to DISK_BUDGET; runs on a tile worker every 64 writes.
    private static synchronized void trimDisk(java.io.File dir, String suffix, long budget) {
        java.io.File[] files = dir.listFiles((d, name) -> name.endsWith(suffix));
        if (files == null) return;
        long total = 0;
        for (java.io.File f : files) total += f.length();
        if (total <= budget) return;
        java.util.Arrays.sort(files, java.util.Comparator.comparingLong(java.io.File::lastModified));
        for (java.io.File f : files) {
            if (total <= budget * 3 / 4) break;
            long size = f.length();
            if (f.delete()) total -= size;
        }
    }

    private byte[] request(String address, TileKey key, String style, String tileVersion, String auth, Manifest selectedManifest)
            throws IOException {
        return request(address, key, style, tileVersion, auth, selectedManifest, false);
    }

    /** Purpose: share transport admission/cancellation while selecting CDN versus vector headers.
     * Invocation: existing vector wrapper or fetchSatellite. Contract: all previous deadlines,
     * size bounds and server-pause paths preserved. Verification: branch and caller review. */
    private byte[] request(String address, TileKey key, String style, String tileVersion, String auth, Manifest selectedManifest,
            boolean cdn) throws IOException {
        if (closed) throw new IOException("Tile source closed");
        java.util.function.BooleanSupplier wanted = key == null ? () -> !closed : interest.get();
        if (wanted == null) wanted = () -> !closed;
        if (!wanted.getAsBoolean()) throw new TileSkipped();
        okhttp3.Request.Builder request = new okhttp3.Request.Builder().url(address);
        if (key != null && !cdn) {
            request.header("Maps-Tile-X", Integer.toString(key.x));
            request.header("Maps-Tile-Y", Integer.toString(key.y));
            request.header("Maps-Tile-Z", Integer.toString(key.z));
            String query = new URL(address).getQuery();
            request.header("Maps-Tile-Style", (query == null ? "" : query + "&")
                    + style + "&size=2&scale=0&v=" + tileVersion);
            // Header mode sends a plain address, like iOS (which moves the address's query items into
            // Maps-Tile-Style and clears them from the URL). Claude 2026-12-07, verified from the box: Apple's
            // Fastly route (what Chicago-area DNS returns, 151.101.x) answers 403 to EVERY tileset whose address
            // keeps "?flags=..." (styles 1,11,13,20,30,37,47,53,66,67,68,87) and 200 to the same request with a
            // plain address; Apple's own servers (17.253.x) accept both. Probe: /tmp/tileprobe/variants.py.
            if (query != null) request.url(address.substring(0, address.indexOf('?')));
            request.header("Maps-Auth-Token", auth);
        }
        boolean probe = key != null && admitThroughPause(style);
        int diagnosticId = diagnosticRequests.incrementAndGet();
        long requestStarted = System.nanoTime();
        okhttp3.Call call = HTTP.newCall(request.build());
        RequestInterest requestInterest = new RequestInterest(wanted);
        active.put(call, requestInterest);
        try {
            if (closed || !wanted.getAsBoolean()) throw new TileSkipped();
            try (okhttp3.Response response = call.execute()) {
                int status = response.code();
                if (key != null) serverAnswered(style, status, probe, response.header("Retry-After"));
                long refusal = status == 200 ? 0 : diagnosticFailures.incrementAndGet();
                boolean capture = status == 200 ? diagnosticSuccesses.getAndIncrement() < 4 : refusal <= 20;
                if (capture) logHttpDiagnostic(diagnosticId, response, selectedManifest, manifest, key, style,
                        tileVersion, auth, requestStarted, call.request(), refusal);
                else if (status != 200) DiagLog.log("tile403 count=" + refusal + " detail=suppressed");
                if (status != 200) {
                    DiagLog.log("tileHttp status=" + status + " " + style + " key="
                            + (key == null ? "manifest" : key.z + "/" + key.x + "/" + key.y)
                            + " version=" + tileVersion + " generation=" + generation + " protocol=" + response.protocol());
                    if (status == 401 || status == 403) throw new AuthenticationExpired(status, response.header("Retry-After"));
                    throw new HttpFailure(status, response.header("Retry-After"));
                }
                if (response.body() == null) throw new IOException("Empty native response");
                try (InputStream input = response.body().byteStream();
                     ByteArrayOutputStream output = new ByteArrayOutputStream()) {
                    byte[] buffer = new byte[8192];
                    int count;
                    while ((count = input.read(buffer)) != -1) {
                        if (closed || Thread.currentThread().isInterrupted() || !wanted.getAsBoolean()) throw new TileSkipped();
                        if (count > MAX_RESPONSE - output.size()) throw new IOException("Native response exceeds memory budget");
                        output.write(buffer, 0, count);
                    }
                    return output.toByteArray();
                }
            }
        } catch (IOException failure) {
            if (closed || requestInterest.abandoned || !wanted.getAsBoolean()) throw new TileSkipped();
            throw failure;
        } finally { active.remove(call); if (probe) releaseProbe(style); }
    }

    /** Purpose: identify server rejection without exposing credentials or consuming successful tiles.
     * Invocation: request worker after headers, first 20 errors per process and 4 successes per client.
     * Contract: existing auto-upload queue; all request/response headers (duplicates included), full URLs
     * and previews are credential-filtered before multipart output. Raw network metadata preserves
     * transport-added headers and compressed Content-Length; peek uses only the readable outer body.
     * Selected manifest/record identities are diagnostic-only. Error preview is at most
     * 1024 bytes with a 100ms deadline that never extends an existing deadline. Preview failure cannot
     * replace the original HTTP status. Separate lines remain under DiagLog's 600-character ceiling.
     * Verification: source review and javac parse only; actual phone rejection capture requires a later app run. */
    private static void logHttpDiagnostic(int id, okhttp3.Response response, Manifest selected, Manifest latest,
            TileKey key, String style, String version, String auth, long started, okhttp3.Request initialRequest, long refusal) {
        try {
            String prefix = response.code() == 200 ? "tileDiag id=" + id : "tile403 id=" + refusal;
            DiagLog.log(prefix + " status=" + response.code() + " " + style + " key="
                    + (key == null ? "manifest" : key.z + "/" + key.x + "/" + key.y)
                    + " version=" + version + " host=" + initialRequest.url().host()
                    + " finalHost=" + response.request().url().host() + " protocol=" + response.protocol()
                    + " elapsedMs=" + (System.nanoTime() - started) / 1_000_000
                    + " authFp=" + diagnosticHash(auth == null ? null : auth.getBytes(StandardCharsets.UTF_8)));
            DiagLog.log(prefix + " wallMs=" + System.currentTimeMillis() + " "
                    + (selected == null ? "manifestFetch=true" : selected.diagnosticIdentity
                    + " manifestAgeMs=" + Math.max(0, TileRetryPolicy.now() - selected.loadedAt)));
            if (latest != null && latest != selected)
                DiagLog.log(prefix + " current=" + latest.diagnosticIdentity);
            if (response.code() == 200) return;
            okhttp3.Response wire = response.networkResponse() == null ? response : response.networkResponse();
            okhttp3.Request sent = wire.request();
            List<String> secrets = new ArrayList<>();
            if (auth != null && !auth.isEmpty()) secrets.add(auth);
            if (selected != null) secrets.add(selected.diagnosticToken);
            if (latest != null) secrets.add(latest.diagnosticToken);
            diagnosticQuerySecrets(initialRequest.url(), secrets);
            diagnosticQuerySecrets(sent.url(), secrets);
            for (int i = 0; i < sent.headers().size(); i++)
                if (diagnosticSecretHeader(sent.headers().name(i))) secrets.add(sent.headers().value(i));
            diagnosticParts(prefix, "requestMethod", sent.method(), secrets);
            diagnosticParts(prefix, "requestUrl", sent.url().toString(), secrets);
            diagnosticParts(prefix, "initialUrl", initialRequest.url().toString(), secrets);
            if (selected == null) {
                diagnosticParts(prefix, "manifest", "fetch=true manifestAgeMs=not-applicable tileset=none", secrets);
            } else {
                diagnosticParts(prefix, "manifest", selected.diagnosticIdentity + " fetchedAgeMs="
                        + Math.max(0, TileRetryPolicy.now() - selected.diagnosticFetchedAt), null);
                List<Tileset> sets = new ArrayList<>();
                java.util.Collections.addAll(sets, selected.base, selected.roads, selected.surface, selected.buildings, selected.elevated);
                sets.addAll(selected.satellite.values());
                for (Tileset set : sets) {
                    if (set != null && ("style=" + set.style).equals(style) && set.version.equals(version)
                            && (set.style != 7 || set.diagnosticIdentity.contains("scale=" + initialRequest.url().queryParameter("scale") + " ")))
                        diagnosticParts(prefix, "tileset", set.diagnosticIdentity, null);
                }
            }
            diagnosticParts(prefix, "headerCounts", "request=" + sent.headers().size() + " response=" + wire.headers().size(), secrets);
            for (int i = 0; i < sent.headers().size(); i++) {
                String name = sent.headers().name(i), value = sent.headers().value(i);
                diagnosticParts(prefix, "requestHeader." + i, name + ": "
                        + (diagnosticSecretHeader(name) ? diagnosticSecret(value) : diagnosticText(value, secrets)), null);
            }
            for (int i = 0; i < wire.headers().size(); i++) {
                String name = wire.headers().name(i), value = wire.headers().value(i);
                diagnosticParts(prefix, "responseHeader." + i, name + ": "
                        + (diagnosticSecretHeader(name) ? diagnosticSecret(value) : diagnosticText(value, secrets)), null);
            }
            if (response.body() == null) {
                diagnosticParts(prefix, "body", "absent", secrets);
                return;
            }
            okio.Timeout timeout = response.body().source().timeout();
            boolean hadDeadline = timeout.hasDeadline();
            long previousDeadline = hadDeadline ? timeout.deadlineNanoTime() : 0;
            long previewDeadline = System.nanoTime() + java.util.concurrent.TimeUnit.MILLISECONDS.toNanos(100);
            timeout.deadlineNanoTime(hadDeadline ? Math.min(previousDeadline, previewDeadline) : previewDeadline);
            try (okhttp3.ResponseBody preview = response.peekBody(1024)) {
                byte[] bytes = preview.bytes();
                DiagLog.log(prefix + " previewBytes=" + bytes.length + " previewFp=" + diagnosticHash(bytes)
                        + " limitBytes=1024");
                String text = null;
                try { text = StandardCharsets.UTF_8.newDecoder().decode(java.nio.ByteBuffer.wrap(bytes)).toString(); }
                catch (java.nio.charset.CharacterCodingException binary) { /* Hex below preserves non-text bytes. */ }
                if (text != null && text.codePoints().allMatch(c -> !Character.isISOControl(c) || c == '\r' || c == '\n' || c == '\t')) {
                    diagnosticParts(prefix, "body.text", text, secrets);
                } else {
                    // Redact the byte-preserving representation BEFORE hex, including UTF-8 encoded secrets.
                    List<String> byteSecrets = new ArrayList<>();
                    for (String secret : secrets)
                        byteSecrets.add(new String(secret.getBytes(StandardCharsets.UTF_8), StandardCharsets.ISO_8859_1));
                    byte[] safe = diagnosticText(new String(bytes, StandardCharsets.ISO_8859_1), byteSecrets).getBytes(StandardCharsets.ISO_8859_1);
                    StringBuilder hex = new StringBuilder(safe.length * 2);
                    for (byte b : safe) hex.append("0123456789abcdef".charAt((b & 255) >>> 4)).append("0123456789abcdef".charAt(b & 15));
                    diagnosticParts(prefix, "body.hex", hex.toString(), null);
                }
            } catch (IOException | RuntimeException unavailable) {
                DiagLog.log(prefix + " previewUnavailable=" + unavailable.getClass().getSimpleName());
            } finally {
                if (hadDeadline) timeout.deadlineNanoTime(previousDeadline); else timeout.clearDeadline();
            }
        } catch (RuntimeException unavailable) {
            DiagLog.log((refusal == 0 ? "tileDiag id=" + id : "tile403 id=" + refusal)
                    + " metadataUnavailable=" + unavailable.getClass().getSimpleName());
        }
    }

    /** Purpose/Invocation: correlate request/manifest bytes using truncated SHA-256, never raw credentials.
     * Contract: diagnostic-only; a missing digest cannot change fetch behavior. Verification: Java analysis. */
    private static String diagnosticHash(byte[] bytes) {
        if (bytes == null) return "none";
        try {
            byte[] digest = MessageDigest.getInstance("SHA-256").digest(bytes);
            StringBuilder result = new StringBuilder(16);
            for (int i = 0; i < 8; i++) result.append(String.format(java.util.Locale.US, "%02x", digest[i] & 255));
            return result.toString();
        } catch (GeneralSecurityException unavailable) { return "unavailable"; }
    }

    /** Purpose: keep refusal evidence complete while removing credentials before queueing or hex encoding.
     * Invocation: logHttpDiagnostic helpers on the existing request worker.
     * Contract: a single replacement pass never processes its own fingerprints; preserves ordinary IDs/URLs.
     * Verification: source/parse checks only; no server or device traffic is generated by this change. */
    private static String diagnosticText(String value, List<String> secrets) {
        if (value == null) return "none";
        StringBuilder pattern = new StringBuilder("(?i)([\\w.-]*(?:token|signature|accesskey)[\\w.-]*\\s*[:=]\\s*)([^\\s&<>\"',;]+)|(");
        List<String> ordered = new ArrayList<>(secrets);
        ordered.removeIf(s -> s == null || s.isEmpty());
        ordered.sort((a, b) -> Integer.compare(b.length(), a.length()));
        pattern.append("(?!)");
        for (String secret : ordered) pattern.append('|').append(java.util.regex.Pattern.quote(secret));
        pattern.append(')');
        java.util.regex.Matcher matches = java.util.regex.Pattern.compile(pattern.toString()).matcher(value);
        StringBuffer safe = new StringBuffer();
        while (matches.find()) matches.appendReplacement(safe, java.util.regex.Matcher.quoteReplacement(
                matches.group(1) == null ? diagnosticSecret(matches.group(3)) : matches.group(1) + diagnosticSecret(matches.group(2))));
        matches.appendTail(safe);
        return safe.toString();
    }

    /** Purpose/Invocation: fingerprint secret header values for logHttpDiagnostic, never expose them.
     * Contract: SHA-256 first 16 hex and UTF-8 byte length only. Verification: existing digest helper reused. */
    private static String diagnosticSecret(String value) {
        byte[] bytes = value.getBytes(StandardCharsets.UTF_8);
        return "[sha256=" + diagnosticHash(bytes) + " len=" + bytes.length + "]";
    }

    /** Purpose/Invocation: classify credential headers in the refusal logger.
     * Contract: names remain visible, values become fingerprints. Verification: source/parse checks. */
    private static boolean diagnosticSecretHeader(String name) {
        String lower = name.toLowerCase(java.util.Locale.US);
        return lower.contains("token") || lower.contains("signature") || lower.contains("accesskey") || name.equalsIgnoreCase("Authorization")
                || name.equalsIgnoreCase("Proxy-Authorization") || name.equalsIgnoreCase("Cookie")
                || name.equalsIgnoreCase("Set-Cookie") || name.equalsIgnoreCase("X-Api-Key");
    }

    /** Purpose: prevent encoded and decoded query credentials echoed elsewhere from reaching logs.
     * Invocation: refusal logger for initial and final URLs. Contract: never modifies the request URL;
     * duplicate query items stay distinct. Verification: OkHttp query accessors/source review. */
    private static void diagnosticQuerySecrets(okhttp3.HttpUrl url, List<String> secrets) {
        String query = url.encodedQuery();
        if (query == null) return;
        String[] parts = query.split("&", -1);
        for (int i = 0; i < url.querySize(); i++) {
            String name = url.queryParameterName(i).toLowerCase(java.util.Locale.US);
            if (!name.contains("signature") && !name.contains("accesskey") && !name.contains("token")) continue;
            String value = url.queryParameterValue(i);
            if (value != null && !value.isEmpty()) secrets.add(value);
            int equals = parts[i].indexOf('=');
            if (equals >= 0 && equals + 1 < parts[i].length()) secrets.add(parts[i].substring(equals + 1));
        }
    }

    /** Purpose: preserve complete long fields through DiagLog's 600-character line ceiling.
     * Invocation: refusal logger only. Contract: redact once, escape control characters, then 400-char
     * parts with shared refusal id/field and 1-based part/total; no whole-field truncation.
     * Null secrets is reserved for trusted metadata or already fingerprinted/redacted headers and hex.
     * Verification: source/parse checks; existing bounded automatic upload queue is unchanged. */
    private static void diagnosticParts(String prefix, String field, String value, List<String> secrets) {
        String safe = (secrets == null ? value : diagnosticText(value, secrets))
                .replace("\\", "\\\\").replace("\r", "\\r").replace("\n", "\\n").replace("\t", "\\t");
        StringBuilder escaped = new StringBuilder();
        for (int i = 0; i < safe.length(); i++) {
            char c = safe.charAt(i);
            if (Character.isISOControl(c)) escaped.append(String.format(java.util.Locale.US, "\\u%04x", (int) c));
            else escaped.append(c);
        }
        int parts = Math.max(1, (escaped.length() + 399) / 400);
        for (int part = 0; part < parts; part++) DiagLog.log(prefix + " field=" + field + " part=" + (part + 1) + "/" + parts + " "
                + escaped.substring(part * 400, Math.min(escaped.length(), (part + 1) * 400)));
    }

    // Refresh credentials once per generation: workers that saw the same expired credentials wait here,
    // and only the first one re-reads the manifest; the rest reuse its result.
    // Returns true when newer credentials exist than the ones the caller used (worth one re-request).
    private synchronized boolean refreshIfStale(int seen) throws IOException {
        if (generation != seen && manifest != null) {
            DiagLog.log("tileDiag refresh=coalesced seen=" + seen + " current=" + generation);
            return true;
        }
        // Shared cooldown stops many different rejected tile keys repeatedly refreshing one manifest.
        long now = TileRetryPolicy.now();
        if (now < nextAuthRefresh) {
            DiagLog.log("tileDiag refresh=cooldown generation=" + generation + " remainingMs=" + (nextAuthRefresh - now));
            if (manifest == null) throw new IOException("Manifest retry pending");
            return false;
        }
        nextAuthRefresh = now + TileRetryPolicy.FIRST_RETRY_MS;
        DiagLog.log("tileDiag refresh=start generation=" + generation);
        refresh();
        generation++;
        DiagLog.log("tileDiag refresh=done generation=" + generation + " " + manifest.diagnosticIdentity);
        return true;
    }

    private void refresh() throws IOException {
        byte[] manifestBytes = request(MANIFEST, null, null, null, null, null);
        long diagnosticFetchedAt = TileRetryPolicy.now(); // HTTP completion, not parse/publication time; diagnostics only.
        CodedInputStream input = CodedInputStream.newInstance(manifestBytes);
        String token = null;
        List<byte[]> candidates = new ArrayList<>();
        for (int tag; (tag = input.readTag()) != 0;) {
            if (tag == 18) candidates.add(input.readByteArray());
            else if (tag == 242) token = input.readStringRequireUtf8();
            else if (!input.skipField(tag)) throw new IOException("Invalid manifest field");
        }
        if (token == null) throw new IOException("Native manifest lacks authorization");
        boolean baseFound = false;
        Tileset baseSet = null, roadSet = null, surfaceSet = null, buildingSet = null;
        Tileset elevatedSet = null;
        java.util.Map<Integer, Tileset> satelliteSets = new java.util.HashMap<>();
        String treeModels = null, treeMaterials = null;   // style 59 / 60 asset tileset versions (iOS trees, 2026-12-04)
        for (byte[] candidate : candidates) {
            CodedInputStream tile = CodedInputStream.newInstance(candidate);
            String url = null;
            int style = -1, scale = -1, size = -1, requestStyle = -1;
            List<byte[]> versions = new ArrayList<>();
            for (int tag; (tag = tile.readTag()) != 0;) {
                switch (tag) {
                    case 10: url = tile.readStringRequireUtf8(); break;
                    case 24: style = tile.readUInt32(); break;
                    case 42: versions.add(tile.readByteArray()); break;
                    case 48: scale = tile.readUInt32(); break;
                    case 56: size = tile.readUInt32(); break;
                    case 128: requestStyle = tile.readUInt32(); break;
                    default: if (!tile.skipField(tag)) throw new IOException("Invalid tileset field");
                }
            }
            // iOS 3D trees (Claude 2026-12-04): DVas models = style 59, DvMt materials = style 60 asset tilesets
            // (box probe styles.py: first scale-0 entry, version = field 8 of the first version record).
            if ((style == 59 && treeModels == null || style == 60 && treeMaterials == null) && scale == 0 && !versions.isEmpty()) {
                CodedInputStream v = CodedInputStream.newInstance(versions.get(0));
                for (int tag; (tag = v.readTag()) != 0;) {
                    if (tag == 8) { String id = Long.toString(Integer.toUnsignedLong(v.readUInt32()));
                        if (style == 59) treeModels = id; else treeMaterials = id; }
                    else if (!v.skipField(tag)) throw new IOException("Invalid version field");
                }
                continue;
            }
            boolean isBase = !baseFound && style == 1 && requestStyle == 1;
            boolean isRoads = roadSet == null && style == 20;
            boolean isSurface = surfaceSet == null && style == 58;   // manifest: gspe19 tile.vf, scale0 size2 requestStyle0
            boolean isBuildings = buildingSet == null && style == 73;   // manifest: gspe19 tile.vf, scale0 size2, z12-15
            boolean isElevated = elevatedSet == null && style == 66;   // roads + heights (raised bridges), box probe 2026-12-04
            // Purpose: admit only style-7 scale 1/2 raster entries alongside unchanged vectors.
            // Contract: common host/version/coverage validation; iOS task requirement 2.
            boolean isSatellite = style == 7 && (scale == 1 || scale == 2);
            if ((!isBase && !isRoads && !isSurface && !isBuildings && !isElevated && !isSatellite)
                    || (!isSatellite && scale != 0) || size != 2 || url == null || versions.isEmpty()) continue;
            URL selected = new URL(url);
            if (!"https".equals(selected.getProtocol()) || !selected.getHost().endsWith(".ls.apple.com")) {
                throw new IOException("Unsupported native tileset host");
            }
            CodedInputStream valid = CodedInputStream.newInstance(versions.get(0));
            long identifier = -1;
            TreeSet<Integer> zooms = new TreeSet<>();
            for (int tag; (tag = valid.readTag()) != 0;) {
                if (tag == 8) identifier = Integer.toUnsignedLong(valid.readUInt32());
                else if (tag == 18) {
                    CodedInputStream region = CodedInputStream.newInstance(valid.readByteArray());
                    int min = -1, max = -1;
                    for (int field; (field = region.readTag()) != 0;) {
                        if (field == 40) min = region.readUInt32();
                        else if (field == 48) max = region.readUInt32();
                        else if (!region.skipField(field)) throw new IOException("Invalid coverage field");
                    }
                    if (min >= 0 && max >= min && max <= 30) for (int z = min; z <= max; z++) zooms.add(z);
                } else if (!valid.skipField(tag)) throw new IOException("Invalid version field");
            }
            if (identifier < 0 || zooms.isEmpty()) throw new IOException("Native tileset lacks version/zooms");
            String nextVersion = Long.toString(identifier);
            String recordIdentity = "recordFp=" + diagnosticHash(candidate) + " style=" + style + " scale=" + scale
                    + " size=" + size + " requestStyle=" + requestStyle + " versionRecord=0 version=" + nextVersion;
            if (isSatellite) {
                satelliteSets.putIfAbsent(scale, new Tileset(7, url, nextVersion, "", zooms, recordIdentity));
                continue;
            }
            String nextAuthorization;
            try {
                byte[] key = MessageDigest.getInstance("SHA-512").digest(
                        ("4cjLaD4jGRwlQ9U" + token).getBytes(StandardCharsets.UTF_8));
                Mac mac = Mac.getInstance("HmacSHA256");
                mac.init(new SecretKeySpec(key, "HmacSHA256"));
                nextAuthorization = Base64.getEncoder().encodeToString(mac.doFinal(nextVersion.getBytes(StandardCharsets.UTF_8)));
            } catch (GeneralSecurityException error) { throw new IOException("Native authorization unavailable", error); }
            if (isRoads) {
                // style 20 carries its own version, so its own HMAC (same token, same key derivation)
                roadSet = new Tileset(20, url, nextVersion, nextAuthorization, zooms, recordIdentity);
                continue;
            }
            if (isSurface) { surfaceSet = new Tileset(58, url, nextVersion, nextAuthorization, zooms, recordIdentity); continue; }
            if (isBuildings) { buildingSet = new Tileset(73, url, nextVersion, nextAuthorization, zooms, recordIdentity); continue; }
            if (isElevated) { elevatedSet = new Tileset(66, url, nextVersion, nextAuthorization, zooms, recordIdentity); continue; }
            baseSet = new Tileset(1, url, nextVersion, nextAuthorization, zooms, recordIdentity);
            baseFound = true;
        }
        if (!baseFound) throw new IOException("No supported native vector tileset");
        Manifest next = new Manifest(baseSet, roadSet, surfaceSet, buildingSet,
                "manifestFp=" + diagnosticHash(manifestBytes) + " tokenFp="
                        + diagnosticHash(token.getBytes(StandardCharsets.UTF_8)) + " generation=" + (generation + 1), token, diagnosticFetchedAt);
        next.elevated = elevatedSet;
        next.satellite.putAll(satelliteSets);
        manifest = next;
        levels = next.levels;
        java.io.File dir = disk;
        if (dir != null) {
            try {
                java.nio.file.Files.write(new java.io.File(dir, "levels.txt").toPath(), baseSet.zooms.stream()
                        .map(String::valueOf).collect(java.util.stream.Collectors.joining(",")).getBytes(StandardCharsets.UTF_8));
            } catch (IOException ignored) { }
        }
        TreeAssets.INSTANCE.setSource(token, treeModels, treeMaterials);
        DiagLog.log("manifest trees s59 " + (treeModels == null ? "absent" : "v" + treeModels)
                + " s60 " + (treeMaterials == null ? "absent" : "v" + treeMaterials));
        DiagLog.log("manifest buildings s73 " + (buildingSet == null ? "absent" : "v" + buildingSet.version + " zooms " + buildingSet.zooms));
    }

    // Legacy exception name retained for callers; status alone does not establish token expiration.
    private static final class AuthenticationExpired extends HttpFailure {
        AuthenticationExpired(int status, String retryAfter) { super(status, retryAfter); }
    }

    /** HTTP status is preserved without guessing its cause; Retry-After accepts seconds or RFC1123 dates. */
    static class HttpFailure extends IOException {
        final int status;
        final long retryAfterMillis;
        HttpFailure(int status, String retryAfter) {
            super("Native tile HTTP " + status);
            this.status = status;
            long delay = 0;
            if (retryAfter != null) {
                try { delay = Math.multiplyExact(Long.parseLong(retryAfter), 1000L); }
                catch (ArithmeticException | NumberFormatException numeric) {
                    try { delay = java.time.ZonedDateTime.parse(retryAfter, java.time.format.DateTimeFormatter.RFC_1123_DATE_TIME)
                            .toInstant().toEpochMilli() - System.currentTimeMillis(); }
                    catch (java.time.format.DateTimeParseException invalid) { delay = 0; }
                }
            }
            retryAfterMillis = Math.max(0, delay);
        }
        HttpFailure(String message, int status, long retryAfterMillis) {
            super(message);
            this.status = status;
            this.retryAfterMillis = retryAfterMillis;
        }
    }
}
