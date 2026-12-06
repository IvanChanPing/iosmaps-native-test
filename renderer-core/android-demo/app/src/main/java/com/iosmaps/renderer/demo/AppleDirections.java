package com.iosmaps.renderer.demo;

import com.google.protobuf.CodedInputStream;
import com.google.protobuf.CodedOutputStream;
import org.json.JSONArray;
import org.json.JSONObject;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.math.BigDecimal;
import java.math.MathContext;
import java.math.RoundingMode;
import java.net.HttpURLConnection;
import java.net.URL;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Base64;
import java.util.IdentityHashMap;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;
import java.util.regex.Pattern;

/**
 * Purpose: phone-side equivalent of relay.compact(apple_directions.directions()).
 * Invocation: directions(...) on an application worker thread; offline envelope(...)
 * and compactFromResponses(...) are independent of Android runtime and networking.
 * Contract: Android API 26+, Java 8, org.json and protobuf-javalite coded streams only.
 * The caller owns INTERNET permission and off-main invocation. No box, credentials,
 * disk state or logging. AppleDirectionsSchema is generated metadata, not messages.
 * Verification: run.sh compares saved Python requests and compact replies; live
 * Apple transport and Android UI integration are outside the offline test evidence.
 */
public final class AppleDirections {
    private AppleDirections() {}
    private static final String URL_STRING = "https://gsp-ssl.ls.apple.com/directions.arpc";
    private static final String USER_AGENT = "geod/1 CFNetwork/3826.400.120 Darwin/25.1.0";
    private static final String REQUEST = "geo.DirectionsRequest", RESPONSE = "geo.DirectionsResponse";
    private static final String PATH = "maps.path_codec.geo3.RoutingPathLeg";
    private static final String COMPRESSED = "maps.path_codec.geo3.CompressedPath";
    private static final Pattern MARK = Pattern.compile("\u001b\\\\[^\\\\]*\\\\");
    private static final String[] CAPS = {
        "supportsGuidanceEvents", "supportsGuidanceEventsInlineShields", "supportsNaturalGuidance",
        "supportsJunctionView", "supportsArrivalMapRegion", "supportsLicensePlateRestrictions",
        "supportsCongestionZones", "supportsWaypointRoutes", "supportsTrafficCameras",
        "supportsUserIncidentReports", "supportsSpeedTrapAnnouncements", "supportsAreaEventsEnhancements",
        "supportsSilentRouteUpdates", "replaceAccidentStringWithCrash", "supportsGuidanceEventImportanceInfo",
        "supportsRoadComplexities", "supportsDisablingProgressBarFromBannerButtons", "supportsLongShieldStrings"
    };

    /** Purpose: run written and phonetic requests concurrently, as in Python directions.
     * Invocation: public blocking API, worker thread only. Contract: written failure
     * propagates; phonetic failure/timeout is optional, with at most 3 seconds extra
     * after the written reply. Shutdown does not wait for the other HTTP operation;
     * its daemon thread is still bounded by HTTP timeouts, matching Python shutdown(false).
     * Verification: serialization/projection tested offline; no live request in run.sh. */
    public static JSONObject directions(double fromLat, double fromLng, double toLat, double toLng,
            String mode, boolean avoidTolls, boolean avoidHighways, double courseOrNegative) throws Exception {
        long start = System.nanoTime();
        ExecutorService ex = Executors.newFixedThreadPool(2, r -> {
            Thread t = new Thread(r, "AppleDirections"); t.setDaemon(true); return t;
        });
        try {
            Future<byte[]> written = ex.submit(() -> fetch(envelope(fromLat, fromLng, toLat, toLng,
                    mode, avoidTolls, avoidHighways, courseOrNegative, false)));
            Future<byte[]> phonetic = ex.submit(() -> fetch(envelope(fromLat, fromLng, toLat, toLng,
                    mode, avoidTolls, avoidHighways, courseOrNegative, true)));
            byte[] wr;
            try { wr = written.get(); }
            catch (ExecutionException e) {
                Throwable cause = e.getCause();
                if (cause instanceof Exception) throw (Exception) cause;
                throw e;
            }
            byte[] ph = null;
            try { ph = phonetic.get(3, TimeUnit.SECONDS); }
            catch (InterruptedException e) { Thread.currentThread().interrupt(); }
            catch (java.util.concurrent.TimeoutException | ExecutionException e) { /* Optional, as in Python. */ }
            JSONObject result = compactFromResponses(wr, ph);
            result.put("ms", (System.nanoTime() - start) / 1000000L);
            return result;
        } finally { ex.shutdown(); }
    }

    /** Purpose: direct Apple POST with platform TLS validation.
     * Invocation: one of the two directions workers. Contract: connect 10 s/read 30 s,
     * exact User-Agent, binary request body; non-200, I/O and header errors propagate.
     * Connection and streams close on every path. Verification: offline header tests;
     * no network substitution or custom trust manager. */
    private static byte[] fetch(byte[] request) throws Exception {
        HttpURLConnection c = (HttpURLConnection) new URL(URL_STRING).openConnection();
        try {
            c.setConnectTimeout(10000); c.setReadTimeout(30000);
            c.setRequestMethod("POST"); c.setDoOutput(true);
            c.setRequestProperty("User-Agent", USER_AGENT);
            // urllib.request's default for a byte-body POST, retained for parity.
            c.setRequestProperty("Content-Type", "application/x-www-form-urlencoded");
            c.setFixedLengthStreamingMode(request.length);
            try (OutputStream out = c.getOutputStream()) { out.write(request); }
            int code = c.getResponseCode();
            if (code != 200) throw new IOException("Apple directions HTTP " + code);
            ByteArrayOutputStream buf = new ByteArrayOutputStream();
            try (InputStream in = c.getInputStream()) {
                byte[] chunk = new byte[16384]; int n;
                while ((n = in.read(chunk)) != -1) buf.write(chunk, 0, n);
            }
            byte[] data = buf.toByteArray();
            reply(data); // Validate before the phonetic future can count as successful.
            return data;
        } finally { c.disconnect(); }
    }

