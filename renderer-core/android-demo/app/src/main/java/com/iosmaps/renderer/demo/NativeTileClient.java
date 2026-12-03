package com.iosmaps.renderer.demo;

import android.content.res.AssetManager;
import com.google.protobuf.CodedInputStream;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.net.HttpURLConnection;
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
 * Invocation: TileStore's single worker only; no website endpoint or fallback.
 * Contract: token stays in memory, never logs or assets. Manifest selects native
 * style1/size2/scale0/requestStyle1 and its advertised zooms. A 401/403 refreshes
 * credentials once. Close disconnects the active request. 30s I/O deadlines and
 * 32MiB response ceiling bound one worker's resource use; these are host policies.
 * Verification: matching request fetched adjacent z12/1206/1539 HTTP200; JNI and
 * Android transport have not been executed. Curve tiles fail until LOD is ported.
 * Roads (Claude 2026-11-30): the style-1 tileset carries almost no streets; streets are the
 * style-20 VECTOR_ROADS tileset (manifest, same token, its own version + HMAC). fetch() decodes
 * both tiles of a key and keeps style-1 polygons/water with the style-20 roads, each road matched
 * to its Apple style by IosRoadStyles. Box-side: python fetch_tile.py got s20 z15/9647/12320 HTTP200
 * (320 roads); this Java path is compile-only.
 */
public final class NativeTileClient {
    private static final String MANIFEST = "https://gspe35-ssl.ls.apple.com/geo_manifest/dynamic/config?application=geod&application_version=1&country_code=US&hardware=iPhone17,1&os=ios&os_build=24B156&os_version=27.2.1";
    private static final int MAX_RESPONSE = 32 * 1024 * 1024;
    // Parallel loading (Claude 2026-12-01): TileStore now runs several fetch() calls at once, so every
    // in-flight connection is tracked (close() disconnects all) and credentials are volatile, replaced
    // under one lock by refresh(); a 401/403 refreshes at most once per credential generation.
    private final java.util.Set<HttpURLConnection> active = java.util.concurrent.ConcurrentHashMap.newKeySet();
    private volatile boolean closed;
    private volatile int[] levels = {12};
    private volatile String base;
    private volatile String version;
    private volatile String authorization;
    private volatile Tileset roads;
    /** Style-58 VECTOR_SPR_MERCATOR "PINE" street surface (crosswalks), Claude 2026-11-30. */
    private volatile Tileset surface;
    /** Style-73 BUILDINGS_V2 (Apple 3D buildings, chapter 142), zooms 12-15 (Claude 2026-12-01). */
    private volatile Tileset buildings;
    private volatile int generation;
    private volatile String diagnosticToken;
    private volatile String diagnosticManifest = "none";
    private final java.util.concurrent.atomic.AtomicInteger diagnosticRequests = new java.util.concurrent.atomic.AtomicInteger();
    private final java.util.concurrent.atomic.AtomicInteger diagnosticFailures = new java.util.concurrent.atomic.AtomicInteger();
    private final java.util.concurrent.atomic.AtomicInteger diagnosticSuccesses = new java.util.concurrent.atomic.AtomicInteger();
    // Error-preview only: one daemon, at most one short-lived cancellation per sampled rejection.
    // Android's connected stream may retain its original read timeout; disconnect cancels that stream.
    private static final java.util.Timer DIAGNOSTIC_DEADLINES = new java.util.Timer("tile-diag-deadline", true);
    private static final long DIAGNOSTIC_PREVIEW_MS = 100; // diagnostics must not occupy a worker for a 30s body timeout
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
    private static native byte[] decode(byte[] tile, int zoom) throws IOException;
    private static native byte[] decodeBuildings(byte[][] tiles, double[] placement) throws IOException;
    /** Map-tile level that carries 3D buildings: the deepest style-1 level (14). Its four z15 building children are
     *  merged (z14 building tiles are Apple's simplified LOD: 4020 vs 5532 buildings, 20925 vs 37814 vertices on
     *  midtown 4824/6158). Shallower map tiles get none (our choice: Apple's close-zoom feature, keeps z12 light). */
    static final int BUILDING_MAP_LEVEL = 14;

