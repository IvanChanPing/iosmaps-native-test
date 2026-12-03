package com.iosmaps.renderer.demo;

import com.google.protobuf.CodedInputStream;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * OsmHouseNumbers — house numbers ("641", "433A") merged into the Apple map tile as iOS building-number labels.
 *
 * Why: Apple's vector tiles we decode carry no US/EU house-number points (research ios-maps-research RE-008:
 * 12 US cities, 108 z17 tiles, 0 type-190 points; chapter 90 AddressRanges absent). The user chose (2026-12-03)
 * to take ONLY the numbers from another source for now, render them with the iOS look, and keep looking for
 * Apple's own source. Data: OpenStreetMap via OpenFreeMap's OpenMapTiles-schema tiles (ODbL; credit
 * "© OpenStreetMap contributors"). Only the `housenumber` layer is read; nothing else from OSM is drawn.
 * What: for a z14 map tile, returns the OSM housenumber points as type-190 PlaceLabels in tile units
 * (x right, y UP, 0..1 — same convention as the decoded Apple places). They then use the existing
 * building-number path: SubMuni-BuildingNumber appearance, z16+ minimum zoom, label collision, and the
 * "iOS appearance" switch (MapRoadLabels shows type 190 only with the switch ON in Map mode).
 * Invocation: NativeTileClient.enrichPlaces on the place worker thread (never the UI thread), z14 keys only.
 * Contract: bounded body (16 MiB) and labels (20k/tile); per-key LRU (64); TileJSON re-read every 24 h.
 * Failures throw IOException so the caller keeps the tile and retries with TileRetryPolicy backoff.
 * Status: parser host-checked on a real Brooklyn tile; app compile via GitHub Actions; phone display UNVERIFIED.
 */
final class OsmHouseNumbers {
    private static final String TILEJSON = "https://tiles.openfreemap.org/planet";
    private static final String USER_AGENT = "iosmaps-native-test";   // OpenFreeMap rejects default library agents (HTTP 403)
    private static final int MAX_BODY = 16 << 20, MAX_LABELS = 20000;
    private static final long TILEJSON_TTL_MS = 24L * 3600 * 1000;
    private static volatile String template;          // versioned: https://tiles.openfreemap.org/planet/<ver>/{z}/{x}/{y}.pbf
    private static volatile long templateAt;
    private static final Map<String, NativeMapGeometry.PlaceLabel[]> CACHE =
            new LinkedHashMap<String, NativeMapGeometry.PlaceLabel[]>(64, 0.75f, true) {
                @Override protected boolean removeEldestEntry(Map.Entry<String, NativeMapGeometry.PlaceLabel[]> e) { return size() > 64; }
            };

    private OsmHouseNumbers() {}

    static NativeMapGeometry.PlaceLabel[] load(okhttp3.OkHttpClient http, TileKey key) throws IOException {
        if (key.z != 14) return new NativeMapGeometry.PlaceLabel[0];
        String id = key.z + "/" + key.x + "/" + key.y;
        synchronized (CACHE) { NativeMapGeometry.PlaceLabel[] hit = CACHE.get(id); if (hit != null) return hit; }
        String url = template(http).replace("{z}", "14").replace("{x}", Integer.toString(key.x)).replace("{y}", Integer.toString(key.y));
        NativeMapGeometry.PlaceLabel[] labels = parse(get(http, url));
        synchronized (CACHE) { CACHE.put(id, labels); }
        return labels;
    }

    private static String template(okhttp3.OkHttpClient http) throws IOException {
        String t = template;
        if (t != null && System.currentTimeMillis() - templateAt < TILEJSON_TTL_MS) return t;
        try {
            org.json.JSONObject json = new org.json.JSONObject(new String(get(http, TILEJSON), StandardCharsets.UTF_8));
            t = json.getJSONArray("tiles").getString(0);
        } catch (org.json.JSONException bad) { throw new IOException("OpenFreeMap TileJSON unreadable", bad); }
        if (!t.contains("{z}") || !t.contains("{x}") || !t.contains("{y}")) throw new IOException("OpenFreeMap tile template invalid");
        template = t; templateAt = System.currentTimeMillis();
        return t;
    }

    private static byte[] get(okhttp3.OkHttpClient http, String url) throws IOException {
        okhttp3.Request request = new okhttp3.Request.Builder().url(url).header("User-Agent", USER_AGENT).build();
        try (okhttp3.Response response = http.newCall(request).execute()) {
            if (response.code() != 200 || response.body() == null) throw new IOException("OpenFreeMap HTTP " + response.code());
            try (InputStream in = response.body().byteStream(); ByteArrayOutputStream out = new ByteArrayOutputStream()) {
                byte[] buffer = new byte[16384]; int n;
                while ((n = in.read(buffer)) != -1) {
                    if (out.size() + n > MAX_BODY) throw new IOException("OpenFreeMap response too large");
                    out.write(buffer, 0, n);
                }
                byte[] body = out.toByteArray();
                if (body.length > 1 && (body[0] & 0xff) == 0x1f && (body[1] & 0xff) == 0x8b) {
                    try (InputStream gz = new java.util.zip.GZIPInputStream(new ByteArrayInputStream(body));
                         ByteArrayOutputStream raw = new ByteArrayOutputStream()) {
                        while ((n = gz.read(buffer)) != -1) {
                            if (raw.size() + n > MAX_BODY) throw new IOException("OpenFreeMap tile too large");
                            raw.write(buffer, 0, n);
                        }
                        body = raw.toByteArray();
                    }
                }
                return body;
            }
        }
    }