    /** Purpose: exact Python build_request + ARPC v1 envelope.
     * Invocation: offline golden tests or directions workers. Contract: three routes,
     * en-US/US, iPhone17,1 capabilities; written adds UNABBREVIATED, phonetic omits it.
     * Only driving preferences are sent; course [0,360) is attached to origin only.
     * Verification: all eight saved envelopes compared byte-for-byte by GoldenTest. */
    public static byte[] envelope(double fromLat, double fromLng, double toLat, double toLng,
            String mode, boolean avoidTolls, boolean avoidHighways, double courseOrNegative,
            boolean phonetic) throws Exception {
        int transport;
        if ("drive".equals(mode)) transport = 0;
        else if ("transit".equals(mode)) transport = 1;
        else if ("walk".equals(mode)) transport = 2;
        else if ("cycle".equals(mode)) transport = 3;
        else throw new IllegalArgumentException("Unsupported mode: " + mode);
        JSONObject originLocation = obj("latLng", obj("lat", fromLat, "lng", fromLng));
        if (courseOrNegative >= 0 && courseOrNegative < 360) originLocation.put("course", courseOrNegative);
        JSONObject origin = obj("waypointType", 4, "waypointLocation", obj("location", originLocation));
        JSONObject dest = obj("waypointType", 4, "waypointLocation", obj("location",
                obj("latLng", obj("lat", toLat, "lng", toLng))));
        JSONObject a = obj("mainTransportType", transport, "includeManeuverIcons", true,
                "includeLaneGuidance", true, "includeLaneWidths", true, "includeZilchPoints", true,
                "basicPointsToBeIncluded", 1, "includeTrafficAlongRoute", true,
                "includeTrafficIncidents", true, "includeRoutingPathLeg", true, "trafficType", 3,
                "directZilchByLaneFlowlines", true, "uiContexts", array(2, 1, 4));
        if (transport == 0 && (avoidTolls || avoidHighways)) a.put("automobileOptions",
                obj("userPreferences", obj("avoidTolls", avoidTolls, "avoidHighways", avoidHighways)));
        JSONObject c = obj("supportsMultipointRoutings", array(0, 3, 2),
                "supportedTransitFeatures", array(1, 3, 4, 5), "appMajorVersion", "1.0",
                "appMinorVersion", "2972.31.6.17.141", "hardwareModel", "iPhone17,1",
                "supportsAdvancedMap", true, "maxManeuverTypeSupported", 81,
                "maxTrafficSpeedSupported", 4, "maxFormatterSupported", 19,
                "clusteredTransitRoutesSupported", true, "routeOptionsSupported", true,
                "transitMarketSupport", 3, "maxSupportedTransitFareVersion", 2,
                "snapToClosestStopSupported", true, "includeCrossLanguagePhonetics", true,
                "supportsLongShieldStrings", true, "maxZilchMessageVersionSupported", 4,
                "displayLanguages", array("en-US"), "deviceCountryCode", "US");
        for (String cap : CAPS) if (hasField("geo.ClientCapabilities", cap)) c.put(cap, true);
        JSONObject f = obj("concatenatingFormatStringsSupported", true,
                "timestampFormatPatternSupported", true, "styleSupported", true);
        if (hasField("geo.FormattedStringClientCapabilities", "maxSupportedAppLinkValue"))
            f.put("maxSupportedAppLinkValue", 1);
        c.put("formattedStringClientCapabilities", f);
        if (!phonetic) c.put("localizationCapabilities", obj("supportedPhoneticTypes", array(1)));
        byte[] body = encode(REQUEST, obj("waypointTypeds", array(origin, dest),
                "routeAttributes", a, "mainTransportTypeMaxRouteCount", 3, "clientCapabilities", c));
        ByteArrayOutputStream buf = new ByteArrayOutputStream();
        DataOutputStream out = new DataOutputStream(buf);
        out.writeShort(1);
        for (String s : new String[]{"en-US_US", "com.apple.Maps", "26.1.23B85"}) {
            byte[] b = s.getBytes("UTF-8"); out.writeShort(b.length); out.write(b);
        }
        out.writeInt(44); out.writeInt(body.length); out.write(body); out.flush();
        return buf.toByteArray();
    }

    /** Purpose: offline equivalent of both directions enrichment and relay compact.
     * Invocation: saved replies including ten-byte header; phonetic may be null.
     * Contract: written errors propagate, malformed phonetic reply is optional just
     * as fetch_raw failure is in Python. No ms field here (not in expected fixtures).
     * Verification: four complete compact fixture trees, including scalar types. */
    public static JSONObject compactFromResponses(byte[] writtenRespWithArpcHeader,
            byte[] phoneticRespOrNull) throws Exception {
        JSONObject written = decode(RESPONSE, reply(writtenRespWithArpcHeader));
        JSONObject phonetic = null;
        if (phoneticRespOrNull != null) {
            try { phonetic = decode(RESPONSE, reply(phoneticRespOrNull)); }
            catch (Exception e) { /* Python's optional phonetic future also ignores parse errors. */ }
        }
        for (JSONObject r : objects(written, "routes")) enrich(r);
        for (JSONObject w : objects(written, "waypointRoutes"))
            for (JSONObject r : objects(w, "routeLegs")) enrich(r);
        IdentityHashMap<JSONObject, LinkedHashMap<String, JSONArray>> matches = alignPhonetic(written, phonetic);
        return compact(written, matches);
    }

    /** Purpose: verify ARPC v1/type 44/declared body length before protobuf parsing.
     * Invocation: network and offline entry points. Contract: ten-byte header and
     * exact body length required; malformed/truncated/trailing data throws IOException.
     * Verification: valid fixtures plus malformed-header tests in GoldenTest. */
    private static byte[] reply(byte[] raw) throws IOException {
        if (raw == null || raw.length < 10) throw new IOException("Truncated ARPC header");
        DataInputStream in = new DataInputStream(new ByteArrayInputStream(raw));
        int version = in.readUnsignedShort(), type = in.readInt();
        long length = Integer.toUnsignedLong(in.readInt());
        if (version != 1 || type != 44 || length != raw.length - 10L)
            throw new IOException("Unexpected ARPC reply v" + version + " type " + type + " length " + length);
        return Arrays.copyOfRange(raw, 10, raw.length);
    }