    NativeTileClient(AssetManager assets) { this.assets = assets; }
    void setDiskCache(java.io.File dir) {
        if (dir == null || !(dir.isDirectory() || dir.mkdirs())) return;
        disk = dir;
        java.io.File decoded = new java.io.File(dir, "decoded");
        if (decoded.isDirectory() || decoded.mkdirs()) decodedDir = decoded;
        // Last manifest zoom levels, so a reopened app asks for the right level before the manifest arrives.
        try {
            String text = new String(java.nio.file.Files.readAllBytes(new java.io.File(dir, "levels.txt").toPath()),
                    StandardCharsets.UTF_8).trim();
            if (!text.isEmpty()) levels = java.util.Arrays.stream(text.split(",")).mapToInt(Integer::parseInt).toArray();
        } catch (IOException | RuntimeException ignored) { }
    }

    /** Versions of the three tilesets once the manifest is known; null before. Part of every decoded-cache entry. */
    String versionKey() {
        Tileset r = roads, s = surface, b = buildings;
        String v = version;
        return v == null ? null : v + "_" + (r == null ? "-" : r.version) + "_" + (s == null ? "-" : s.version)
                + "_" + (b == null ? "-" : b.version);
    }
    private java.io.File decodedFile(TileKey key) {
        java.io.File dir = decodedDir;
        return dir == null ? null : new java.io.File(dir, key.z + "_" + key.x + "_" + key.y + ".nmg");
    }
    /** A cached decoded tile, or null. Before the manifest is known any cached copy is used (offline reopen);
     *  once known, only a copy made from the same tileset versions. */
    NativeMapGeometry readDecoded(TileKey key) {
        java.io.File file = decodedFile(key);
        if (file == null || !file.isFile()) return null;
        // Roads-missing-on-reopen fix (Claude 2026-12-01; user: "every time I open it the roads don't show for a min").
        // Build-12 log: all startup tiles came from this cache and gl direct/f stayed 0 for ~10 s, because the renderer
        // draws roads only once IosRoadStyles.loaded() != null and load() was reached only from fetch() (network path).
        // Purpose: require matching native road, conditional and label style assets before publishing cached geometry.
        // Invocation: readDecoded on a tile worker, before NMG5 restores variants, road names and zoom bounds.
        // Contract: an asset failure falls through to fetch, whose error reaches the visible status owner.
        // Verification: source call path and host cache probe; Android offline reopen remains UNVERIFIED.
        IosRoadStyles styles;
        try { styles = IosRoadStyles.load(assets); }
        catch (IOException styleError) {
            DiagLog.log("map styles load failed " + styleError);
            return null;  // fetch reports the same missing/mismatched asset to the visible status owner
        }
        try (java.io.DataInputStream in = new java.io.DataInputStream(new java.io.BufferedInputStream(
                new java.io.FileInputStream(file), 1 << 16))) {
            String stored = in.readUTF();
            String current = versionKey();
            if (current != null && !current.equals(stored)) return null;
            NativeMapGeometry g = NativeMapGeometry.readCache(in, styles);
            file.setLastModified(System.currentTimeMillis());
            return g;
        } catch (IOException | RuntimeException bad) { file.delete(); return null; }
    }
    void writeDecoded(TileKey key, NativeMapGeometry g) {
        java.io.File file = decodedFile(key);
        String current = versionKey();
        if (file == null || current == null) return;
        java.io.File temp = new java.io.File(file.getPath() + "." + Thread.currentThread().getId() + ".tmp");
        try (java.io.DataOutputStream out = new java.io.DataOutputStream(new java.io.BufferedOutputStream(
                new java.io.FileOutputStream(temp), 1 << 16))) {
            out.writeUTF(current); g.writeCache(out);
        } catch (IOException | RuntimeException failed) { temp.delete(); return; }
        if (!temp.renameTo(file)) { temp.delete(); return; }
        if (decodedWrites.incrementAndGet() % 32 == 0) trimDisk(file.getParentFile(), ".nmg", DECODED_BUDGET);
    }

    /** One manifest tileset with its own version/auth (style 20 VECTOR_ROADS). */
    private static final class Tileset {
        final String base, version, authorization; final TreeSet<Integer> zooms; final int style;
        Tileset(int style, String base, String version, String authorization, TreeSet<Integer> zooms) {
            this.style = style; this.base = base; this.version = version; this.authorization = authorization; this.zooms = zooms;
        }
    }

