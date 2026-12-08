package com.iosmaps.renderer.demo;

import java.io.DataInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.CodingErrorAction;
import java.nio.charset.StandardCharsets;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.TreeMap;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Purpose: load decoded iOS geometry returned by the native tile decoder.
 * Invocation: NativeTileClient worker passes the C++ core's NXYP byte stream.
 * Contract: NXYP/8 is our big-endian interchange, not Apple's wire format. Three
 * ordered layers: points, lines, polygon outlines. Exact linear contours become
 * retained TilePaths; prepareGpu packs them on the tile worker before publication.
 * Full polygon feature attributes, road labels and Apple place points are resolved on the worker; no network or
 * coordinate resampling occurs here. Older NXYP streams remain readable.
 * Verification: host tests check source counts and output bytes; Android
 * runtime validation awaits an authorized build. Invalid input fails explicitly.
 */
public final class NativeMapGeometry {
    /** iOS polygon class attribute 3 value for water (Claude 2026-11-30: drawn shapes = Hudson/Hackensack/Passaic). */
    static final int ATTR3_WATER = 18;
    final TilePath lines;
    final TilePath outlines;
    final float[] points;
    /** Closed water polygons (NXYP/2 attr3 == 18), filled by NativeGpuRenderer; empty for NXYP/1. */
    final TilePath water;
    /** Other matched Apple polygons, grouped by complete NXYP/6 attributes and conditional color variant. */
    final PolygonGroup[] polygons;
    final TilePath pointPath;
    private boolean gpuPrepared;
    /** Roads grouped by complete NXYP/3 attributes so conditional color variants stay distinct. */
    final RoadGroup[] roads;
    /** Real tag-10 road text, placed from its tag-31 line shape on the tile worker. */
    final RoadLabel[] labels;
    /** Apple point names admitted as OSM-style state/city/town labels; road labels stay separate. */
    final PlaceLabel[] places;
    /** Parent-name readiness is independent of drawable/cacheable geometry; only workers set this before publication. */
    boolean placeSourcesComplete;
    /** Exact source versions captured by the worker, including when restoring an offline decoded tile. */
    String sourceVersion;
    // Purpose: paint has its own display-zoom/viewport demand while base coverage stays z14.
    // Invocation: tile worker and TileStore revision check. Contract: immutable after
    // publication; copies retain paint across mode/name changes. Verification: demand tests.
    String paintDemand = "";
    GroundPaint[] paint = GroundPaint.EMPTY;
    /** False when a building child failed to download/decode: keep in memory, never in the decoded disk cache. */
    volatile boolean diskCacheable = true;
    /** Lane dashes (2026-12-08): a lane material pattern was not available while decoding (lanes drawn solid) -> do not
     *  save this tile to disk, so the next load builds the dashes. */
    boolean lanesIncomplete;
    /** Line shapes whose attributes matched no Apple style (logged by NativeMapView, not drawn). */
    final int unmatchedRoads;
    /** PINECrosswalk meshes (NXYP/4 material {5:19,100:11}) of the style-58 street-surface tile; empty before NXYP/4. */
    final Crosswalk[] crosswalks;
    /** Other PINE street-surface meshes (road bed, sidewalk, divider, terrain, pavement ...) grouped by full
     *  attributes and sorted by base PID104 draw order; empty before NXYP/4. */
    final SurfaceGroup[] surfaces;
    /** PINE lane markings (NXYP/5 mgcl polyline strips, material {100:7, 101 colour, 102 kind}) grouped by matched
     *  Apple lane style (PINELaneMarkingSolid 7193 ... Dotted 7199) and colour; empty before NXYP/5. */
    final LaneGroup[] lanes;
    /** Apple 3D buildings (Claude 2026-12-01): style-73 BUILDINGS_V2 triangles in bldg142.hpp's 12-byte vertex format,
     *  uploaded to the GPU as is and drawn by NativeGpuRenderer's building pass. Empty when the tile has none. */
    final byte[] buildings;
    // Purpose: preserve absolute section Z without touching MAP footprints.
    // Invocation: tile worker/JNI and cache format 18. Contract: 32-byte vertices,
    // legacy12, Z4, AO base4, native material ID8, normal4; immutable after publication.
    // Verification: host mesh/cache checks; Android pixels not yet tested.
    byte[] terrainBuildings = new byte[0];
    // Purpose (Claude 2026-12-07, OOM fix): false = this copy carries only the flat-map layers; its 3D-only data
    // (terrainBuildings, detailed) was left on disk / dropped because the map is not in 3D mode.
    // Why: phone crash 2 (2026-12-07 09:09) was a 14.8 MB terrainBuildings array read in flat Map mode, which never
    // draws it. TileStore reloads the 3D part (same gpuId, see with3dFrom) when 3D mode is switched on.
    boolean has3d = true;
    /** True when this 3D tile was built without its street-level detail (detailed ground surfaces and/or finer
     *  tree tiles) because its level is only shown zoomed out (NativeTileClient.wantsDetail). Decoded-cache marker. */
    boolean detailSkipped;
    // Purpose (Claude 2026-12-07, OOM step 2; MapLibre FillExtrusionBucket::upload releases CPU vertices once uploaded):
    // token3d identifies this tile's 3D layer content (copies share it, a re-read 3D copy gets a new one), so the GPU
    // knows it already holds them. cpu3dReleased = a light copy whose terrain mesh / detailed vertices were dropped
    // after upload; if the GPU later loses them, TileStore re-reads them from the decoded disk cache (or network).
    Object token3d = new Object();
    boolean cpu3dReleased;
    private boolean terrainReleased;   // the dropped terrainBuildings array was non-empty
    boolean hasTerrainMesh() { return terrainBuildings.length > 0 || terrainReleased; }
    // Tallest building in this tile, metres (Claude 2026-12-08, user: "the level 3D starts at should depend on the zoom
    // the tallest building in the area would be visible at"). Read once from the flat-map mesh (bldg142.hpp: 12-byte
    // vertices, uint16 height in decimetres at byte 4); 0 when the tile has none. Used by the renderer's per-tile
    // on-screen-size rule (Cesium screen-space error idea), not by the decoder.
    private float tallestMetres = -1f;
    float tallestBuildingMetres() {
        if (tallestMetres >= 0f) return tallestMetres;
        if (buildings.length == 0) return Float.NaN;   // unknown (no flat mesh in this copy): caller keeps old rule
        int max = 0;
        for (int p = 4; p + 1 < buildings.length; p += 12) max = Math.max(max, (buildings[p] & 0xff) | (buildings[p + 1] & 0xff) << 8);
        return tallestMetres = max / 10f;
    }
    /** iOS 3D trees (Claude 2026-12-04, NXYP/9): instances placed by the style-58 tag-100 point cloud. Set only by the
     *  worker before publication (like sourceVersion); EMPTY when the tile has none or came from an older stream. */
    TreeInstances trees = TreeInstances.EMPTY;
    // Purpose: NXYP/10 source XYZ for 3D only; MAP keeps the existing XY paths.
    // Invocation: worker decode/cache/composition. Contract: immutable after publication,
    // shared by metadata copies, counted by the LRU and persisted in cache format 16.
    // Verification: real-tile wire/cache host checks; device UI separate.
    DetailedSurface[] detailed = DetailedSurface.EMPTY;
    /** iOS ground material raster (NXYP/12, Claude 2026-12-07) of the style-58 tile: colours PINETerrain per pixel in
     *  3D. Set only by the worker before publication; carried with the detailed surfaces; EMPTY when absent. */
    GroundRaster ground = GroundRaster.EMPTY;
    /** Worker-packed flat roofs/outlines; original 3D mesh and metadata-only sharing remain intact. */
    // Purpose: flat-map building fill/outline, built LAZILY off the tile-load path.
    // Why: phone log 2026-12-03 22:43 (build e724a84) — building them in the constructor made every saved-tile reload
    // take ~87 ms instead of ~13 ms (fromMesh up to 270 ms/tile) and doubled tile size (2.2 -> 4.0 MB), so the 64 MB tile
    // cache evicted/reloaded visible tiles (660 reloads in 27 s) and tiles kept popping in.
    // Invocation: NativeGpuRenderer asks for them only for tiles it draws in Map mode with the iOS look ON; one
    // background thread builds them; the renderer takes them once, uploads them and frees the Java arrays.
    // Contract: not part of byteSize()/disk cache; a stale request (tile no longer drawn for 2 s) is skipped.
    private volatile BuildingFootprints footprintsReady;
    private volatile long footprintsWantedAt;
    private volatile long footprintsFirstAsked;   // when the renderer first wanted them (0 = not yet)
    private volatile boolean footprintsFailed;   // bad mesh: the renderer draws this tile without footprints
    boolean footprintsFailed() { return footprintsFailed; }
    /** True once a tile has waited longer than {@code maxNs} for its footprints (it is then drawn without them). */
    boolean footprintsOverdue(long now, long maxNs) { long t = footprintsFirstAsked; return t != 0 && now - t > maxNs; }
    private final java.util.concurrent.atomic.AtomicBoolean footprintsQueued = new java.util.concurrent.atomic.AtomicBoolean();
    // Newest request first (2026-12-03): tiles on screen now are built before tiles already panned past.
    private static final java.util.concurrent.ExecutorService FOOTPRINTS = new java.util.concurrent.ThreadPoolExecutor(2, 2, 0L,
            java.util.concurrent.TimeUnit.MILLISECONDS, new java.util.concurrent.LinkedBlockingDeque<Runnable>() {
                // Bounded (Claude 2026-12-07, OOM fix; Codex finding): each queued job holds its tile's building mesh,
                // and the queue had no limit. Past FOOTPRINT_QUEUE_MAX the OLDEST job is dropped and its tile marked
                // not-queued, so the renderer asks again next frame if that tile is still on screen.
                @Override public boolean offer(Runnable task) {
                    while (size() >= FOOTPRINT_QUEUE_MAX) {
                        Runnable dropped = pollLast();
                        if (dropped == null) break;
                        if (dropped instanceof FootprintJob) ((FootprintJob) dropped).dropped();
                    }
                    return offerFirst(task);
                }
            }, r -> {
        Thread t = new Thread(() -> {
            android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_DEFAULT);   // tiles now wait for this
            r.run();
        }, "building-footprints");
        t.setDaemon(true);
        return t;
    });

    BuildingFootprints takeFootprints() {
        BuildingFootprints f = footprintsReady;
        if (f != null) footprintsReady = null;
        return f;
    }

    void requestFootprints(Runnable wake) {
        if (buildings.length == 0) return;
        footprintsWantedAt = System.nanoTime();
        if (footprintsFirstAsked == 0) footprintsFirstAsked = footprintsWantedAt;
        if (footprintsReady != null || !footprintsQueued.compareAndSet(false, true)) return;
        FOOTPRINTS.execute(new FootprintJob(this, wake));
    }
    private static final int FOOTPRINT_QUEUE_MAX = 24;
    private static final class FootprintJob implements Runnable {
        private final NativeMapGeometry tile;
        private final Runnable wake;
        FootprintJob(NativeMapGeometry tile, Runnable wake) { this.tile = tile; this.wake = wake; }
        void dropped() { tile.footprintsQueued.set(false); }
        @Override public void run() {
            try {
                if (System.nanoTime() - tile.footprintsWantedAt > 2_000_000_000L) return;   // tile left the screen
                tile.footprintsReady = FootprintDiskCache.load(tile.buildings);   // saved copy, else build + save
                if (wake != null) wake.run();
            } catch (RuntimeException bad) {
                tile.footprintsFailed = true;
                DiagLog.log("footprints failed " + bad);
            } finally {
                tile.footprintsQueued.set(false);
            }
        }
    }
    private static final byte[] NO_BUILDINGS = new byte[0];
    // Purpose: identify this decoded tile in the GPU LRU without retaining its Java vertex arrays.
    // Invocation: NativeGpuRenderer uses this identity for Map, 3D and Flyover tile uploads.
    // Contract: new composed/decoded geometry gets a new ID; EGL loss clears the GPU LRU.
    // Verification: source identity/eviction review and Java parse; phone Map→3D remains untested.
    private static final AtomicLong NEXT_GPU_ID = new AtomicLong();
    final long gpuId;

    /** One Apple lane-marking style + marking colour and every strip of this tile that uses it (open polylines). */
    static final class LaneGroup {
        final int style, color;
        final float widthM;   // lane dashes (2026-12-08): stripe width in metres from the lane material; 0 = STYL width (old)
        final TilePath path = new TilePath();
        LaneGroup(int style, int color) { this(style, color, 0); }
        LaneGroup(int style, int color, float widthM) { this.style = style; this.color = color; this.widthM = widthM; }
        long materialId;
    }

    /** One Apple surface attribute variant and every surface triangle of this tile that uses it. */
    static final class SurfaceGroup {
        final int style, order;
        final Map<Integer, Integer> attrs;
        final IosRoadStyles.Variant variant;
        final TilePath path = new TilePath();
        SurfaceGroup(int style, int order, Map<Integer, Integer> attrs, IosRoadStyles styles) {
            this.style = style; this.order = order; this.attrs = new TreeMap<>(attrs);
            this.variant = styles.variant(style, this.attrs);
        }
    }

    // Purpose: preserve one polygon feature-attribute variant through GPU preparation and cache reload.
    // Invocation: NXYP/6 tile read or decoded-cache read on a worker; GL only reads its immutable path/style.
    // Contract: water remains on the preexisting path; unmatched styles are omitted.
    // Visual: real Apple landcover and area fills appear only in Apple-colors mode.
    // Verification: real VMP4 attr-set/style comparison; Android pixels pending.
    static final class PolygonGroup {
        final int style;
        final Map<Integer, Integer> attrs;
        final IosRoadStyles.Variant variant;
        // Map mode (Claude 2026-12-07, user: parks/cemeteries must stay green when zoomed in): iOS hides Park/Cemetery
        // fills where 184 = InKittyhawkRegion (PID92 alpha 0 from z14) and lets the 3D ground raster carry the green.
        // Flat Map mode has no ground raster, so it resolves the same style without 184 (host check: park c0e89e,
        // cemetery d6f0bd at z14-18, same draw order). 3D keeps the iOS variant. Deliberate difference from iOS.
        // GROUND-RASTER REWORK (user 2026-12-07): this is a stand-in that UN-HIDES fills iOS hides. Undo the un-hide (let
        // them be hidden again, as on iOS) when Map mode draws the iOS ground colours (the
        // style-58 ground raster, as 3D does), delete mapVariant and its use in NativeGpuRenderer.drawPrepared so Map
        // mode follows the iOS stylesheet (fill hidden where 184 = 1) and the ground raster carries the green.
        final IosRoadStyles.Variant mapVariant;
        final TilePath path = new TilePath();
        PolygonGroup(int style, Map<Integer, Integer> attrs, IosRoadStyles styles) {
            this.style = style; this.attrs = new TreeMap<>(attrs);
            this.variant = styles.variant(style, this.attrs);
            if (Integer.valueOf(1).equals(this.attrs.get(184))) {
                Map<Integer, Integer> outside = new TreeMap<>(this.attrs); outside.remove(184);
                this.mapVariant = styles.variant(style, outside);
            } else this.mapVariant = this.variant;
        }
    }

    /** One crosswalk mesh: its triangles and its directional stripe mapping (origin, direction) in tile units. */
    static final class Crosswalk {
        final TilePath path = new TilePath();
        boolean mapped;
        float originX, originY, dirX, dirY;
    }

    /** Purpose: retain source label appearance without retaining a road path or its vertices.
     * Invocation: tile decode/cache reopen; RoadGroup and its labels share this immutable metadata.
     * Contract: attributes/profile rows are worker-created and read-only; no TilePath/GPU owner is reachable.
     * Visual: appearance survives composition even when the source base road layer is replaced by style20.
     * Verification: NMG8 serialization retains the same style/attribute bytes; fresh Android UI test pending. */
    static final class RoadLabelGroup {
        final int style;
        final Map<Integer, Integer> attrs;
        final IosLabelAppearance.Profile[] textAppearance;
        RoadLabelGroup(int style, Map<Integer, Integer> attrs, IosRoadStyles styles) {
            this.style = style;
            this.attrs = java.util.Collections.unmodifiableMap(new TreeMap<>(attrs));
            this.textAppearance = styles.labelAppearance.resolve(style, this.attrs, false);
        }
    }

    /** One Apple road attribute variant and every road path of this tile that uses it. */
    static final class RoadGroup {
        final int style;
        final Map<Integer, Integer> attrs;
        final IosRoadStyles.Variant variant;
        final RoadLabelGroup labelStyle;
        final TilePath path = new TilePath();
        RoadGroup(int style, Map<Integer, Integer> attrs, IosRoadStyles styles) {
            this.style = style; this.labelStyle = new RoadLabelGroup(style, attrs, styles);
            this.attrs = labelStyle.attrs;
            this.variant = styles.variant(style, this.attrs);
        }
    }

    // Purpose: carry a real street name, its tile-local anchor/tangent and its own road polyline.
    // Invocation: NXYP/7 read or decoded-cache restore; MapRoadLabels projects it with the current Scene.
    // Contract: immutable after worker construction; coordinates are tile-local XY-up, text is source UTF-8;
    // minZoom is inclusive, maxZoom exclusive, and both are retained through composition/cache reopen.
    // Visual: centered road name follows the projected tangent with its source appearance group.
    // path = the label's longest source shape (tile-local XY-up pairs), seg = its segment holding the anchor;
    // RoadLabelPath walks it on screen so letters bend with the road and over-bent/too-short names hide (iOS).
    // Group/attributes survive cache reopen; only the one shape the name sits on is copied per label.
    // Verification: real-tile text/shape host comparison; Android display remains UNVERIFIED.
    static final class RoadLabel {
        final String text;
        final float x, y, dx, dy, minZoom, maxZoom;
        final RoadLabelGroup group;
        final float[] path;
        final int seg;
        // GL-thread-only cache of the appearance-qualified raster key (MapRoadLabels.roadKey): rebuilt by string
        // concatenation for every road label every frame before 2026-12-03 (per-frame garbage).
        IosLabelAppearance.Profile cachedLook; String cachedKey;
        RoadLabel(String text, float x, float y, float dx, float dy, float minZoom, float maxZoom, RoadLabelGroup group,
                  float[] path, int seg) {
            this.text = text; this.x = x; this.y = y; this.dx = dx; this.dy = dy;
            this.minZoom = minZoom; this.maxZoom = maxZoom; this.group = group;
            this.path = path; this.seg = seg;
        }
    }

    // Purpose: carry one Apple settlement/state point through tile composition and decoded-cache reopen.
    // Invocation: NXYP/8 tile read; MapRoadLabels projects the source XY-up anchor in the map frame.
    // Contract: source attribute 85 gates entry; Positron class upper zoom bounds limit visible density.
    // Visual: town/city/state names stay screen-horizontal and compete for space before street names.
    // Verification: original Apple tile names and host cache round-trip; phone display remains unverified.
    static final class PlaceLabel {
        final String text;
        final float x, y;
        final int type, rank, minZoom;
        // GL-thread-only cache of the appearance-qualified raster/fade key (MapRoadLabels.placeKey): building
        // it by string concatenation for every number every frame was a large per-frame garbage source.
        IosLabelAppearance.Profile cachedLook; String cachedKey;
        // GL-thread-only collision size for measuredLook (MapRoadLabels place pass).
        IosLabelAppearance.Profile measuredLook; float measuredWidth, measuredSize;
        // Building numbers only (user 2026-12-05: "numbers should not appear until they fit in"): free space around
        // the anchor inside its building, tile units = distance to the nearest building wall; 0 = not on a building;
        // -1 = no limit (labels this check does not apply to). Set once on the place worker before publication.
        float room = -1f;
        PlaceLabel(String text, float x, float y, int type, int rank, int minZoom) {
            this.text = text; this.x = x; this.y = y;
            this.type = type; this.rank = rank; this.minZoom = minZoom;
        }
        float maxZoom() { return type == 190 ? 24f : type == 2 ? 12f : type == 187 || rank <= 6 ? 14f : 15f; }
    }

    /** This tile with trees from its finer style-58 children (NativeTileClient), before publication. */
    NativeMapGeometry withTrees(TreeInstances value) {
        NativeMapGeometry copy = new NativeMapGeometry(this, places);
        copy.trees = value;
        return copy;
    }
    private NativeMapGeometry keepTrees(NativeMapGeometry next, TreeInstances value, DetailedSurface[] detailed) {
        next.trees = value; next.detailed = detailed; next.terrainBuildings = terrainBuildings; next.ground = ground;
        next.paint = paint; next.paintDemand = paintDemand; return next;
    }

    /** Purpose: iOS 3D tree instances of one tile (Claude 2026-12-04).
     * Source: GeoServices 24B156 via REA - _readDaVinci3DData -> readRenderableTransforms (G-PCC point cloud) ->
     * _decodeDaVinciRenderables; decoded natively by dv3d.cpp (TreeResult) and sent as the NXYP/9 trailer (tile_wire.cpp).
     * Contract: per instance asset key (DVas model, kind 8), material-map key, x/y tile units (y up), yaw radians, scale
     * x/y/z (tile units). Instances are grouped by (asset, map) and packed once into the renderer's 28-byte instance
     * layout (f32 x, y, yaw, sx, sy, sz, absolute Z, native order). error = decoder message (empty = ok), kept for diagnostics.
     * Verification: Central Park z15 9651/12311 host decode = 540 instances identical to the Python decode. */
    static final class TreeInstances {
        static final TreeInstances EMPTY = new TreeInstances(new long[0], new long[0], new float[0], "", 0, 0);
        final long[] asset, map;
        final float[] data;   // 6 floats per instance: x, y, yaw, sx, sy, sz
        final float[] elevations; // absolute Z in this tile's units; source-owned, no terrain sampling
        final String error;
        final int points, renderables;
        final long[] groupAsset, groupMap;
        final byte[][] groupBytes;
        final float[] groupMeanHeight;   // mean sz (tile units) of each group, for LOD choice
        TreeInstances(long[] asset, long[] map, float[] data, String error, int points, int renderables) {
            this(asset, map, data, error, points, renderables, new float[asset.length]);
        }
        // Purpose: pack source Z alongside existing transforms for the live terrain toggle.
        // Contract: 28 bytes per GPU instance; six original floats then elevation.
        // Invocation: wire/cache/child placement. Verification: host source round trip.
        TreeInstances(long[] asset, long[] map, float[] data, String error, int points, int renderables, float[] elevations) {
            this.asset = asset; this.map = map; this.data = data; this.error = error;
            this.elevations = elevations;
            this.points = points; this.renderables = renderables;
            LinkedHashMap<String, java.util.ArrayList<Integer>> groups = new LinkedHashMap<>();
            for (int i = 0; i < asset.length; i++)
                groups.computeIfAbsent(asset[i] + ":" + map[i], k -> new java.util.ArrayList<>()).add(i);
            int n = groups.size(), g = 0;
            groupAsset = new long[n]; groupMap = new long[n]; groupBytes = new byte[n][]; groupMeanHeight = new float[n];
            for (java.util.ArrayList<Integer> list : groups.values()) {
                ByteBuffer packed = ByteBuffer.allocate(list.size() * 28).order(java.nio.ByteOrder.nativeOrder());
                double height = 0;
                for (int i : list) { for (int k = 0; k < 6; k++) packed.putFloat(data[i * 6 + k]); packed.putFloat(elevations[i]); height += data[i * 6 + 5]; }
                groupAsset[g] = asset[list.get(0)]; groupMap[g] = map[list.get(0)];
                groupBytes[g] = packed.array(); groupMeanHeight[g] = (float) (height / list.size()); g++;
            }
        }
        int count() { return asset.length; }
        /** These instances (a finer child tile at column col / row row, row 0 = north, of a scale x scale grid) moved into
         *  the parent tile's units: x, y, Z and the three scales divide by scale; yaw is unchanged. */
        TreeInstances placedIn(int col, int row, int scale) {
            float[] moved = data.clone();
            float[] z = elevations.clone();
            for (int i = 0; i < asset.length; i++) {
                moved[i * 6] = (col + moved[i * 6]) / scale;
                moved[i * 6 + 1] = (scale - 1 - row + moved[i * 6 + 1]) / scale;
                for (int k = 3; k < 6; k++) moved[i * 6 + k] /= scale;
                z[i] /= scale;
            }
            return new TreeInstances(asset, map, moved, error, points, renderables, z);
        }
        /** All parts in order; error = first non-empty part error; points/renderables summed. */
        static TreeInstances merge(java.util.List<TreeInstances> parts) {
            int n = 0, points = 0, renderables = 0; String error = "";
            for (TreeInstances p : parts) { n += p.asset.length; points += p.points; renderables += p.renderables; if (error.isEmpty()) error = p.error; }
            long[] asset = new long[n], map = new long[n]; float[] data = new float[n * 6]; int at = 0;
            float[] z = new float[n];
            for (TreeInstances p : parts) {
                System.arraycopy(p.asset, 0, asset, at, p.asset.length); System.arraycopy(p.map, 0, map, at, p.map.length);
                System.arraycopy(p.data, 0, data, at * 6, p.data.length);
                System.arraycopy(p.elevations, 0, z, at, p.elevations.length); at += p.asset.length;
            }
            return n == 0 && error.isEmpty() && points == 0 ? EMPTY : new TreeInstances(asset, map, data, error, points, renderables, z);
        }
        long byteSize() { return 64L + asset.length * (16L + 24L + 28L + 4L) + error.length() * 2L; }
        static TreeInstances readTerrainWire(DataInputStream in) throws IOException {
            return readWire(in).readElevations(in);
        }
        TreeInstances readElevations(DataInputStream in) throws IOException {
            if (in.readInt() != asset.length) throw new IOException("Tree elevation count");
            float[] z = new float[asset.length];
            for (int i = 0; i < z.length; i++) {
                z[i] = in.readFloat();
                if (!Float.isFinite(z[i])) throw new IOException("Tree elevation nonfinite");
            }
            return new TreeInstances(asset, map, data, error, points, renderables, z);
        }
        /** NXYP/9 trailer: u32 error bytes + UTF-8, u32 points, u32 renderables, u32 count, per instance
         *  asset hi/lo, map hi/lo (u32), 6 raw floats (all big-endian). */
        static TreeInstances readWire(DataInputStream in) throws IOException {
            int errorBytes = in.readInt();
            if (errorBytes < 0 || errorBytes > 4096) throw new IOException("Invalid tree error length");
            byte[] raw = new byte[errorBytes]; in.readFully(raw);
            String error = new String(raw, StandardCharsets.UTF_8);
            int points = in.readInt(), renderables = in.readInt();
            return readInstances(in, error, points, renderables, false);
        }
        void writeCache(java.io.DataOutputStream out) throws IOException {
            out.writeUTF(error.length() > 1000 ? error.substring(0, 1000) : error);
            out.writeInt(points); out.writeInt(renderables); out.writeInt(asset.length);
            for (int i = 0; i < asset.length; i++) {
                out.writeLong(asset[i]); out.writeLong(map[i]);
                for (int k = 0; k < 6; k++) out.writeFloat(data[i * 6 + k]);
            }
            out.writeInt(elevations.length);
            for (float z : elevations) out.writeFloat(z);
        }
        static TreeInstances readCache(DataInputStream in) throws IOException {
            String error = in.readUTF();
            int points = in.readInt(), renderables = in.readInt();
            return readInstances(in, error, points, renderables, true).readElevations(in);
        }
        private static TreeInstances readInstances(DataInputStream in, String error, int points, int renderables,
                                                   boolean longs) throws IOException {
            int n = in.readInt();
            if (n < 0 || n > (1 << 18)) throw new IOException("Invalid tree count");
            if (n == 0 && error.isEmpty() && points == 0 && renderables == 0) return EMPTY;
            long[] asset = new long[n], map = new long[n];
            float[] data = new float[n * 6];
            for (int i = 0; i < n; i++) {
                asset[i] = longs ? in.readLong() : ((long) in.readInt() << 32) | (in.readInt() & 0xffffffffL);
                map[i] = longs ? in.readLong() : ((long) in.readInt() << 32) | (in.readInt() & 0xffffffffL);
                for (int k = 0; k < 6; k++) {
                    float v = in.readFloat();
                    if (!Float.isFinite(v)) throw new IOException("Non-finite tree value");
                    data[i * 6 + k] = v;
                }
            }
            return new TreeInstances(asset, map, data, error, points, renderables);
        }
    }

    private NativeMapGeometry(TilePath lines, TilePath outlines, float[] points, TilePath water,
                              PolygonGroup[] polygons, RoadGroup[] roads, RoadLabel[] labels, PlaceLabel[] places,
                              int unmatchedRoads, Crosswalk[] crosswalks, SurfaceGroup[] surfaces,
                              LaneGroup[] lanes, byte[] buildings) {
        this.gpuId = NEXT_GPU_ID.getAndIncrement();
        this.pointPath = new TilePath();
        this.lanes = lanes;
        this.buildings = buildings;
        this.crosswalks = crosswalks;
        this.surfaces = surfaces;
        this.lines = lines;
        this.outlines = outlines;
        this.points = points;
        this.water = water;
        this.polygons = polygons;
        this.roads = roads;
        this.labels = labels;
        this.places = places;
        this.unmatchedRoads = unmatchedRoads;
    }

    /** Purpose: replace only place metadata without re-uploading or rebuilding immutable geometry.
     * Invocation: NativeTileClient's independent parent-name worker, after base preparation/publication.
     * Contract: packed paths and GPU identity are shared; cached tiles have no raw points to re-prepare.
     * No field on the already published source is mutated. NMG8 cache fields remain unchanged by shallow place copies.
     * Verification: real-tile packed-buffer/cache roundtrip; Android UI execution remains pending. */
    private NativeMapGeometry(NativeMapGeometry source, PlaceLabel[] names) {
        gpuId = source.gpuId;
        lines = source.lines; outlines = source.outlines; points = source.points;
        water = source.water; polygons = source.polygons; roads = source.roads;
        labels = source.labels; places = names; unmatchedRoads = source.unmatchedRoads;
        crosswalks = source.crosswalks; surfaces = source.surfaces; lanes = source.lanes;
        buildings = source.buildings;
        terrainBuildings = source.terrainBuildings;
        has3d = source.has3d; detailSkipped = source.detailSkipped;
        token3d = source.token3d; cpu3dReleased = source.cpu3dReleased; terrainReleased = source.terrainReleased;
        trees = source.trees;
        detailed = source.detailed;
        ground = source.ground;
        sourceVersion = source.sourceVersion;
        paint = source.paint; paintDemand = source.paintDemand;
        placeSourcesComplete = source.placeSourcesComplete;
        pointPath = source.pointPath;
        gpuPrepared = source.gpuPrepared;
    }

    // Purpose (Claude 2026-12-07, OOM fix): flat-map copy / 3D re-attach that keep this tile's gpuId and shared paths,
    // so switching Map <-> 3D never re-uploads the flat geometry (tile loading stays fast).
    // Invocation: TileStore (UI thread for without3d on mode change / publication; tile worker for with3dFrom).
    NativeMapGeometry without3d() {
        if (!has3d) return this;
        NativeMapGeometry copy = new NativeMapGeometry(this, places);
        copy.detailed = DetailedSurface.EMPTY; copy.terrainBuildings = new byte[0]; copy.has3d = false;
        copy.cpu3dReleased = false; copy.terrainReleased = false;
        return copy;
    }
    NativeMapGeometry with3dFrom(NativeMapGeometry full) {
        NativeMapGeometry copy = new NativeMapGeometry(this, places);
        copy.detailed = full.detailed; copy.terrainBuildings = full.terrainBuildings; copy.has3d = true;
        copy.detailSkipped = full.detailSkipped;
        copy.trees = full.trees;   // a Map-mode base lacks the finer tree tiles (Map-mode load fix); 3D takes the full set
        copy.token3d = new Object(); copy.cpu3dReleased = false; copy.terrainReleased = false;
        return copy;
    }
    /** Light copy after the GPU holds this tile's 3D layers: same gpuId/token3d, no terrain mesh or detailed vertices. */
    NativeMapGeometry released3dCopy() {
        NativeMapGeometry copy = new NativeMapGeometry(this, places);
        copy.terrainReleased = hasTerrainMesh();
        copy.terrainBuildings = new byte[0];
        copy.detailed = DetailedSurface.withoutVertices(detailed);
        copy.cpu3dReleased = true;
        return copy;
    }
    /** Bytes of the 3D-only layers (terrain building mesh + detailed surfaces); 0 for a flat-only copy. */
    long bytes3d() {
        long total = terrainBuildings.length;
        for (DetailedSurface group : detailed) total += group.vertices.length + 128L + group.attrs.size() * 64L;
        return total;
    }
    static void skipFully(java.io.DataInputStream in, long n) throws IOException {
        long left = n;
        while (left > 0) {
            int step = in.skipBytes((int) Math.min(left, 1 << 20));
            if (step <= 0) throw new java.io.EOFException("Truncated decoded tile");
            left -= step;
        }
    }

    NativeMapGeometry withPlaceCompletion(boolean complete) {
        NativeMapGeometry copy = new NativeMapGeometry(this, places);
        copy.placeSourcesComplete = complete;
        return copy;
    }

    /** This tile's base geometry with style-20 roads and all names from both tiles of the same key. */
    NativeMapGeometry withRoads(NativeMapGeometry roadTile) {
        RoadLabel[] joined = java.util.Arrays.copyOf(labels, labels.length + roadTile.labels.length);
        System.arraycopy(roadTile.labels, 0, joined, labels.length, roadTile.labels.length);
        return keepTrees(new NativeMapGeometry(lines, outlines, points, water, polygons, roadTile.roads, joined, places, roadTile.unmatchedRoads, crosswalks, surfaces,
                lanes, buildings), trees, detailed);
    }

    /** This tile with the crosswalks of another tile (the style-58 street-surface tile of the same key). */
    private static void place(float[] xy, float scale, float offX, float offY) {
        if (scale == 1f && offX == 0f && offY == 0f) return;
        for (int i = 0; i + 1 < xy.length; i += 2) { xy[i] = xy[i] * scale + offX; xy[i + 1] = xy[i + 1] * scale + offY; }
    }

    /** This tile plus ONLY the lane markings (flat lane lines + 3D lane strips) and crosswalks (flat + 3D 100=11 records)
     *  of finer style-58 tiles already placed in this tile's units (read(..., scale, off)). Null parts add nothing; every
     *  other layer stays this tile's own. Ported from 21c2485 (lanes) + crosswalks (Claude 2026-12-08: Apple's z14
     *  style-58 tiles carry neither; user: "there should definitely be more"). */
    NativeMapGeometry withLanes(NativeMapGeometry[] parts) {
        java.util.ArrayList<LaneGroup> ln = new java.util.ArrayList<>(java.util.Arrays.asList(lanes));
        java.util.ArrayList<Crosswalk> cw = new java.util.ArrayList<>(java.util.Arrays.asList(crosswalks));
        java.util.ArrayList<DetailedSurface> det = new java.util.ArrayList<>(java.util.Arrays.asList(detailed));
        boolean incomplete = lanesIncomplete;
        java.util.ArrayList<GroundPaint> glyphs = new java.util.ArrayList<>(java.util.Arrays.asList(paint));
        for (NativeMapGeometry part : parts) {
            if (part == null) continue;
            ln.addAll(java.util.Arrays.asList(part.lanes));
            cw.addAll(java.util.Arrays.asList(part.crosswalks));
            glyphs.addAll(java.util.Arrays.asList(part.paint));
            for (DetailedSurface d : part.detailed) if (d.lane || Integer.valueOf(11).equals(d.attrs.get(100))) det.add(d);
            incomplete |= part.lanesIncomplete;
        }
        NativeMapGeometry next = keepTrees(new NativeMapGeometry(lines, outlines, points, water, polygons, roads, labels, places,
                unmatchedRoads, cw.toArray(new Crosswalk[0]), surfaces, ln.toArray(new LaneGroup[0]), buildings),
                trees, det.toArray(DetailedSurface.EMPTY));
        next.lanesIncomplete = incomplete;
        next.paint = glyphs.toArray(GroundPaint.EMPTY);
        return next;
    }

    // Purpose: release a fine child's non-paint geometry before joining sibling jobs.
    // Invocation: NativeTileClient child worker, before Future publication. Contract:
    // retains only lane/crosswalk/glyph data; trees, buildings and other surfaces remain
    // owned by the unchanged base path. Verification: child memory accounting test.
    NativeMapGeometry onlyPaint() {
        java.util.ArrayList<DetailedSurface> records = new java.util.ArrayList<>();
        for (DetailedSurface d : detailed) if (d.lane || Integer.valueOf(11).equals(d.attrs.get(100))) records.add(d);
        NativeMapGeometry g = new NativeMapGeometry(new TilePath(), new TilePath(), new float[0], new TilePath(),
                new PolygonGroup[0], new RoadGroup[0], new RoadLabel[0], new PlaceLabel[0], 0,
                crosswalks, new SurfaceGroup[0], lanes, NO_BUILDINGS);
        g.detailed = records.toArray(DetailedSurface.EMPTY); g.paint = paint;
        g.has3d = has3d; g.lanesIncomplete = lanesIncomplete; return g;
    }

    NativeMapGeometry withSurface(NativeMapGeometry surfaceTile) {
        // iOS trees are placed by the same style-58 tag-100 chapter as the street surface (NXYP/9), so they come along.
        NativeMapGeometry next = keepTrees(new NativeMapGeometry(lines, outlines, points, water, polygons, roads, labels, places, unmatchedRoads, surfaceTile.crosswalks,
                surfaceTile.surfaces, surfaceTile.lanes, buildings), surfaceTile.trees, surfaceTile.detailed);
        next.ground = surfaceTile.ground;   // the ground raster belongs to the same style-58 tile as the PINETerrain mesh
        next.paint = surfaceTile.paint;
        return next;
    }

    /** This tile with Apple 3D building triangles (decoded from the style-73 tiles covering it). */
    NativeMapGeometry withBuildings(byte[] mesh) {
        return keepTrees(new NativeMapGeometry(lines, outlines, points, water, polygons, roads, labels, places, unmatchedRoads, crosswalks, surfaces, lanes,
                mesh == null ? NO_BUILDINGS : mesh), trees, detailed);
    }

    // Purpose: append same-tile labels that need no cross-tile merge (OSM house numbers, OsmHouseNumbers).
    // Invocation: NativeTileClient.enrichPlaces on the place worker; extra uses this tile's XY-up units.
    // Contract: O(n) concatenation (withParentPlaces' pairwise de-dup would cost ~n^2 for ~6k numbers);
    // the source tile has one point per address, so no duplicates exist to merge. Empty input returns this.
    NativeMapGeometry withExtraPlaces(PlaceLabel[] extra) {
        if (extra == null || extra.length == 0) return this;
        BuildingFootprints.assignNumberRoom(buildings, extra);
        PlaceLabel[] joined = java.util.Arrays.copyOf(places, places.length + extra.length);
        System.arraycopy(extra, 0, joined, places.length, extra.length);
        return new NativeMapGeometry(this, joined);
    }

    // Purpose: overzoom earlier Apple place points into a finer geometry tile without rescaling its roads.
    // Invocation: NativeTileClient fetches each available lower-zoom style-1 ancestor on a tile worker.
    // Contract: XY-up parent point -> XY-up child point; half-open tile bounds assign a point once;
    // same-class/name nearby anchors merge like an open-source cross-tile symbol identity.
    // Visual: eligible settlement names remain at their world position when finer tiles omit them.
    // Verification: original Hoboken z12 parent -> z14/4822/6158 host coordinate case; phone pending.
    NativeMapGeometry withParentPlaces(PlaceLabel[] source, TileKey parent, TileKey child) {
        int scale = 1 << (child.z - parent.z);
        int column = child.x - parent.x * scale, row = child.y - parent.y * scale;
        java.util.ArrayList<PlaceLabel> joined = new java.util.ArrayList<>(java.util.Arrays.asList(places));
        for (PlaceLabel place : source) {
            if (place.maxZoom() <= child.z) continue;
            double x = place.x * scale - column;
            double y = place.y * scale - (scale - 1 - row);
            if (x < 0d || x >= 1d || y < 0d || y >= 1d) continue;
            boolean duplicate = false;
            for (PlaceLabel prior : joined)
                if (prior.type == place.type && prior.text.equalsIgnoreCase(place.text)
                        && (place.type == 190 ? prior.x == (float) x && prior.y == (float) y
                                : Math.hypot(prior.x - x, prior.y - y) < 0.02d)) { duplicate = true; break; }
            if (!duplicate) joined.add(new PlaceLabel(place.text, (float) x, (float) y,
                    place.type, place.rank, place.minZoom));
        }
        if (joined.size() == places.length) return this;
        return new NativeMapGeometry(this, joined.toArray(new PlaceLabel[0]));
    }

    // DBG/decode (Claude 2026-12-07, tile-load debugging, REMOVE after diagnosis): per-section Java parse nanos of read(),
    // accumulated per worker thread; NativeTileClient.fetchGeometry appends them to its auto-uploaded "tile" trace line.
    // Sections: 0 layers 1 water 2 roads 3 surfaces 4 polygons 5 roadLabels 6 places 7 trees 8 detailed 9 elevations 10 build.
    static final ThreadLocal<long[]> DBG_DECODE = ThreadLocal.withInitial(() -> new long[11]);   // DBG/decode
    private static long dbgLap(long[] dbg, int section, long since) {   // DBG/decode
        long now = System.nanoTime(); dbg[section] += now - since; return now;   // DBG/decode
    }   // DBG/decode
    public static NativeMapGeometry read(InputStream stream, IosRoadStyles styles) throws IOException {
        return read(stream, styles, true);
    }
    /** keep3d=false (Claude 2026-12-07, Map-mode tile load): the 3D street-surface section is skipped, not built, and the
     *  result is marked flat (has3d=false); 3D mode re-reads the tile in full. */
    public static NativeMapGeometry read(InputStream stream, IosRoadStyles styles, boolean keep3d) throws IOException {
        return read(stream, styles, keep3d, keep3d);
    }
    /** keepDetail=false with keep3d=true (Claude 2026-12-08, user: far less ground shape from high up): a 3D tile whose
     *  level is only shown zoomed out skips the detailed street-surface section (kerbs, sidewalks, rounded corners);
     *  the rest of its 3D data (ground raster, trees in the tile itself) stays. */
    public static NativeMapGeometry read(InputStream stream, IosRoadStyles styles, boolean keep3d, boolean keepDetail) throws IOException {
        return read(stream, styles, keep3d, keepDetail, null);
    }
    /** laneCtx (2026-12-08, lane dashes): the tile's zoom + metres per unit; null = lanes stay solid (old behaviour). */
    public static NativeMapGeometry read(InputStream stream, IosRoadStyles styles, boolean keep3d, boolean keepDetail,
                                         LaneDash.Context laneCtx) throws IOException {
        return read(stream, styles, keep3d, keepDetail, laneCtx, 1f, 0f, 0f);
    }
    /** scale/offX/offY (ported from 21c2485, Claude 2026-12-07/08): read a finer style-58 tile already placed inside the
     *  map tile that shows it: lane strips, crosswalks and every detailed record (tile units, y up) map
     *  x' = x*scale+offX, y' = y*scale+offY, z' = z*scale. Callers take only lanes + crosswalks from such a tile. */
    public static NativeMapGeometry read(InputStream stream, IosRoadStyles styles, boolean keep3d, boolean keepDetail,
                                         LaneDash.Context laneCtx, float scale, float offX, float offY) throws IOException {
        DataInputStream input = new DataInputStream(stream);
        long[] dbg = DBG_DECODE.get(); long dbgT = System.nanoTime();   // DBG/decode
        int version;
        if (input.readInt() != 0x4e585950 || ((version = input.readInt()) < 1 || version > 14)
                || input.readInt() != 3) {
            throw new IOException("Unsupported map geometry");
        }
        TilePath[] paths = new TilePath[3];
        float[] points = null;
        int[] polygonCounts = new int[0];
        float[] polygonXy = new float[0];
        int[] lineCounts = new int[0];
        float[] lineXy = new float[0];
        for (int layer = 0; layer < 3; layer++) {
            int shapeCount = input.readInt();
            int vertexCount = input.readInt();
            if (shapeCount < 0 || vertexCount < 0 || shapeCount >= (1 << 20)
                    || vertexCount >= (1 << 20)) {
                throw new IOException("Invalid map geometry count");
            }
            int[] counts = new int[shapeCount];
            long covered = 0;
            for (int i = 0; i < shapeCount; i++) {
                int start = input.readInt();
                int count = input.readInt();
                if (start != covered || count < 1 || covered + count > vertexCount) {
                    throw new IOException("Invalid map shape range");
                }
                counts[i] = count;
                covered += count;
            }
            if (covered != vertexCount) {
                throw new IOException("Incomplete map geometry");
            }
            float[] xy = readFloats(input, vertexCount * 2);
            for (int i = 0; i < xy.length; i++) {
                if (!Float.isFinite(xy[i])) {
                    throw new IOException("Non-finite map coordinate");
                }
            }
            TilePath path = new TilePath();
            int cursor = 0;
            for (int count : counts) {
                path.moveTo(xy[cursor * 2], xy[cursor * 2 + 1]);
                for (int i = 1; i < count; i++) {
                    path.lineTo(xy[(cursor + i) * 2], xy[(cursor + i) * 2 + 1]);
                }
                cursor += count;
            }
            paths[layer] = path;
            if (layer == 0) points = xy;
            if (layer == 1) { lineCounts = counts; lineXy = xy; }
            if (layer == 2) { polygonCounts = counts; polygonXy = xy; }
        }
        dbgT = dbgLap(dbg, 0, dbgT);   // DBG/decode
        // NXYP/2 trailer: (attr3, attr71) per polygon shape; water shapes become closed fill rings.
        // All 845 shapes of the real z12/1205/1539 tile wind the same way (no hole rings), so each
        // shape is filled on its own with the default winding rule.
        TilePath water = new TilePath();
        // Every C++ stream since NXYP/2 carries this trailer (tile_wire.cpp writes it unconditionally), so it is read for
        // version >= 2 (Claude 2026-11-30: was "== 2", which misaligned every NXYP/3+ stream).
        if (version >= 2) {
            if (input.readInt() != polygonCounts.length) throw new IOException("Polygon attribute count mismatch");
            int cursor = 0;
            for (int count : polygonCounts) {
                int attr3 = input.readInt();
                input.readInt(); // attr71 (land cover) - meaning not yet established, not drawn
                if (attr3 == ATTR3_WATER && count > 2) {
                    water.moveTo(polygonXy[cursor * 2], polygonXy[cursor * 2 + 1]);
                    for (int i = 1; i < count; i++) {
                        water.lineTo(polygonXy[(cursor + i) * 2], polygonXy[(cursor + i) * 2 + 1]);
                    }
                    water.close();
                }
                cursor += count;
            }
        }
        dbgT = dbgLap(dbg, 1, dbgT);   // DBG/decode
        // NXYP/3 trailer: per line shape its cumulative attributes; matched to an Apple style here on the
        // tile worker (never on the UI thread). Distinct attribute sets keep their conditional colors.
        Map<String, RoadGroup> groups = new LinkedHashMap<>();
        // Purpose: carry each feature's label style bounds from road attributes to the later NXYP/7 trailer.
        // Invocation: worker decode; shared immutable bounds per attribute set, no GL-time style matching.
        // Contract: all shapes of a source feature have identical cumulative attrs; missing style hides text.
        // Verification: real VMP4 shape ranges and native PID91/123/120 interval; phone UI unverified.
        float[][] lineLabelBounds = new float[lineCounts.length][];
        RoadGroup[] lineLabelGroups = new RoadGroup[lineCounts.length];
        int unmatched = 0;
        if (version >= 3) {
            if (input.readInt() != lineCounts.length) throw new IOException("Road attribute count mismatch");
            Map<String, Integer> cache = new HashMap<>();
            Map<String, float[]> labelCache = new HashMap<>();
            int cursor = 0, shapeIndex = 0;
            for (int count : lineCounts) {
                int pairs = input.readInt();
                if (pairs < 0 || pairs > 32) throw new IOException("Invalid road attribute count");
                Map<Integer, Integer> attrs = new TreeMap<>();
                for (int k = 0; k < pairs; k++) attrs.put(input.readInt(), input.readInt());
                for (int[] client : IosRoadStyles.CLIENT) attrs.put(client[0], client[1]);
                String key = attrs.toString();
                Integer style = cache.get(key);
                if (style == null) { style = styles.match(attrs); cache.put(key, style); }
                float[] bounds = labelCache.get(key);
                if (bounds == null) { bounds = styles.labelBounds(style, attrs); labelCache.put(key, bounds); }
                lineLabelBounds[shapeIndex++] = bounds;
                if (style < 0) unmatched++;
                else if (count > 1) {
                    RoadGroup group = groups.get(key);
                    if (group == null) { group = new RoadGroup(style, attrs, styles); groups.put(key, group); }
                    lineLabelGroups[shapeIndex - 1] = group;
                    group.path.moveTo(lineXy[cursor * 2], lineXy[cursor * 2 + 1]);
                    for (int i = 1; i < count; i++) {
                        group.path.lineTo(lineXy[(cursor + i) * 2], lineXy[(cursor + i) * 2 + 1]);
                    }
                }
                cursor += count;
            }
        }
        dbgT = dbgLap(dbg, 2, dbgT);   // DBG/decode
        // NXYP/4 trailer: street-surface meshes. PINECrosswalk ({100:11}) keeps its stripe mapping; every other mesh is
        // matched to its Apple style (same matching graph as roads) and grouped by its full attributes.
        java.util.List<Crosswalk> crosswalks = new java.util.ArrayList<>();
        Map<String, SurfaceGroup> surfaceGroups = new LinkedHashMap<>();
        Map<String, Integer> surfaceCache = new HashMap<>();
        Map<Object, LaneGroup> laneGroups = new LinkedHashMap<>();
        Map<Long, double[]> laneDistance = new HashMap<>();   // lane dashes: one running distance per material (native V)
        boolean lanesIncomplete = false;
        if (version >= 4) {
            int meshes = input.readInt();
            if (meshes < 0 || meshes > (1 << 16)) throw new IOException("Invalid surface mesh count");
            for (int m = 0; m < meshes; m++) {
                int pairs = input.readInt();
                if (pairs < 0 || pairs > 32) throw new IOException("Invalid surface attribute count");
                boolean crosswalk = false;
                Map<Integer, Integer> attrs = new TreeMap<>();
                for (int k = 0; k < pairs; k++) {
                    int key = input.readInt(), value = input.readInt();
                    attrs.put(key, value);
                    if (key == 100 && value == 11) crosswalk = true;
                }
                // NXYP/13: the mesh's bound DvMt material (lane_marking texture for lane meshes).
                long materialId = version >= 13 ? ((input.readInt() & 0xffffffffL) << 32) | (input.readInt() & 0xffffffffL) : 0;
                Crosswalk c = new Crosswalk();
                c.mapped = input.readInt() == 1;
                c.originX = input.readFloat(); c.originY = input.readFloat(); c.dirX = input.readFloat(); c.dirY = input.readFloat();
                c.originX = c.originX * scale + offX; c.originY = c.originY * scale + offY; c.dirX *= scale; c.dirY *= scale;
                int floats = input.readInt();
                if (floats < 0 || floats % 6 != 0 || floats > (1 << 22)) throw new IOException("Invalid surface triangle count");
                float[] t = readFloats(input, floats);
                place(t, scale, offX, offY);
                int strips = version >= 5 ? input.readInt() : 0;
                if (strips < 0 || strips > (1 << 20)) throw new IOException("Invalid lane strip count");
                if (strips > 0) {
                    Integer markColor = LANE_COLORS.get(attrs.get(101));
                    for (int[] client : IosRoadStyles.CLIENT) attrs.put(client[0], client[1]);
                    String key = attrs.toString();
                    Integer style = surfaceCache.get(key);
                    if (style == null) { style = styles.match(attrs); surfaceCache.put(key, style); }
                    LaneGroup lane = null;
                    if (style >= 0 && markColor != null) {
                        int laneKey = style * 16 + attrs.get(101);
                        lane = laneGroups.get(laneKey);
                        if (lane == null) { lane = new LaneGroup(style, markColor); laneGroups.put(laneKey, lane); }
                    }
                    // Lane dashes (2026-12-08): with the material's pattern, each strip is cut into its lit pieces per stripe
                    // (LaneDash), one LaneGroup per stripe at the material's width; without it the strip stays solid.
                    LaneDash.Pattern pattern = lane != null && laneCtx != null && materialId != 0
                            ? TreeAssets.INSTANCE.lanePattern(materialId, laneCtx.zoom) : null;
                    if (lane != null && laneCtx != null && materialId != 0 && pattern == null) lanesIncomplete = true;
                    LaneGroup[] stripeGroups = null;
                    java.util.List<java.util.List<float[]>> pieces = null;
                    double[] acc = null;
                    if (pattern != null) {
                        stripeGroups = new LaneGroup[pattern.stripes()];
                        pieces = new java.util.ArrayList<>();
                        for (int st = 0; st < stripeGroups.length; st++) {
                            String dashKey = style + ":" + markColor + ":" + Long.toHexString(materialId) + ":" + st;
                            LaneGroup sg = laneGroups.get(dashKey);
                            if (sg == null) {
                                sg = new LaneGroup(style, markColor, pattern.width[st] * pattern.widthM);
                                sg.materialId = materialId;
                                laneGroups.put(dashKey, sg);
                            }
                            stripeGroups[st] = sg;
                            pieces.add(new java.util.ArrayList<>());
                        }
                        acc = laneDistance.computeIfAbsent(materialId, k -> new double[1]);
                    }
                    for (int s = 0; s < strips; s++) {
                        int n = input.readInt();
                        if (n < 0 || n % 2 != 0 || n > (1 << 22)) throw new IOException("Invalid lane strip size");
                        float[] xy = readFloats(input, n);
                        if (lane == null || n < 4) continue;   // no Apple style / colour: not drawn
                        if (pattern == null) {
                            place(xy, scale, offX, offY);
                            lane.path.moveTo(xy[0], xy[1]);
                            for (int i = 2; i < n; i += 2) lane.path.lineTo(xy[i], xy[i + 1]);
                            continue;
                        }
                        for (java.util.List<float[]> list : pieces) list.clear();
                        LaneDash.split(xy, 2, laneCtx.metresPerUnit, pattern, acc, pieces);
                        for (int st = 0; st < stripeGroups.length; st++) {
                            for (float[] piece : pieces.get(st)) {
                                if (piece.length < 4) continue;
                                place(piece, scale, offX, offY);
                                stripeGroups[st].path.moveTo(piece[0], piece[1]);
                                for (int i = 2; i < piece.length; i += 2) stripeGroups[st].path.lineTo(piece[i], piece[i + 1]);
                            }
                        }
                    }
                    continue;
                }
                if (!crosswalk) {
                    for (int[] client : IosRoadStyles.CLIENT) attrs.put(client[0], client[1]);
                    String key = attrs.toString();
                    Integer style = surfaceCache.get(key);
                    if (style == null) { style = styles.match(attrs); surfaceCache.put(key, style); }
                    if (style < 0) continue;                      // no Apple style (e.g. {100:23}, {100:24}): not drawn
                    SurfaceGroup group = surfaceGroups.get(key);
                    if (group == null) {
                        group = new SurfaceGroup(style, styles.order(style, 18), attrs, styles);
                        surfaceGroups.put(key, group);
                    }
                    for (int i = 0; i < floats; i += 6) {
                        group.path.moveTo(t[i], t[i + 1]); group.path.lineTo(t[i + 2], t[i + 3]);
                        group.path.lineTo(t[i + 4], t[i + 5]); group.path.close();
                    }
                    continue;
                }
                for (int i = 0; i < floats; i += 6) {
                    c.path.moveTo(t[i], t[i + 1]); c.path.lineTo(t[i + 2], t[i + 3]); c.path.lineTo(t[i + 4], t[i + 5]); c.path.close();
                }
                crosswalks.add(c);
            }
        }
        dbgT = dbgLap(dbg, 3, dbgT);   // DBG/decode
        // Purpose: preserve every tag-32 feature attribute for Apple conditional polygon colors.
        // Invocation: NXYP/6 trailer after all preexisting road/surface/lane fields.
        // Contract: bounded pair counts, style matching and color variants stay on the tile worker.
        // Visual: matched landcover fills precede water; the current-colors branch does not draw them.
        // Verification: compare all real VMP4 polygon attrs with this trailer; device pending.
        Map<String, PolygonGroup> polygonGroups = new LinkedHashMap<>();
        if (version >= 6) {
            if (input.readInt() != polygonCounts.length) throw new IOException("Polygon style count mismatch");
            int cursor = 0;
            for (int count : polygonCounts) {
                Map<Integer, Integer> attrs = readAttrs(input, 32);
                Integer type = attrs.get(3);
                if (count > 2 && (type == null || type != ATTR3_WATER)) {
                    for (int[] client : IosRoadStyles.CLIENT) attrs.put(client[0], client[1]);
                    int style = styles.match(attrs);
                    if (style >= 0) {
                        String key = attrs.toString();
                        PolygonGroup group = polygonGroups.get(key);
                        if (group == null) {
                            group = new PolygonGroup(style, attrs, styles);
                            polygonGroups.put(key, group);
                        }
                        group.path.moveTo(polygonXy[cursor * 2], polygonXy[cursor * 2 + 1]);
                        for (int i = 1; i < count; i++)
                            group.path.lineTo(polygonXy[(cursor + i) * 2], polygonXy[(cursor + i) * 2 + 1]);
                        group.path.close();
                    }
                }
                cursor += count;
            }
        }
        dbgT = dbgLap(dbg, 4, dbgT);   // DBG/decode
        // Purpose: resolve every NXYP/7 label onto the longest source line shape, once on the tile worker.
        // Invocation: after all prior trailers; withRoads later joins base and style-20 names.
        // Contract: preserve native style bounds and valid offset-zero text; reject malformed UTF-8/ranges; locale 0 is the
        // observed standard-map label. Other locales remain in wire data but are not duplicated on screen.
        // Visual: real street words appear on their source roads, subject to provisional placement.
        // Verification: compare the real z12/z15 decoded names and NMG5 cache; device pending.
        java.util.List<RoadLabel> labelList = new java.util.ArrayList<>();
        if (version >= 7) {
            int n = input.readInt();
            if (n < 0 || n > (1 << 16)) throw new IOException("Invalid road label count");
            int[] starts = new int[lineCounts.length];
            for (int i = 1; i < starts.length; i++) starts[i] = starts[i - 1] + lineCounts[i - 1];
            for (int i = 0; i < n; i++) {
                int first = input.readInt(), shapes = input.readInt(), locale = input.readInt(), bytes = input.readInt();
                if (first < 0 || shapes < 1 || (long) first + shapes > lineCounts.length || bytes < 0 || bytes > 4096)
                    throw new IOException("Invalid road label record");
                byte[] raw = new byte[bytes]; input.readFully(raw);
                String text;
                try {
                    text = StandardCharsets.UTF_8.newDecoder().onMalformedInput(CodingErrorAction.REPORT)
                            .onUnmappableCharacter(CodingErrorAction.REPORT).decode(ByteBuffer.wrap(raw)).toString();
                } catch (CharacterCodingException bad) { throw new IOException("Invalid road label UTF-8", bad); }
                if (locale != 0 || text.isEmpty()) continue;
                RoadLabel label = roadAnchor(text, first, shapes, starts, lineCounts, lineXy, lineLabelBounds[first], lineLabelGroups[first]);
                if (label != null) labelList.add(label);
            }
        }
        dbgT = dbgLap(dbg, 5, dbgT);   // DBG/decode
        java.util.List<PlaceLabel> placeList = new java.util.ArrayList<>();
        if (version >= 8) {
            int n = input.readInt();
            if (n < 0 || n > (1 << 16)) throw new IOException("Invalid place label count");
            for (int i = 0; i < n; i++) {
                float x = input.readFloat(), y = input.readFloat();
                int type = input.readInt(), rank = input.readInt(), minZoom = input.readInt();
                int locale = input.readInt(), bytes = input.readInt();
                if (!Float.isFinite(x) || !Float.isFinite(y) || (type != 2 && type != 3 && type != 187 && type != 190)
                        || rank < 0 || rank > 100 || minZoom < 0 || minZoom > 30 || bytes < 0 || bytes > 4096)
                    throw new IOException("Invalid place label record");
                byte[] raw = new byte[bytes]; input.readFully(raw);
                String text;
                try {
                    text = StandardCharsets.UTF_8.newDecoder().onMalformedInput(CodingErrorAction.REPORT)
                            .onUnmappableCharacter(CodingErrorAction.REPORT).decode(ByteBuffer.wrap(raw)).toString();
                } catch (CharacterCodingException bad) { throw new IOException("Invalid place label UTF-8", bad); }
                // Source building numbers retain their exact text/anchor; ordinary point-label policy starts at z16.
                if (locale == 0 && !text.isEmpty())
                    placeList.add(new PlaceLabel(text, x, y, type, rank, type == 190 ? Math.max(16, minZoom) : minZoom));
            }
        }
        dbgT = dbgLap(dbg, 6, dbgT);   // DBG/decode
        TreeInstances trees = version >= 9 ? TreeInstances.readWire(input) : TreeInstances.EMPTY;
        dbgT = dbgLap(dbg, 7, dbgT);   // DBG/decode
        DetailedSurface[] detailed = DetailedSurface.EMPTY;
        float[][] paintGround = new float[1][];
        if (version >= 10) {
            boolean[] detailIncomplete = {false};
            if (keep3d && keepDetail || version >= 14 && laneCtx != null && laneCtx.zoom >= 17)
                detailed = DetailedSurface.readWire(input, styles, version, laneCtx, detailIncomplete, paintGround, keep3d && keepDetail);
            else DetailedSurface.skipWire(input, version);
            lanesIncomplete |= detailIncomplete[0];
            if (scale != 1f || offX != 0f || offY != 0f)
                for (int i = 0; i < detailed.length; i++) detailed[i] = detailed[i].placed(scale, offX, offY);
        }
        dbgT = dbgLap(dbg, 8, dbgT);   // DBG/decode
        if (version >= 11) trees = trees.readElevations(input);
        dbgT = dbgLap(dbg, 9, dbgT);   // DBG/decode
        GroundRaster ground = version >= 12 ? GroundRaster.readWire(input) : GroundRaster.EMPTY;
        GroundPaint[] paint = version >= 14 ? GroundPaint.readWire(input, scale, offX, offY, paintGround[0], !keep3d) : GroundPaint.EMPTY;
        if (laneCtx != null) for (GroundPaint glyph : paint)
            if (TreeAssets.INSTANCE.paintMaterial(glyph.material) == null) lanesIncomplete = true;
        if (input.read() != -1) throw new IOException("Trailing map geometry data");
        NativeMapGeometry result = new NativeMapGeometry(paths[1], paths[2], points, water,
                polygonGroups.values().toArray(new PolygonGroup[0]),
                groups.values().toArray(new RoadGroup[0]), labelList.toArray(new RoadLabel[0]),
                placeList.toArray(new PlaceLabel[0]),
                unmatched, crosswalks.toArray(new Crosswalk[0]),
                sortedSurfaces(surfaceGroups), laneGroups.values().toArray(new LaneGroup[0]), NO_BUILDINGS);
        result.trees = trees;
        result.detailed = detailed;
        result.has3d = keep3d;
        result.lanesIncomplete = lanesIncomplete;
        dbgLap(dbg, 10, dbgT);   // DBG/decode
        result.ground = ground;
        result.paint = paint;
        return result;
    }

    private static RoadLabel roadAnchor(String text, int first, int shapes, int[] starts, int[] counts, float[] xy,
                                       float[] bounds, RoadGroup group) {
        if (bounds == null) return null;
        int best = -1;
        double longest = 0;
        for (int shape = first; shape < first + shapes; shape++) {
            double length = 0;
            int start = starts[shape];
            for (int j = 1; j < counts[shape]; j++) {
                double dx = xy[(start + j) * 2] - xy[(start + j - 1) * 2];
                double dy = xy[(start + j) * 2 + 1] - xy[(start + j - 1) * 2 + 1];
                length += Math.hypot(dx, dy);
            }
            if (length > longest) { longest = length; best = shape; }
        }
        if (best < 0) return null;
        double halfway = longest / 2, walked = 0;
        int start = starts[best];
        for (int j = 1; j < counts[best]; j++) {
            int a = (start + j - 1) * 2, b = a + 2;
            float dx = xy[b] - xy[a], dy = xy[b + 1] - xy[a + 1];
            double segment = Math.hypot(dx, dy);
            if (segment == 0) continue;
            if (walked + segment >= halfway || j == counts[best] - 1) {
                float fraction = (float) Math.min(1, Math.max(0, (halfway - walked) / segment));
                return new RoadLabel(text, xy[a] + dx * fraction, xy[a + 1] + dy * fraction,
                        dx, dy, bounds[0], bounds[1], group == null ? null : group.labelStyle,
                        java.util.Arrays.copyOfRange(xy, start * 2, (start + counts[best]) * 2), j - 1);
            }
            walked += segment;
        }
        return null;
    }

    // Purpose: prepare complete composed tiles once before the UI/GL scene receives them.
    // Invocation: TileStore worker after NativeTileClient.fetch has joined all layers.
    // Contract: existing coordinates/order/styles stay intact; no GL or UI access.
    // Shared layer paths may already be prepared; preparation is idempotent by mode.
    // Verification: host Java/real-data checks; Android delivery remains unbuilt.
    void prepareGpu() {
        if (gpuPrepared) return;
        // Distance copies (TilePath.prepareWithLods, 2026-12-08) for the big flat layers: water, land, roads, surfaces.
        water.prepareWithLods(false);
        for (PolygonGroup group : polygons) group.path.prepareWithLods(false);
        for (RoadGroup group : roads) group.path.prepareWithLods(true);
        for (SurfaceGroup group : surfaces) group.path.prepareWithLods(false);
        for (LaneGroup group : lanes) group.path.prepare(true);
        for (Crosswalk group : crosswalks) group.path.prepare(false);
        for (int i = 0; i < points.length; i += 2) pointPath.moveTo(points[i], points[i + 1]);
        pointPath.prepare(true);
        gpuPrepared = true;
    }

    // Bulk big-endian float read (Claude 2026-12-01 perf): one readFully + one buffer copy instead of four
    // single-byte stream calls per float. Same byte order and values as DataInputStream.readFloat.
    // Phone trace: decode of 12/1205/1539 took 1323 ms; the s58 part alone is 7.9 MB of floats.
    private static float[] readFloats(DataInputStream input, int count) throws IOException {
        byte[] raw = new byte[Math.multiplyExact(count, 4)];
        input.readFully(raw);
        float[] out = new float[count];
        java.nio.ByteBuffer.wrap(raw).asFloatBuffer().get(out);
        return out;
    }

    // Purpose: persist prepared geometry, native label bounds and full attrs for cache reopen.
    // Invocation: NativeTileClient worker readDecoded/writeDecoded after styles are loaded.
    // Contract: CACHE_FORMAT bump rejects old layouts; all counts and style IDs are bounded on read.
    // Appearance group style/attrs are serialized explicitly: composed base-label groups may not be drawn roads.
    // Readback interns groups within a tile; no per-label 24-row appearance array is allocated.
    // Verification: source/reader order and real NXYP/7 labels checked; Android presentation remains separate.
    static final int CACHE_FORMAT = 24;   // 24: paint XYZUV/reference records and lane material identity
    // was 21   // 21 (2026-12-07): ground raster cell (span/col/row) for rasters borrowed from an ancestor.
    // was 20   // 20 (2026-12-07): iOS ground material raster (GroundRaster) after terrain buildings.
    // was 19   // 19 (2026-12-05): detailed ground re-based onto the flat map (no floating).
    // was 18   // 18 (2026-12-05): native building materials, AO base and normals in 3D vertices.
    // 11: drops tiles saved without buildings after a failed building child (2026-12-04)
    // was 10:  // 10: merge of road-label polyline/anchor (main 9) + source building-number points (numbers 9)
    void writeCache(java.io.DataOutputStream out) throws IOException {
        if (!gpuPrepared) throw new IllegalStateException("Prepare before caching");
        out.writeInt(0x4e4d4731); out.writeInt(CACHE_FORMAT);
        water.writePacked(out); water.writeLods(out); pointPath.writePacked(out);
        out.writeInt(polygons.length);
        for (PolygonGroup g : polygons) { out.writeInt(g.style); writeAttrs(out, g.attrs); g.path.writePacked(out); g.path.writeLods(out); }
        out.writeInt(roads.length);
        for (RoadGroup g : roads) { out.writeInt(g.style); writeAttrs(out, g.attrs); g.path.writePacked(out); g.path.writeLods(out); }
        out.writeInt(unmatchedRoads);
        out.writeInt(surfaces.length);
        for (SurfaceGroup g : surfaces) {
            out.writeInt(g.style); out.writeInt(g.order); writeAttrs(out, g.attrs); g.path.writePacked(out); g.path.writeLods(out);
        }
        out.writeInt(lanes.length);
        for (LaneGroup g : lanes) { out.writeInt(g.style); out.writeInt(g.color); out.writeFloat(g.widthM); out.writeLong(g.materialId); g.path.writePacked(out); }
        out.writeInt(crosswalks.length);
        for (Crosswalk c : crosswalks) {
            out.writeBoolean(c.mapped); out.writeFloat(c.originX); out.writeFloat(c.originY);
            out.writeFloat(c.dirX); out.writeFloat(c.dirY); c.path.writePacked(out);
        }
        out.writeInt(buildings.length); out.write(buildings);
        out.writeInt(labels.length);
        for (RoadLabel label : labels) {
            out.writeUTF(label.text);
            out.writeFloat(label.x); out.writeFloat(label.y); out.writeFloat(label.dx); out.writeFloat(label.dy);
            out.writeFloat(label.minZoom); out.writeFloat(label.maxZoom);
            out.writeInt(label.path.length); for (float v : label.path) out.writeFloat(v); out.writeInt(label.seg);
            out.writeInt(label.group == null ? -1 : label.group.style);
            if (label.group != null) writeAttrs(out, label.group.attrs);
        }
        out.writeInt(places.length);
        for (PlaceLabel place : places) {
            out.writeUTF(place.text); out.writeFloat(place.x); out.writeFloat(place.y);
            out.writeInt(place.type); out.writeInt(place.rank); out.writeInt(place.minZoom);
        }
        trees.writeCache(out);
        DetailedSurface.writeCache(out, detailed);
        out.writeInt(terrainBuildings.length); out.write(terrainBuildings);
        ground.writeCache(out);
        GroundPaint.writeCache(out, paint);
    }
    /** keep3d=false (flat Map/Flyover modes): the 3D-only sections are skipped on disk instead of allocated. */
    static NativeMapGeometry readCache(java.io.DataInputStream in, IosRoadStyles styles, boolean keep3d) throws IOException {
        if (in.readInt() != 0x4e4d4731 || in.readInt() != CACHE_FORMAT) throw new IOException("Old decoded-tile cache");
        TilePath water = new TilePath(); water.readPacked(in); water.readLods(in);
        TilePath points = new TilePath(); points.readPacked(in);
        PolygonGroup[] polygons = new PolygonGroup[count(in)];
        for (int i = 0; i < polygons.length; i++) {
            int style = readStyle(in, styles);
            polygons[i] = new PolygonGroup(style, readAttrs(in, 40), styles);
            polygons[i].path.readPacked(in); polygons[i].path.readLods(in);
        }
        RoadGroup[] roads = new RoadGroup[count(in)];
        for (int i = 0; i < roads.length; i++) {
            int style = readStyle(in, styles);
            roads[i] = new RoadGroup(style, readAttrs(in, 40), styles);
            roads[i].path.readPacked(in); roads[i].path.readLods(in);
        }
        int unmatched = in.readInt();
        SurfaceGroup[] surfaces = new SurfaceGroup[count(in)];
        for (int i = 0; i < surfaces.length; i++) {
            int style = readStyle(in, styles), order = in.readInt();
            surfaces[i] = new SurfaceGroup(style, order, readAttrs(in, 40), styles);
            surfaces[i].path.readPacked(in); surfaces[i].path.readLods(in);
        }
        LaneGroup[] lanes = new LaneGroup[count(in)];
        for (int i = 0; i < lanes.length; i++) {
            lanes[i] = new LaneGroup(in.readInt(), in.readInt(), in.readFloat()); lanes[i].materialId = in.readLong(); lanes[i].path.readPacked(in);
        }
        Crosswalk[] crosswalks = new Crosswalk[count(in)];
        for (int i = 0; i < crosswalks.length; i++) {
            Crosswalk c = new Crosswalk();
            c.mapped = in.readBoolean(); c.originX = in.readFloat(); c.originY = in.readFloat();
            c.dirX = in.readFloat(); c.dirY = in.readFloat(); c.path.readPacked(in);
            crosswalks[i] = c;
        }
        int meshBytes = in.readInt();
        if (meshBytes < 0 || meshBytes > (64 << 20) || meshBytes % 12 != 0) throw new IOException("Bad decoded building mesh");
        byte[] buildings = meshBytes == 0 ? NO_BUILDINGS : new byte[meshBytes];
        in.readFully(buildings);
        Map<String, RoadLabelGroup> labelGroups = new HashMap<>();
        for (RoadGroup group : roads) labelGroups.put(group.style + ":" + group.attrs, group.labelStyle);
        RoadLabel[] labels = new RoadLabel[count(in)];
        for (int i = 0; i < labels.length; i++) {
            String text = in.readUTF();
            float x = in.readFloat(), y = in.readFloat(), dx = in.readFloat(), dy = in.readFloat();
            float minZoom = in.readFloat(), maxZoom = in.readFloat();
            if (text.isEmpty() || !Float.isFinite(x) || !Float.isFinite(y)
                    || !Float.isFinite(dx) || !Float.isFinite(dy) || !Float.isFinite(minZoom)
                    || !Float.isFinite(maxZoom) || minZoom < 0 || maxZoom < 0 || minZoom > 252 || maxZoom > 252)
                throw new IOException("Bad cached road label");
            int pathFloats = in.readInt();
            if (pathFloats < 4 || pathFloats > (1 << 20) || (pathFloats & 1) != 0) throw new IOException("Bad cached road label path");
            float[] path = readFloats(in, pathFloats);
            for (float v : path) if (!Float.isFinite(v)) throw new IOException("Bad cached road label path");
            int seg = in.readInt();
            if (seg < 0 || seg > pathFloats / 2 - 2) throw new IOException("Bad cached road label segment");
            int style = in.readInt(); RoadLabelGroup group = null;
            if (style != -1) {
                if (style < 0 || style >= styles.styleCount()) throw new IOException("Bad cached label appearance");
                Map<Integer, Integer> attrs = readAttrs(in, 40); String key = style + ":" + attrs;
                group = labelGroups.get(key);
                if (group == null) { group = new RoadLabelGroup(style, attrs, styles); labelGroups.put(key, group); }
            }
            labels[i] = new RoadLabel(text, x, y, dx, dy, minZoom, maxZoom, group, path, seg);
        }
        PlaceLabel[] places = new PlaceLabel[count(in)];
        for (int i = 0; i < places.length; i++) {
            String text = in.readUTF(); float x = in.readFloat(), y = in.readFloat();
            int type = in.readInt(), rank = in.readInt(), minZoom = in.readInt();
            if (text.isEmpty() || !Float.isFinite(x) || !Float.isFinite(y)
                    || (type != 2 && type != 3 && type != 187 && type != 190) || rank < 0 || rank > 100
                    || minZoom < 0 || minZoom > 30) throw new IOException("Bad cached place label");
            places[i] = new PlaceLabel(text, x, y, type, rank, minZoom);
        }
        TreeInstances trees = TreeInstances.readCache(in);
        DetailedSurface[] detailed = DetailedSurface.EMPTY;
        if (keep3d) detailed = DetailedSurface.readCache(in, styles); else DetailedSurface.skipCache(in);
        int terrainBytes = in.readInt();
        if (terrainBytes < 0 || terrainBytes > (64 << 20) || terrainBytes % 96 != 0) throw new IOException("Bad terrain building mesh");
        byte[] terrainBuildings = new byte[0];
        if (keep3d) { terrainBuildings = new byte[terrainBytes]; in.readFully(terrainBuildings); }
        else skipFully(in, terrainBytes);
        GroundRaster ground = GroundRaster.readCache(in);
        GroundPaint[] paint = GroundPaint.readCache(in);
        if (in.read() != -1) throw new IOException("Trailing decoded-tile data");
        NativeMapGeometry g = new NativeMapGeometry(new TilePath(), new TilePath(), new float[0], water,
                polygons, roads, labels, places, unmatched,
                crosswalks, surfaces, lanes, buildings);
        g.pointPath.copyPackedFrom(points);
        g.trees = trees;
        g.detailed = detailed;
        g.terrainBuildings = terrainBuildings;
        g.has3d = keep3d;
        g.ground = ground;
        g.paint = paint;
        g.gpuPrepared = true;
        return g;
    }
    private static int count(java.io.DataInputStream in) throws IOException {
        int n = in.readInt();
        if (n < 0 || n > (1 << 16)) throw new IOException("Bad decoded-tile count");
        return n;
    }
    private static int readStyle(java.io.DataInputStream in, IosRoadStyles styles) throws IOException {
        int style = in.readInt();
        if (style < 0 || style >= styles.styleCount()) throw new IOException("Bad cached style");
        return style;
    }
    // Purpose: preserve exact feature attributes without a second styling interpretation in the cache.
    // Invocation: NMG4 group write/read on the tile worker.
    // Contract: at most 40 pairs (32 native + four client attrs), duplicate keys and bad IDs fail visibly.
    // Verification: real polygon/road/surface cache round-trips; device reopen pending.
    private static void writeAttrs(java.io.DataOutputStream out, Map<Integer, Integer> attrs) throws IOException {
        out.writeInt(attrs.size());
        for (Map.Entry<Integer, Integer> entry : attrs.entrySet()) {
            out.writeInt(entry.getKey()); out.writeInt(entry.getValue());
        }
    }
    private static Map<Integer, Integer> readAttrs(java.io.DataInputStream in, int maximum) throws IOException {
        int pairs = in.readInt();
        if (pairs < 0 || pairs > maximum) throw new IOException("Invalid feature attribute count");
        Map<Integer, Integer> attrs = new TreeMap<>();
        for (int i = 0; i < pairs; i++) {
            int key = in.readInt(), value = in.readInt();
            if (attrs.put(key, value) != null) throw new IOException("Duplicate feature attribute");
        }
        return attrs;
    }

    // Bytes held by the prepared vertex arrays (TileStore sizes its LRU by this; Claude 2026-12-01).
    long byteSize() {
        long total = water.heapSize() + pointPath.byteSize() + buildings.length + terrainBuildings.length + trees.byteSize();   // footprints are transient (see requestFootprints)
        for (GroundPaint p : paint) total += p.vertices.length + 256L + p.attrs.size() * 64L;
        for (PolygonGroup group : polygons) total += group.path.heapSize();
        java.util.IdentityHashMap<RoadLabelGroup, Boolean> appearanceGroups = new java.util.IdentityHashMap<>();
        for (RoadGroup group : roads) {
            total += group.path.heapSize(); appearanceGroups.put(group.labelStyle, Boolean.TRUE);
        }
        for (SurfaceGroup group : surfaces) total += group.path.heapSize();
        for (DetailedSurface group : detailed) total += group.vertices.length + 128L + group.attrs.size() * 64L;
        for (LaneGroup group : lanes) total += group.path.byteSize();
        for (Crosswalk group : crosswalks) total += group.path.byteSize();
        for (RoadLabel label : labels) {
            total += 32L + label.text.length() * 2L;
            if (label.group != null) appearanceGroups.put(label.group, Boolean.TRUE);
        }
        // Conservative source-profile/key/map accounting, without charging shared groups per label.
        for (RoadLabelGroup group : appearanceGroups.keySet()) total += 24L * 192L + group.attrs.size() * 64L + 128L;
        for (PlaceLabel place : places) total += 20L + place.text.length() * 2L;
        return total;
    }

    // PINEMarkingColor-Base colours by material attribute 101, read from Apple's STYL (journal 2026-11-30 "Lane marker
    // colours"): 1 yellow #fffb00, 2 white #f0f0f0, 3 #0096ff, 4 #ff2600, 5 #9437ff. The lane styles' own PID92 is the
    // unresolved magenta placeholder, so the marking colour comes from this attribute.
    private static final Map<Integer, Integer> LANE_COLORS = new HashMap<>();
    static {
        LANE_COLORS.put(1, 0xfffffb00); LANE_COLORS.put(2, 0xfff0f0f0); LANE_COLORS.put(3, 0xff0096ff);
        LANE_COLORS.put(4, 0xffff2600); LANE_COLORS.put(5, 0xff9437ff);
    }

    // PID104 draw order, ascending (styles without one draw first, as order 0); ties keep tile order.
    private static SurfaceGroup[] sortedSurfaces(Map<String, SurfaceGroup> groups) {
        SurfaceGroup[] out = groups.values().toArray(new SurfaceGroup[0]);
        java.util.Arrays.sort(out, (x, y) -> Integer.compare(Math.max(0, x.order), Math.max(0, y.order)));
        return out;
    }
}