    /** Purpose: schema-driven presence-preserving ProtoJSON decoder.
     * Invocation: response and path decoding; package visibility permits extra offline
     * wire tests. Contract: ignore unknown fields/wrong wire types; accept expanded or
     * packed repeated primitives, merge repeated singular messages, last scalar wins.
     * Enum names/open unknown integers, base64 bytes and decimal-string 64-bit values
     * match Python MessageToDict; absent proto fields remain absent. Depth is bounded.
     * Verification: golden replies and synthetic scalar/presence tests. */
    static JSONObject decode(String type, byte[] bytes) throws Exception {
        return decode(type, CodedInputStream.newInstance(bytes), 0);
    }
    private static JSONObject decode(String type, CodedInputStream in, int depth) throws Exception {
        if (depth > 100) throw new IOException("Protobuf recursion limit");
        JSONArray fields = fields(type); JSONObject out = new JSONObject();
        while (!in.isAtEnd()) {
            int tag = in.readTag(); if (tag == 0) break;
            int number = tag >>> 3, wire = tag & 7; JSONArray f = null;
            for (int i = 0; i < fields.length(); i++) {
                JSONArray candidate = fields.getJSONArray(i);
                if (candidate.getInt(0) == number) { f = candidate; break; }
            }
            if (f == null) { if (!in.skipField(tag)) throw new IOException("Unexpected end group"); continue; }
            int kind = f.getInt(2); boolean repeated = f.getBoolean(3);
            int expected = wireType(kind);
            if (wire != expected && !(repeated && wire == 2 && packable(kind))) {
                if (!in.skipField(tag)) throw new IOException("Unexpected end group"); continue;
            }
            String name = f.getString(1);
            if (repeated && wire == 2 && packable(kind)) {
                int limit = in.pushLimit(in.readRawVarint32());
                while (in.getBytesUntilLimit() > 0) addDecoded(out, f, readScalar(in, f, depth));
                in.popLimit(limit);
            } else {
                Object value = readScalar(in, f, depth);
                if (value == null) continue; // Closed enum unknown: protobuf treats it as an unknown field.
                if (repeated) addDecoded(out, f, value);
                else if (kind == 11 && out.has(name)) merge(out.getJSONObject(name), (JSONObject) value);
                else out.put(name, value);
            }
        }
        return out;
    }
    private static void addDecoded(JSONObject out, JSONArray f, Object value) throws Exception {
        if (value == null) return;
        String name = f.getString(1); JSONArray a = out.optJSONArray(name);
        if (a == null) { a = new JSONArray(); out.put(name, a); } a.put(value);
    }
    private static void merge(JSONObject a, JSONObject b) throws Exception {
        for (Iterator<String> it = b.keys(); it.hasNext();) {
            String k = it.next(); Object v = b.get(k), old = a.opt(k);
            if (old instanceof JSONObject && v instanceof JSONObject) merge((JSONObject) old, (JSONObject) v);
            else if (old instanceof JSONArray && v instanceof JSONArray) {
                JSONArray src = (JSONArray) v;
                for (int i = 0; i < src.length(); i++) ((JSONArray) old).put(src.get(i));
            } else a.put(k, v);
        }
    }
    private static Object readScalar(CodedInputStream in, JSONArray f, int depth) throws Exception {
        switch (f.getInt(2)) {
            case 1: return jsonFloat(in.readDouble());
            case 2: return shortestFloat(in.readFloat());
            case 3: return Long.toString(in.readInt64());
            case 4: return Long.toUnsignedString(in.readUInt64());
            case 5: return in.readInt32();
            case 6: return Long.toUnsignedString(in.readFixed64());
            case 7: return Integer.toUnsignedLong(in.readFixed32());
            case 8: return in.readBool();
            case 9: return in.readStringRequireUtf8();
            case 11: return decode(f.getString(5), CodedInputStream.newInstance(in.readByteArray()), depth + 1);
            case 12: return Base64.getEncoder().encodeToString(in.readByteArray());
            case 13: return Integer.toUnsignedLong(in.readUInt32());
            case 14:
                int v = in.readEnum(); JSONObject e = AppleDirectionsSchema.DATA.getJSONObject("enums").getJSONObject(f.getString(5));
                Object name = e.getJSONObject("values").opt(Integer.toString(v));
                return name != null ? name : e.getBoolean("closed") ? null : Integer.valueOf(v);
            case 15: return in.readSFixed32();
            case 16: return Long.toString(in.readSFixed64());
            case 17: return in.readSInt32();
            case 18: return Long.toString(in.readSInt64());
            default: throw new IOException("Unsupported protobuf type " + f.getInt(2));
        }
    }