    public int levelFor(int desired) {
        int[] available = levels;
        int level = available[0];
        for (int candidate : available) if (candidate <= desired) level = candidate;
        return level;
    }
    public String revision() { return version; }
    public void close() {
        closed = true;
        for (HttpURLConnection connection : active) connection.disconnect();
    }

    /** Thrown when the camera moved away before decoding; the raw bytes are already in the disk cache. */
    static final class TileSkipped extends IOException { TileSkipped() { super("no longer wanted"); } }

    // stillWanted (Claude 2026-12-01 perf): decoding costs ~10x the download on the phone (trace: decode avg 223 ms,
    // network ~50 ms per tileset), so a tile the camera has left is not decoded; a later visit reads it from disk.
    public NativeMapGeometry fetch(TileKey key, java.util.function.BooleanSupplier stillWanted) throws IOException {
        if (closed) throw new IOException("Tile source closed");
        if (!stillWanted.getAsBoolean()) throw new TileSkipped();
        try { System.loadLibrary("iosmaps_renderer"); }
        catch (UnsatisfiedLinkError error) { throw new IOException("Native decoder unavailable", error); }
        IosRoadStyles styles = IosRoadStyles.load(assets);
        if (authorization == null) refreshIfStale(generation);
        StringBuilder trace = new StringBuilder("tile ").append(key.z).append('/').append(key.x).append('/').append(key.y);
        long decodeNanos = 0;
        long[] split = new long[2];   // DEBUG perf: [0] native decode ns, [1] Java read ns
        byte[] response;
        int seen = generation;
        try { response = request(1, key, trace); }
        catch (AuthenticationExpired expired) { refreshIfStale(seen); response = request(1, key, trace); }
        if (!stillWanted.getAsBoolean()) throw new TileSkipped();
        long t = System.nanoTime();
        NativeMapGeometry tile = read(response, styles, split, key.z);
        decodeNanos += System.nanoTime() - t;
        Tileset roadSet = roads;
        if (roadSet != null && roadSet.zooms.contains(key.z)) {
            byte[] roadResponse;
            seen = generation;
            try { roadResponse = request(20, key, trace); }
            catch (AuthenticationExpired expired) { refreshIfStale(seen); roadResponse = request(20, key, trace); }
            if (!stillWanted.getAsBoolean()) throw new TileSkipped();
            t = System.nanoTime();
            tile = tile.withRoads(read(roadResponse, styles, split, key.z));
            decodeNanos += System.nanoTime() - t;
        }
        // Crosswalks: style-58 street-surface tile of the same key (box-side: z17/38592/49264 HTTP200, 14 crosswalk meshes).
        Tileset surfaceSet = surface;
        if (surfaceSet != null && surfaceSet.zooms.contains(key.z)) {
            byte[] surfaceResponse;
            seen = generation;
            try { surfaceResponse = request(58, key, trace); }
            catch (AuthenticationExpired expired) { refreshIfStale(seen); surfaceResponse = request(58, key, trace); }
            if (!stillWanted.getAsBoolean()) throw new TileSkipped();
            t = System.nanoTime();
            tile = tile.withSurface(read(surfaceResponse, styles, split, key.z));
            decodeNanos += System.nanoTime() - t;
        }
        Tileset buildingSet = buildings;
        if (buildingSet != null && key.z == BUILDING_MAP_LEVEL && buildingSet.zooms.contains(key.z + 1)) {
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
                    catch (AuthenticationExpired expired) { refreshIfStale(seen); parts[i] = request(73, child, trace); }
                    got++;
                } catch (IOException missing) {
                    // one child failing must not lose the map tile; the trace records it (auto-uploaded DiagLog)
                    trace.append(" s73child").append(i).append("=fail:").append(missing.getMessage());
                }
            }
            if (!stillWanted.getAsBoolean()) throw new TileSkipped();
            if (got > 0) {
                t = System.nanoTime();
                try {
                    byte[] mesh = decodeBuildings(parts, placement);
                    tile = tile.withBuildings(mesh);
                    trace.append(" buildings=").append(mesh == null ? 0 : mesh.length / 12).append("v");
                } catch (IOException bad) { trace.append(" buildings=fail:").append(bad.getMessage()); }
                decodeNanos += System.nanoTime() - t;
            }
        }
        DiagLog.log(trace.append(String.format(java.util.Locale.US, " decodeMs=%.1f nativeMs=%.1f javaMs=%.1f",
                decodeNanos / 1e6, split[0] / 1e6, split[1] / 1e6)).toString());
        return tile;
    }

    private static NativeMapGeometry read(byte[] response, IosRoadStyles styles, long[] split, int zoom) throws IOException {
        long t = System.nanoTime();
        byte[] geometry = decode(response, zoom);   // zoom selects Apple's curve LOD tolerance
        long t2 = System.nanoTime();
        if (geometry == null) throw new IOException("Native decoder returned no geometry");
        NativeMapGeometry g = NativeMapGeometry.read(new ByteArrayInputStream(geometry), styles);
        split[0] += t2 - t; split[1] += System.nanoTime() - t2;
        return g;
    }

    // One tileset response for a key: disk cache first, then the network (written back to disk).
    // Reads the current credentials at call time, so a retry after refresh uses the new ones.
    private byte[] request(int style, TileKey key, StringBuilder trace) throws IOException {
        String address, tileVersion, auth;
        if (style == 1) { address = base; tileVersion = version; auth = authorization; }
        else {
            Tileset set = style == 20 ? roads : style == 58 ? surface : style == 73 ? buildings : null;
            if (set == null) throw new IOException("Tileset unavailable");
            address = set.base; tileVersion = set.version; auth = set.authorization;
        }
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
        byte[] bytes = request(address, key, "style=" + style, tileVersion, auth);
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

    private byte[] request(String address, TileKey key, String style, String tileVersion, String auth)
            throws IOException {
        if (closed) throw new IOException("Tile source closed");
        HttpURLConnection connection = (HttpURLConnection) new URL(address).openConnection();
        int diagnosticId = diagnosticRequests.incrementAndGet();
        int diagnosticGeneration = generation;
        String tokenAtStart = diagnosticToken;
        long diagnosticStarted = System.nanoTime();
        active.add(connection);
        try {
            if (closed) throw new IOException("Tile source closed");
            connection.setConnectTimeout(30000);
            connection.setReadTimeout(30000);
            if (key != null) {
                connection.setRequestProperty("Maps-Tile-X", Integer.toString(key.x));
                connection.setRequestProperty("Maps-Tile-Y", Integer.toString(key.y));
                connection.setRequestProperty("Maps-Tile-Z", Integer.toString(key.z));
                String query = new URL(address).getQuery();
                connection.setRequestProperty("Maps-Tile-Style", (query == null ? "" : query + "&")
                        + style + "&size=2&scale=0&v=" + tileVersion);
                connection.setRequestProperty("Maps-Auth-Token", auth);
            }
            int status = connection.getResponseCode();
            boolean capture = status == 200 ? diagnosticSuccesses.getAndIncrement() < 4
                    : diagnosticFailures.getAndIncrement() < 12;
            if (capture) logHttpDiagnostic(connection, status, diagnosticId, diagnosticGeneration,
                    key, style, tileVersion, auth, tokenAtStart, diagnosticStarted);
            if (status == 401 || status == 403) throw new AuthenticationExpired("HTTP " + status + " " + style + " "
                    + (key == null ? "manifest" : key.z + "/" + key.x + "/" + key.y));
            if (status != 200) throw new IOException("Native tile HTTP " + status);
            try (InputStream input = connection.getInputStream();
                 ByteArrayOutputStream output = new ByteArrayOutputStream()) {
                byte[] buffer = new byte[8192];
                int count;
                while ((count = input.read(buffer)) != -1) {
                    if (closed || Thread.currentThread().isInterrupted()) throw new IOException("Tile request cancelled");
                    if (count > MAX_RESPONSE - output.size()) throw new IOException("Native response exceeds memory budget");
                    output.write(buffer, 0, count);
                }
                return output.toByteArray();
            }
        } finally { connection.disconnect(); active.remove(connection); }
    }

    // Refresh credentials once per generation: workers that saw the same expired credentials wait here,
    // and only the first one re-reads the manifest; the rest reuse its result.
    private synchronized void refreshIfStale(int seen) throws IOException {
        if (generation != seen && authorization != null) {
            DiagLog.log("tileDiag refresh=coalesced seen=" + seen + " current=" + generation);
            return;
        }
        DiagLog.log("tileDiag refresh=start generation=" + generation);
        refresh();
        generation++;
        DiagLog.log("tileDiag refresh=done generation=" + generation + " " + diagnosticManifest);
    }

    private void refresh() throws IOException {
        byte[] manifestBytes = request(MANIFEST, null, null, null, null);
        CodedInputStream input = CodedInputStream.newInstance(manifestBytes);
        String token = null;
        List<byte[]> candidates = new ArrayList<>();
        for (int tag; (tag = input.readTag()) != 0;) {
            if (tag == 18) candidates.add(input.readByteArray());
            else if (tag == 242) token = input.readStringRequireUtf8();
            else if (!input.skipField(tag)) throw new IOException("Invalid manifest field");
        }
        if (token == null) throw new IOException("Native manifest lacks authorization");
        diagnosticToken = token;
        diagnosticManifest = "manifestFp=" + diagnosticHash(manifestBytes)
                + " tokenFp=" + diagnosticHash(token.getBytes(StandardCharsets.UTF_8));
        boolean baseFound = false;
        Tileset roadSet = null, surfaceSet = null, buildingSet = null;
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
            boolean isBase = !baseFound && style == 1 && requestStyle == 1;
            boolean isRoads = roadSet == null && style == 20;
            boolean isSurface = surfaceSet == null && style == 58;   // manifest: gspe19 tile.vf, scale0 size2 requestStyle0
            boolean isBuildings = buildingSet == null && style == 73;   // manifest: gspe19 tile.vf, scale0 size2, z12-15
            if ((!isBase && !isRoads && !isSurface && !isBuildings) || scale != 0 || size != 2 || url == null || versions.isEmpty()) continue;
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
                roadSet = new Tileset(20, url, nextVersion, nextAuthorization, zooms);
                continue;
            }
            if (isSurface) { surfaceSet = new Tileset(58, url, nextVersion, nextAuthorization, zooms); continue; }
            if (isBuildings) { buildingSet = new Tileset(73, url, nextVersion, nextAuthorization, zooms); continue; }
            authorization = nextAuthorization;
            base = url;
            version = nextVersion;
            levels = zooms.stream().mapToInt(Integer::intValue).toArray();
            java.io.File dir = disk;
            if (dir != null) {
                try {
                    java.nio.file.Files.write(new java.io.File(dir, "levels.txt").toPath(), zooms.stream()
                            .map(String::valueOf).collect(java.util.stream.Collectors.joining(",")).getBytes(StandardCharsets.UTF_8));
                } catch (IOException ignored) { }
            }
            baseFound = true;
        }
        if (!baseFound) throw new IOException("No supported native vector tileset");
        roads = roadSet;
        surface = surfaceSet;
        buildings = buildingSet;
        DiagLog.log("manifest buildings s73 " + (buildingSet == null ? "absent" : "v" + buildingSet.version + " zooms " + buildingSet.zooms));
    }

    /** Purpose: observe the original HttpURLConnection failure without changing authentication or retries.
     * Invocation: request worker, first 12 errors and four successes per client. Contract: successful
     * bodies are untouched; errors read at most 1024 bytes with a 100ms scheduled stream cancellation.
     * Cancellation affects only an already-rejected request; the original status/retry path is preserved.
     * Sent auth and observed manifest tokens are removed before bounded text enters existing DiagLog.
     * Generation values describe observations, not an atomic credential snapshot in this older variant.
     * Verification: host source analysis; the phone rejection must still be captured in this variant. */
    private void logHttpDiagnostic(HttpURLConnection connection, int status, int id, int startedGeneration,
            TileKey key, String style, String tileVersion, String auth, String tokenAtStart, long started) {
        String prefix = "tileDiag id=" + id;
        try {
            DiagLog.log(prefix + " transport=urlconnection status=" + status + " " + style + " key="
                    + (key == null ? "manifest" : key.z + "/" + key.x + "/" + key.y)
                    + " version=" + tileVersion + " finalHost=" + connection.getURL().getHost()
                    + " startGen=" + startedGeneration + " currentGen=" + generation
                    + " elapsedMs=" + (System.nanoTime() - started) / 1_000_000
                    + " authFp=" + diagnosticHash(auth == null ? null : auth.getBytes(StandardCharsets.UTF_8)));
            DiagLog.log(prefix + " wallMs=" + System.currentTimeMillis() + " observed=" + diagnosticManifest);
            if (status == 200) return;
            String latestToken = diagnosticToken;
            for (String name : new String[] {"Date", "Content-Type", "Content-Length", "Server",
                    "Via", "Age", "X-Cache", "Retry-After", "WWW-Authenticate"}) {
                String value = connection.getHeaderField(name);
                if (value != null) DiagLog.log(prefix + " header=" + name + " value="
                        + diagnosticText(value, auth, tokenAtStart, latestToken));
            }
            java.util.TimerTask cancelPreview = new java.util.TimerTask() {
                @Override public void run() {
                    try { connection.disconnect(); }
                    catch (RuntimeException unavailable) {
                        DiagLog.log(prefix + " previewCancelUnavailable=" + unavailable.getClass().getSimpleName());
                    }
                }
            };
            DIAGNOSTIC_DEADLINES.schedule(cancelPreview, DIAGNOSTIC_PREVIEW_MS);
            long deadline = System.nanoTime() + DIAGNOSTIC_PREVIEW_MS * 1_000_000L;
            ByteArrayOutputStream body = new ByteArrayOutputStream(1024);
            try (InputStream input = connection.getErrorStream()) {
                if (input == null) { DiagLog.log(prefix + " body=absent"); return; }
                byte[] buffer = new byte[1024];
                while (body.size() < 1024 && System.nanoTime() < deadline) {
                    int count = input.read(buffer, 0, 1024 - body.size());
                    if (count < 0) break;
                    body.write(buffer, 0, count);
                }
            } catch (IOException | RuntimeException unavailable) {
                DiagLog.log(prefix + " previewUnavailable=" + unavailable.getClass().getSimpleName());
            } finally {
                cancelPreview.cancel();
                DIAGNOSTIC_DEADLINES.purge();
            }
            byte[] bytes = body.toByteArray();
            DiagLog.log(prefix + " previewBytes=" + bytes.length + " previewFp=" + diagnosticHash(bytes));
            DiagLog.log(prefix + " body=" + diagnosticText(
                    new String(bytes, StandardCharsets.UTF_8), auth, tokenAtStart, latestToken));
        } catch (RuntimeException unavailable) {
            DiagLog.log(prefix + " metadataUnavailable=" + unavailable.getClass().getSimpleName());
        }
    }

    /** Diagnostic-only fingerprint, shared format with the combined-variant diagnostics. */
    private static String diagnosticHash(byte[] bytes) {
        if (bytes == null) return "none";
        try {
            byte[] digest = MessageDigest.getInstance("SHA-256").digest(bytes);
            StringBuilder result = new StringBuilder(16);
            for (int i = 0; i < 8; i++) result.append(String.format(java.util.Locale.US, "%02x", digest[i] & 255));
            return result.toString();
        } catch (GeneralSecurityException unavailable) { return "unavailable"; }
    }

    /** Remove both known credentials before generic scrubbing and truncation. Manifest tokens need
     * exact removal too: the shared candidate's opaque-word-only token test failed on the real manifest.
     * Invocation: bounded response headers/error previews only; never successful manifest/tile bodies. */
    private static String diagnosticText(String value, String auth, String... knownTokens) {
        if (value == null) return "none";
        String safe = auth == null || auth.isEmpty() ? value : value.replace(auth, "[redacted]");
        for (String token : knownTokens)
            if (token != null && !token.isEmpty()) safe = safe.replace(token, "[redacted]");
        safe = safe.replaceAll("(?i)(?:bearer\\s+|(?:token|authorization|signature|cookie|secret|password|api[-_]?key)\\s*[:=]\\s*)[^\\s<>,;]+", "[redacted]")
                .replaceAll("https?://[^\\s<>]+", "[url]")
                .replaceAll("[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+", "[email]")
                .replaceAll("\\b[0-9]{1,3}(?:\\.[0-9]{1,3}){3}\\b", "[ip]")
                .replaceAll("[A-Za-z0-9_+/=%.-]{12,}", "[opaque]")
                .replaceAll("[\\p{Cntrl}]+", " ");
        return safe.length() > 384 ? safe.substring(0, 384) : safe;
    }

    private static final class AuthenticationExpired extends IOException { AuthenticationExpired(String m) { super(m); } }
}