    /** Mapbox Vector Tile 2.1: Tile.layers=3; Layer name=1 features=2 keys=3 values=4 extent=5;
     *  Feature tags=2 (packed), type=3, geometry=4 (packed); POINT = MoveTo(count) + zigzag dx,dy. */
    static NativeMapGeometry.PlaceLabel[] parse(byte[] tile) throws IOException {
        CodedInputStream in = CodedInputStream.newInstance(tile);
        List<NativeMapGeometry.PlaceLabel> out = new ArrayList<>();
        int tag;
        while ((tag = in.readTag()) != 0) {
            if (tag >>> 3 == 3 && (tag & 7) == 2) parseLayer(in.readByteArray(), out);
            else in.skipField(tag);
        }
        return out.toArray(new NativeMapGeometry.PlaceLabel[0]);
    }

    private static void parseLayer(byte[] bytes, List<NativeMapGeometry.PlaceLabel> out) throws IOException {
        CodedInputStream in = CodedInputStream.newInstance(bytes);
        String name = null; int extent = 4096;
        List<String> keys = new ArrayList<>(); List<String> values = new ArrayList<>(); List<byte[]> features = new ArrayList<>();
        int tag;
        while ((tag = in.readTag()) != 0) {
            switch (tag >>> 3) {
                case 1: name = in.readString(); break;
                case 2: features.add(in.readByteArray()); break;
                case 3: keys.add(in.readString()); break;
                case 4: values.add(readValue(in.readByteArray())); break;
                case 5: extent = in.readUInt32(); break;
                default: in.skipField(tag);
            }
            if (name != null && !"housenumber".equals(name)) return;   // other layers are skipped without decoding
        }
        if (!"housenumber".equals(name) || extent <= 0) return;
        int keyIndex = keys.indexOf("housenumber");
        if (keyIndex < 0) return;
        for (byte[] feature : features) {
            if (out.size() >= MAX_LABELS) return;
            CodedInputStream f = CodedInputStream.newInstance(feature);
            int[] tags = new int[0]; int type = 0; int[] geometry = new int[0];
            int t;
            while ((t = f.readTag()) != 0) {
                switch (t >>> 3) {
                    case 2: tags = packed(f, t); break;
                    case 3: type = f.readEnum(); break;
                    case 4: geometry = packed(f, t); break;
                    default: f.skipField(t);
                }
            }
            if (type != 1) continue;   // POINT only
            String text = null;
            for (int i = 0; i + 1 < tags.length; i += 2)
                if (tags[i] == keyIndex && tags[i + 1] >= 0 && tags[i + 1] < values.size()) text = values.get(tags[i + 1]);
            if (text == null || text.isEmpty() || text.length() > 16) continue;
            int x = 0, y = 0;
            for (int i = 0; i < geometry.length; ) {
                int command = geometry[i] & 7, count = geometry[i] >>> 3; i++;
                if (command != 1) break;
                for (int c = 0; c < count && i + 1 < geometry.length; c++, i += 2) {
                    x += (geometry[i] >>> 1) ^ -(geometry[i] & 1);
                    y += (geometry[i + 1] >>> 1) ^ -(geometry[i + 1] & 1);
                    if (x < 0 || y < 0 || x >= extent || y >= extent) continue;   // buffer area belongs to neighbours
                    out.add(new NativeMapGeometry.PlaceLabel(text, x / (float) extent, 1f - y / (float) extent, 190, 99, 16));
                }
            }
        }
    }

    private static int[] packed(CodedInputStream f, int tag) throws IOException {
        if ((tag & 7) != 2) return new int[] { f.readUInt32() };
        int limit = f.pushLimit(f.readRawVarint32());
        int[] values = new int[16]; int n = 0;
        while (f.getBytesUntilLimit() > 0) {
            if (n == values.length) values = java.util.Arrays.copyOf(values, n * 2);
            values[n++] = f.readUInt32();
        }
        f.popLimit(limit);
        return java.util.Arrays.copyOf(values, n);
    }

    private static String readValue(byte[] bytes) throws IOException {
        CodedInputStream v = CodedInputStream.newInstance(bytes);
        int t; String result = "";
        while ((t = v.readTag()) != 0) {
            switch (t >>> 3) {
                case 1: result = v.readString(); break;
                case 4: result = Long.toString(v.readInt64()); break;
                case 5: result = Long.toString(v.readUInt64()); break;
                case 6: result = Long.toString(v.readSInt64()); break;
                default: v.skipField(t);
            }
        }
        return result;
    }
}