    /** Purpose: generic numeric-field-order protobuf encoder for request trees.
     * Invocation: envelope and offline contract tests. Contract: only explicitly
     * present keys serialize, including zero/false; effective packed metadata controls
     * repeated primitives. Numeric enums or schema enum names are accepted.
     * Verification: eight exact Python envelope matches and packed synthetic tests. */
    static byte[] encode(String type, JSONObject tree) throws Exception {
        ByteArrayOutputStream buf = new ByteArrayOutputStream(); CodedOutputStream out = CodedOutputStream.newInstance(buf);
        JSONArray fields = fields(type);
        for (int i = 0; i < fields.length(); i++) {
            JSONArray f = fields.getJSONArray(i); String name = f.getString(1);
            if (!tree.has(name)) continue;
            if (f.getBoolean(3)) {
                JSONArray values = tree.getJSONArray(name);
                if (f.getBoolean(4) && values.length() > 0) {
                    ByteArrayOutputStream packed = new ByteArrayOutputStream(); CodedOutputStream p = CodedOutputStream.newInstance(packed);
                    for (int k = 0; k < values.length(); k++) writeScalar(p, f, values.get(k));
                    p.flush(); out.writeByteArray(f.getInt(0), packed.toByteArray());
                } else for (int k = 0; k < values.length(); k++) {
                    out.writeTag(f.getInt(0), wireType(f.getInt(2))); writeScalar(out, f, values.get(k));
                }
            } else { out.writeTag(f.getInt(0), wireType(f.getInt(2))); writeScalar(out, f, tree.get(name)); }
        }
        out.flush(); return buf.toByteArray();
    }
    private static void writeScalar(CodedOutputStream out, JSONArray f, Object v) throws Exception {
        int kind = f.getInt(2);
        if (kind == 14 && v instanceof String) {
            JSONObject values = AppleDirectionsSchema.DATA.getJSONObject("enums").getJSONObject(f.getString(5)).getJSONObject("values");
            boolean found = false;
            for (Iterator<String> it = values.keys(); it.hasNext();) {
                String n = it.next(); if (values.getString(n).equals(v)) { v = Integer.valueOf(n); found = true; break; }
            }
            if (!found) throw new IllegalArgumentException("Unknown enum " + v);
        }
        switch (kind) {
            case 1: out.writeDoubleNoTag(((Number) v).doubleValue()); break;
            case 2: out.writeFloatNoTag(((Number) v).floatValue()); break;
            case 3: out.writeInt64NoTag(Long.parseLong(v.toString())); break;
            case 4: out.writeUInt64NoTag(Long.parseUnsignedLong(v.toString())); break;
            case 5: case 14: out.writeInt32NoTag(((Number) v).intValue()); break;
            case 6: out.writeFixed64NoTag(Long.parseUnsignedLong(v.toString())); break;
            case 7: out.writeFixed32NoTag(((Number) v).intValue()); break;
            case 8: out.writeBoolNoTag((Boolean) v); break;
            case 9: out.writeStringNoTag((String) v); break;
            case 11: out.writeByteArrayNoTag(encode(f.getString(5), (JSONObject) v)); break;
            case 12: out.writeByteArrayNoTag(Base64.getDecoder().decode((String) v)); break;
            case 13: out.writeUInt32NoTag(((Number) v).intValue()); break;
            case 15: out.writeSFixed32NoTag(((Number) v).intValue()); break;
            case 16: out.writeSFixed64NoTag(Long.parseLong(v.toString())); break;
            case 17: out.writeSInt32NoTag(((Number) v).intValue()); break;
            case 18: out.writeSInt64NoTag(Long.parseLong(v.toString())); break;
            default: throw new IOException("Unsupported protobuf type " + kind);
        }
    }
    private static JSONArray fields(String type) throws Exception {
        return AppleDirectionsSchema.DATA.getJSONObject("messages").getJSONArray(type);
    }
    private static boolean hasField(String type, String name) throws Exception {
        JSONArray a = fields(type);
        for (int i = 0; i < a.length(); i++) if (a.getJSONArray(i).getString(1).equals(name)) return true;
        return false;
    }
    private static int wireType(int kind) {
        return kind == 1 || kind == 6 || kind == 16 ? 1 : kind == 2 || kind == 7 || kind == 15 ? 5
                : kind == 9 || kind == 11 || kind == 12 ? 2 : 0;
    }
    private static boolean packable(int kind) { return kind != 9 && kind != 11 && kind != 12; }

    /** Purpose: reproduce Python json_format float conversion and round(x, digits).
     * Invocation: scalar decoding, geometry and traffic signal projection.
     * Contract: use exact binary value with half-even decimal rounding; float32
     * starts at six significant digits and increases until its wire value is retained.
     * Nonfinite ProtoJSON floats are strings. Verification: synthetic rounding checks. */
    private static Object shortestFloat(float f) {
        if (!Float.isFinite(f)) return jsonFloat(f);
        if (f == 0) return (double) f;
        BigDecimal exact = new BigDecimal((double) f);
        for (int precision = 6; precision <= 9; precision++) {
            double d = exact.round(new MathContext(precision, RoundingMode.HALF_EVEN)).doubleValue();
            if ((float) d == f) return d;
        }
        throw new AssertionError("float32 round trip");
    }
    private static Object jsonFloat(double d) {
        return Double.isNaN(d) ? "NaN" : d == Double.POSITIVE_INFINITY ? "Infinity"
                : d == Double.NEGATIVE_INFINITY ? "-Infinity" : Double.valueOf(d);
    }
    private static double rounded(double value, int digits) {
        if (value == 0) return value;
        return new BigDecimal(value).setScale(digits, RoundingMode.HALF_EVEN).doubleValue();
    }

    /** Purpose: the two actual Apple bitstream conventions in pathcodec/basicpoints.
     * Invocation: path decoding only. Contract: Rice bytes LSB-first but multi-bit
     * results MSB-first; basicPoints fully MSB-first. Truncation throws, never pads.
     * Verification: complete saved route geometry versus Python fixture output. */
    private static final class Bits {
        final byte[] bytes; final boolean little; int pos;
        Bits(byte[] bytes, boolean little) { this.bytes = bytes; this.little = little; }
        long read(int count) throws IOException {
            if (count < 0 || count > 63 || (long) pos + count > (long) bytes.length * 8)
                throw new IOException("Truncated path bitstream");
            long value = 0;
            for (int i = 0; i < count; i++, pos++)
                value = (value << 1) | ((bytes[pos >>> 3] >>> (little ? pos & 7 : 7 - (pos & 7))) & 1);
            return value;
        }
        long signed(int count) throws IOException {
            long value = read(count); return count > 0 && (value & (1L << (count - 1))) != 0 ? value - (1L << count) : value;
        }
        long rice(int k) throws IOException {
            long q = 0; while (read(1) != 0) q++; return (q << k) + read(k);
        }
    }
    private static long[] signedStream(JSONObject r, int n, boolean perValueSign) throws Exception {
        long[] out = new long[Math.max(n, 1)]; long value = number(r, "first_value", 0).longValue(); out[0] = value;
        if (n < 2) return out;
        Bits bits = new Bits(blob(r, "delta_values"), true); int k = (int) bits.read(5), last = 0, j = 0;
        JSONArray changes = list(r, "delta_sign_change"); boolean neg = value < 0;
        for (int i = 1; i < n; i++) {
            if (perValueSign) neg = bits.read(1) != 0;
            else if (j < changes.length() && i - last == changes.getLong(j)) { neg = !neg; last = i; j++; }
            long d = bits.rice(k); value += neg ? -d : d; out[i] = value;
        }
        return out;
    }
    private static final class Point {
        double lat, lng; Long elevation, supportDistance;
        Point(double lat, double lng) { this.lat = lat; this.lng = lng; }
    }

    /** Purpose: port pathcodec.decode, retaining the exact geometry/elevation/support
     * distances used by enrichment. Invocation: Route.pathLeg byte field.
     * Contract: prefer uncompressed point form; otherwise signed-run Rice lat/lng,
     * signed-bit elevation, cumulative support index/distance. Road metadata is not
     * projected by compact and does not affect geometry. Verification: four fixtures. */
    private static List<Point> decodePath(byte[] bytes) throws Exception {
        JSONObject pl = decode(PATH, bytes); List<Point> points = new ArrayList<>();
        List<JSONObject> plain = objects(pl, "point");
        if (!plain.isEmpty()) {
            for (JSONObject p : plain) {
                JSONObject loc = object(p, "location");
                Point point = new Point(number(loc, "latE7", 0).doubleValue() / 1e7,
                        number(loc, "lngE7", 0).doubleValue() / 1e7);
                point.elevation = number(p, "elevation_cm", 0).longValue(); points.add(point);
            }
            return points;
        }
        JSONObject c = decode(COMPRESSED, blob(pl, "compressed_path"));
        int n = number(c, "num_points", 0).intValue(); JSONObject common = object(c, "common_point_data");
        long[] lat = signedStream(object(common, "lat_e7"), n, false);
        long[] lng = signedStream(object(common, "lng_e7"), n, false);
        long[] ele = common.has("elevation_cm") ? signedStream(object(common, "elevation_cm"), n, true) : null;
        for (int i = 0; i < n; i++) {
            Point p = new Point(lat[i] / 1e7, lng[i] / 1e7); if (ele != null) p.elevation = ele[i]; points.add(p);
        }
        JSONObject support = object(c, "support_point_data"); JSONArray indexes = list(support, "index"), deltas = list(support, "delta_distance");
        long index = 0, dist = 0;
        for (int j = 0; j < indexes.length(); j++) {
            index = j == 0 ? indexes.getLong(j) : index + indexes.getLong(j);
            if (index >= n) break;
            if (j < deltas.length()) dist += deltas.getLong(j);
            points.get((int) index).supportDistance = dist;
        }
        return points;
    }
    private static JSONArray basicPoints(byte[] bytes) throws Exception {
        Bits bits = new Bits(bytes, false); JSONArray out = new JSONArray();
        while (bytes.length * 8L - bits.pos > 82) {
            int n = (int) bits.read(18), w = (int) bits.read(5);
            long lat = bits.signed(30), lng = bits.signed(30);
            out.put(array(rounded(lat / 1e6, 6), rounded(lng / 1e6, 6)));
            for (int i = 0; i < n; i++) {
                if (w != 0) { lat += bits.signed(w); lng += bits.signed(w); }
                out.put(array(rounded(lat / 1e6, 6), rounded(lng / 1e6, 6)));
            }
        }
        return out;
    }

    /** Purpose: _path_cum_cm support-anchored great-circle interpolation.
     * Invocation: enrichment computes maneuver endpoint indexes. Contract: geodesic
     * centimeters before first anchor, scaled between anchors, offset after last;
     * fewer than two anchors uses only geodesic length. Verification: all step indexes. */
    private static double[] pathCum(List<Point> pts) {
        double[] geo = new double[pts.size()]; List<Integer> anchors = new ArrayList<>();
        for (int i = 0; i < pts.size(); i++) {
            Point b = pts.get(i);
            if (i > 0) {
                Point a = pts.get(i - 1); double p1 = Math.toRadians(a.lat), p2 = Math.toRadians(b.lat);
                double dp = p2 - p1, dl = Math.toRadians(b.lng - a.lng);
                double x = Math.sin(dp / 2), y = Math.sin(dl / 2);
                geo[i] = geo[i - 1] + 2 * 637100000 * Math.asin(Math.sqrt(x * x + Math.cos(p1) * Math.cos(p2) * y * y));
            }
            if (b.supportDistance != null) anchors.add(i);
        }
        if (anchors.size() < 2) return geo;
        double[] cum = geo.clone();
        for (int j = 1; j < anchors.size(); j++) {
            int i0 = anchors.get(j - 1), i1 = anchors.get(j);
            long d0 = pts.get(i0).supportDistance, d1 = pts.get(i1).supportDistance; double g = geo[i1] - geo[i0];
            for (int i = i0; i <= i1; i++) cum[i] = d0 + (g > 0 ? (geo[i] - geo[i0]) / g * (d1 - d0) : 0);
        }
        int last = anchors.get(anchors.size() - 1); long d = pts.get(last).supportDistance;
        for (int i = last; i < pts.size(); i++) cum[i] = d + geo[i] - geo[last];
        return cum;
    }

    /** Purpose: Python _enrich/to_json additions needed by compact.
     * Invocation: every old route and every waypoint route leg. Contract: pathLeg
     * overrides basicPoints; present step distances stay float32-converted, missing
     * distances derive from distanceCm/100. Endpoint scan uses unrounded support
     * distances. SpokenText includes all route-level formatted strings, markup removed.
     * Verification: route polylines, elevation, distances, endpoints and spoken output. */
    private static void enrich(JSONObject route) throws Exception {
        JSONArray basics = list(route, "basicPoints");
        if (basics.length() > 0) route.put("polyline", basicPoints(Base64.getDecoder().decode(basics.getString(0))));
        route.remove("basicPoints");
        byte[] path = blob(route, "pathLeg");
        if (path.length > 0) {
            List<Point> pts = decodePath(path); JSONArray line = new JSONArray(), ele = new JSONArray(), distances = new JSONArray();
            for (Point p : pts) { line.put(array(rounded(p.lat, 7), rounded(p.lng, 7))); ele.put(p.elevation == null ? JSONObject.NULL : p.elevation); }
            route.put("polyline", line);
            if (!pts.isEmpty() && pts.get(0).elevation != null) route.put("elevationCm", ele);
            double[] cum = pathCum(pts); for (double d : cum) distances.put((long) Math.rint(d));
            route.put("pathDistanceCm", distances); long acc = 0; int k = 0;
            for (JSONObject step : objects(route, "steps")) {
                acc += number(step, "distanceCm", 0).longValue();
                while (k < cum.length - 1 && cum[k] < acc) k++;
                step.put("pathEndIndex", k);
                if (!step.has("distanceMeters")) step.put("distanceMeters", number(step, "distanceCm", 0).doubleValue() / 100);
            }
            route.remove("pathLeg");
        }
        JSONArray spoken = new JSONArray();
        for (JSONObject e : objects(route, "guidanceEvents")) if (e.has("spokenGuidance"))
            for (JSONObject a : objects(object(e, "spokenGuidance"), "announcements")) {
                JSONArray strings = list(a, "formatStrings");
                for (int i = 0; i < strings.length(); i++) spoken.put(obj("start", value(e, "startValidDistance", 0),
                        "end", value(e, "endValidDistance", 0), "text", clean(strings.getString(i))));
            }
        route.put("spokenText", spoken);
    }

    /** Purpose: _legs/_route_key/_align with Python's exact LCS tie behavior.
     * Invocation: attach optional phonetic events to written steps. Contract: first
     * leg per waypoint route, otherwise old routes; default maneuver equals enum zero;
     * ties advance written index first. Verification: fixture spoken phonetic arrays. */
    private static List<JSONObject> legs(JSONObject j) {
        List<JSONObject> out = new ArrayList<>();
        for (JSONObject w : objects(j, "waypointRoutes")) {
            List<JSONObject> ls = objects(w, "routeLegs"); if (!ls.isEmpty()) out.add(ls.get(0));
        }
        return out.isEmpty() ? objects(j, "routes") : out;
    }
    private static List<Object> routeKey(JSONObject leg) {
        List<Object> key = new ArrayList<>();
        for (JSONObject s : objects(leg, "steps")) key.add(value(s, "maneuverType", "STEP_MANEUVER_TYPE_NO_TURN"));
        return key;
    }
    private static List<int[]> align(List<Object> a, List<Object> b) {
        int n = a.size(), m = b.size(); int[][] l = new int[n + 1][m + 1];
        for (int i = n - 1; i >= 0; i--) for (int k = m - 1; k >= 0; k--)
            l[i][k] = a.get(i).equals(b.get(k)) ? l[i + 1][k + 1] + 1 : Math.max(l[i + 1][k], l[i][k + 1]);
        List<int[]> pairs = new ArrayList<>(); int i = 0, k = 0;
        while (i < n && k < m) {
            if (a.get(i).equals(b.get(k))) { pairs.add(new int[]{i, k}); i++; k++; }
            else if (l[i + 1][k] >= l[i][k + 1]) i++; else k++;
        }
        return pairs;
    }
    private static IdentityHashMap<JSONObject, LinkedHashMap<String, JSONArray>> alignPhonetic(JSONObject written, JSONObject phonetic) throws Exception {
        IdentityHashMap<JSONObject, LinkedHashMap<String, JSONArray>> out = new IdentityHashMap<>();
        if (phonetic == null) return out;
        List<JSONObject> candidates = legs(phonetic);
        for (JSONObject leg : legs(written)) {
            List<Object> mine = routeKey(leg); double distance = number(leg, "distance", 0).doubleValue();
            JSONObject best = null; int bestLength = -1; double bestDistance = Double.POSITIVE_INFINITY;
            for (JSONObject p : candidates) {
                double delta = Math.abs(number(p, "distance", 0).doubleValue() - distance);
                if (delta > 0.03 * Math.max(distance, 1)) continue;
                int length = align(mine, routeKey(p)).size();
                if (length > bestLength || length == bestLength && delta < bestDistance) {
                    best = p; bestLength = length; bestDistance = delta;
                }
            }
            if (best == null) continue;
            List<JSONObject> ws = objects(leg, "steps"), ps = objects(best, "steps");
            for (int[] pair : align(mine, routeKey(best))) {
                LinkedHashMap<String, JSONArray> events = new LinkedHashMap<>();
                for (JSONObject e : objects(ps.get(pair[1]), "guidanceEvents")) if (e.has("spokenGuidance")) {
                    JSONArray lines = new JSONArray();
                    for (JSONObject a : objects(object(e, "spokenGuidance"), "announcements")) {
                        JSONArray strings = list(a, "formatStrings"); if (strings.length() > 0) lines.put(strings.get(0));
                    }
                    events.put(eventKey(e, "GUIDANCE_EVENT_TYPE_UNKNOWN_GUIDANCE_EVENT_TYPE"), lines);
                }
                out.put(ws.get(pair[0]), events);
            }
        }
        return out;
    }
    private static String eventKey(JSONObject e, Object defaultType) {
        return value(e, "eventType", defaultType) + "|" + value(e, "startValidDistance", 0) + "|" + value(e, "endValidDistance", 0);
    }
    private static Object matchPhonetic(Map<String, JSONArray> ph, JSONObject e) {
        if (ph == null) return JSONObject.NULL;
        JSONArray exact = ph.get(eventKey(e, "")); if (exact != null) return exact;
        String type = value(e, "eventType", "").toString(); long start = number(e, "startValidDistance", 0).longValue(), end = number(e, "endValidDistance", 0).longValue();
        long best = Long.MAX_VALUE; JSONArray hit = null;
        for (Map.Entry<String, JSONArray> item : ph.entrySet()) {
            String[] k = item.getKey().split("\\|", -1); if (!k[0].equals(type)) continue;
            long delta = Math.abs(Long.parseLong(k[1]) - start) + Math.abs(Long.parseLong(k[2]) - end);
            if (delta <= 100 && delta < best) { best = delta; hit = item.getValue(); }
        }
        return hit == null ? JSONObject.NULL : hit;
    }

    /** Purpose: exact relay _events spoken/lane/sign projection.
     * Invocation: compact per step. Contract: first format variant per announcement,
     * arguments only from first announcement; absent phonetic is JSON null; nearest
     * matching event window is at most 100 metres combined with insertion-order ties.
     * Shield/token, sign rank/title and lane defaults match Python dict.get semantics.
     * Verification: all fixture step subtrees, including strings versus numbers. */
    private static JSONObject events(JSONObject step, Map<String, JSONArray> ph) throws Exception {
        JSONArray spoken = new JSONArray(), lanes = new JSONArray(), signs = new JSONArray();
        for (JSONObject e : objects(step, "guidanceEvents")) {
            JSONObject base = obj("type", shortName(value(e, "eventType", "")),
                    "start", value(e, "startValidDistance", 0), "end", value(e, "endValidDistance", 0));
            JSONObject sg = object(e, "spokenGuidance"), lg = object(e, "laneGuidance"), sign = object(e, "signGuidance");
            List<JSONObject> announcements = objects(sg, "announcements");
            if (!announcements.isEmpty()) {
                JSONArray texts = new JSONArray(), args = new JSONArray();
                for (JSONObject a : announcements) { JSONArray strings = list(a, "formatStrings"); if (strings.length() > 0) texts.put(clean(strings.getString(0))); }
                for (JSONObject x : objects(announcements.get(0), "formatArguments")) args.put(obj("token", x.opt("token"),
                        "format", text(x, "format", "").replace("FORMAT_ARGUMENT_FORMAT_", ""), "meters", x.opt("valInt1")));
                spoken.put(copy(base).put("texts", texts).put("phonetic", matchPhonetic(ph, e)).put("args", args));
            }
            List<JSONObject> details = objects(sign, "signDetails");
            if (!details.isEmpty()) {
                JSONObject det = details.get(0), shields = new JSONObject();
                for (JSONObject x : objects(det, "formatArguments")) {
                    JSONObject sh = object(object(x, "artwork"), "shield"); Object token = x.opt("token");
                    if (truth(token) && (sh.length() > 0 || truth(x.opt("valString")))) shields.put(token.toString(),
                            obj("text", truth(sh.opt("shieldText")) ? sh.opt("shieldText") : x.opt("valString"), "type", value(sh, "shieldEnumValue", 0)));
                }
                List<JSONObject> titles = objects(sign, "signTitles"); Object title = null;
                if (!titles.isEmpty()) { List<JSONObject> args = objects(titles.get(0), "formatArguments"); if (!args.isEmpty()) title = args.get(0).opt("token"); }
                JSONArray strings = list(det, "formatStrings");
                signs.put(copy(base).put("detail", clean(strings.length() == 0 ? "" : strings.getString(0))).put("shields", shields)
                        .put("title", nullable(title)).put("rank", value(sign, "stackRanking", 0))
                        .put("arrow", text(sign, "maneuverArrowOverride", "").replace("SIGN_GUIDANCE_MANEUVER_ARROW_OVERRIDE_", "")));
            }
            List<JSONObject> infos = objects(lg, "laneInfos");
            if (!infos.isEmpty()) {
                JSONArray ls = new JSONArray();
                for (JSONObject info : infos) {
                    JSONArray arrows = new JSONArray(); for (JSONObject a : objects(info, "arrows")) arrows.put(shortName(value(a, "category", "")));
                    ls.put(obj("ok", value(info, "supportsManeuver", false), "preferred", value(info, "preferredForMultipleManeuvers", false), "arrows", arrows));
                }
                lanes.put(copy(base).put("lanes", ls));
            }
        }
        return obj("spoken", spoken, "lanes", lanes, "signs", signs);
    }

    /** Purpose: exact final app-facing relay.compact projection.
     * Invocation: compactFromResponses after all route enrichment/alignment.
     * Contract: waypoint routes take precedence, first leg only; fallback legacy
     * routes; all null fields retained; route/response arrival fallback and traffic
     * signal rounding preserve Python output. No sorting/filtering of routes or steps.
     * Verification: strict deep comparisons of all four expected JSON fixture files. */
    private static JSONObject compact(JSONObject j, IdentityHashMap<JSONObject, LinkedHashMap<String, JSONArray>> ph) throws Exception {
        JSONArray routes = new JSONArray(); List<JSONObject[]> sources = new ArrayList<>();
        for (JSONObject w : objects(j, "waypointRoutes")) {
            List<JSONObject> ls = objects(w, "routeLegs"); if (!ls.isEmpty()) sources.add(new JSONObject[]{w, ls.get(0)});
        }
        if (sources.isEmpty()) for (JSONObject r : objects(j, "routes")) sources.add(new JSONObject[]{r, r});
        for (JSONObject[] pair : sources) {
            JSONObject w = pair[0], leg = pair[1]; JSONArray steps = new JSONArray();
            for (JSONObject s : objects(leg, "steps")) {
                JSONObject ins = object(s, "instructionSet"); JSONArray names = new JSONArray(), shields = new JSONArray();
                for (JSONObject mn : objects(s, "maneuverNames")) for (JSONObject n : objects(mn, "nameInfos")) {
                    if (truth(n.opt("name"))) names.put(n.get("name")); if (truth(n.opt("shield"))) shields.put(n.get("shield"));
                }
                JSONObject step = obj("maneuver", value(s, "maneuverType", ""),
                        "sign", first(list(object(ins, "drivingWalkingSignInstruction"), "normalCommands")),
                        "list", first(list(object(ins, "drivingWalkingListInstruction"), "normalCommands")),
                        "names", names, "shield", shields.length() > 0 ? shields.get(0) : null,
                        "exit", object(s, "exitNumber").opt("name"), "toFreeway", value(s, "toFreeway", false),
                        "distanceMeters", value(s, "distanceMeters", 0), "expectedTime", value(s, "expectedTime", 0),
                        "endIndex", value(s, "pathEndIndex", s.opt("maneuverEndBasicIndex")), "signposts", s.opt("signposts"));
                merge(step, events(s, ph.get(s))); steps.put(step);
            }
            JSONArray names = new JSONArray();
            for (JSONObject n : objects(w, "names")) if (truth(n.opt("name"))) names.put(n.get("name"));
            if (names.length() == 0) for (JSONObject n : objects(leg, "routeNames")) {
                Object name = object(n, "nameInfo").opt("name"); if (truth(name)) names.put(name);
            }
            JSONArray aps = list(w, "arrivalParameters"); if (aps.length() == 0) aps = list(j, "arrivalParameters");
            int ai = number(leg, "arrivalParameterIndex", 0).intValue();
            JSONObject ap = ai >= 0 && ai < aps.length() ? aps.getJSONObject(ai) : null; Object arrival = JSONObject.NULL;
            if (ap != null && ap.length() > 0) {
                JSONArray points = new JSONArray(), regions = new JSONArray();
                for (JSONObject p : objects(ap, "arrivalPoints")) points.put(obj("lat", object(p, "point").opt("lat"),
                        "lng", object(p, "point").opt("lng"), "radius", value(p, "radius", 0)));
                for (JSONObject r : objects(ap, "arrivalMapRegions")) regions.put(copy(object(r, "arrivalRegion")).put("action", nullable(r.opt("arrivalRegionAction"))));
                arrival = obj("endOfRouteDistance", ap.opt("endOfRouteDistanceThreshold"), "gateDistance",
                        ap.opt("arrivalParametersEndOfRouteDistanceThreshold"), "points", points, "regions", regions);
            }
            JSONArray signals = new JSONArray();
            for (JSONObject s : objects(w, "trafficSignals")) {
                JSONObject pos = object(s, "position"); signals.put(array(rounded(number(pos, "lat", 0).doubleValue(), 7),
                        rounded(number(pos, "lng", 0).doubleValue(), 7), "TRAFFIC_SIGNAL_TYPE_STOP_SIGN".equals(s.opt("type")) ? 2 : 1));
            }
            routes.put(obj("name", names.length() > 0 ? names.get(0) : leg.opt("name"),
                    "label", first(array(object(object(w, "routePlanningInfo"), "labelDetailText"))),
                    "distanceMeters", value(w, "distanceMeters", leg.opt("distance")), "expectedTime", leg.opt("expectedTime"),
                    "staticTravelTime", leg.opt("staticTravelTime"), "historicTravelTime", leg.opt("historicTravelTime"),
                    "trafficColors", leg.opt("trafficColors"), "trafficColorOffsets", leg.opt("trafficColorOffsets"),
                    "polyline", value(leg, "polyline", new JSONArray()), "elevationCm", leg.opt("elevationCm"),
                    "spoken", value(leg, "spokenText", new JSONArray()), "steps", steps, "arrival", arrival, "signals", signals));
        }
        return obj("status", j.opt("status"), "routes", routes);
    }

    // Purpose: small Python dict/list/default/None helpers shared by the port.
    // Invocation: projection code above. Contract: missing differs from present zero;
    // JSONObject.NULL is retained, no string-to-number coercion of output values.
    // Verification: GoldenTest recursively checks every key and scalar category.
    private static Object nullable(Object v) { return v == null ? JSONObject.NULL : v; }
    private static Object value(JSONObject o, String k, Object fallback) { return o.has(k) ? o.opt(k) : nullable(fallback); }
    private static JSONObject obj(Object... pairs) throws Exception {
        JSONObject o = new JSONObject(); for (int i = 0; i < pairs.length; i += 2) o.put((String) pairs[i], nullable(pairs[i + 1])); return o;
    }
    private static JSONArray array(Object... values) { JSONArray a = new JSONArray(); for (Object v : values) a.put(nullable(v)); return a; }
    private static JSONObject object(JSONObject o, String key) { JSONObject r = o.optJSONObject(key); return r == null ? new JSONObject() : r; }
    private static JSONArray list(JSONObject o, String key) { JSONArray a = o.optJSONArray(key); return a == null ? new JSONArray() : a; }
    private static List<JSONObject> objects(JSONObject o, String key) {
        JSONArray a = list(o, key); List<JSONObject> out = new ArrayList<>(); for (int i = 0; i < a.length(); i++) out.add(a.optJSONObject(i)); return out;
    }
    private static JSONObject copy(JSONObject o) throws Exception {
        JSONObject r = new JSONObject(); for (Iterator<String> it = o.keys(); it.hasNext();) { String k = it.next(); r.put(k, o.get(k)); } return r;
    }
    private static Number number(JSONObject o, String k, Number fallback) {
        Object n = o.opt(k); if (n == null) return fallback;
        if (n instanceof Number) return (Number) n;
        return Long.valueOf(n.toString()); // Internal arithmetic on ProtoJSON 64-bit strings only.
    }
    private static String text(JSONObject o, String k, String fallback) { Object v = o.opt(k); return v == null ? fallback : v.toString(); }
    private static byte[] blob(JSONObject o, String k) { Object v = o.opt(k); return v == null ? new byte[0] : Base64.getDecoder().decode(v.toString()); }
    private static boolean truth(Object o) {
        if (o == null || o == JSONObject.NULL) return false;
        if (o instanceof Boolean) return (Boolean) o;
        if (o instanceof String) return !((String) o).isEmpty();
        if (o instanceof Number) return ((Number) o).doubleValue() != 0;
        if (o instanceof JSONArray) return ((JSONArray) o).length() > 0;
        if (o instanceof JSONObject) return ((JSONObject) o).length() > 0;
        return true;
    }
    private static String clean(String s) { return MARK.matcher(s).replaceAll(""); }
    private static Object shortName(Object o) {
        if (o instanceof String) for (String prefix : new String[]{"GUIDANCE_EVENT_TYPE_", "LANE_ARROWHEAD_CATEGORY_"})
            if (((String) o).startsWith(prefix)) return ((String) o).substring(prefix.length());
        return o;
    }
    private static String first(JSONArray commands) {
        for (int i = 0; i < commands.length(); i++) {
            JSONObject c = commands.optJSONObject(i); if (c == null) continue; JSONArray fs = list(c, "formatStrings");
            for (int k = 0; k < fs.length(); k++) { String s = fs.optString(k); if (!s.isEmpty()) return s; }
        }
        return "";
    }
}
