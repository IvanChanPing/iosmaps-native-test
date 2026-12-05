package com.iosmaps.renderer.demo;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * NavRoute — real turn-by-turn route data for the iOS nav screen (IosNavView, live trips run by NavSession).
 *
 * Source: the same route data iOS Maps uses. The box relay (navroute-relay.service,
 * POST https://204-168-163-118.sslip.io/navroute/v1/directions, code /mnt/HC_Volume_105518598/agent-work/navroute)
 * calls iOS Maps' directions server (gsp-ssl.ls.apple.com/directions.arpc, ARPC requestType 44) with the request
 * iOS builds (GEOPlatform client capabilities + GEORouteAttributes defaults, REA'd from GeoServices 24B156) and
 * returns compact JSON. Auth: X-Nav-Token = BuildConfig.NAV_TTS_TOKEN (same GitHub secret as the voice relay; an
 * empty token makes every fetch fail with HTTP 401, reported through Callback.onError).
 *
 * Data per route: name ("Bay Bridge"), label ("Fastest"), distance, ETA (live / static / historic seconds),
 * traffic colours + offsets, decoded route line (lat/lng list; port of +[GEOPointUtility unpackBasicPoints:]),
 * spoken lines (only start / arrival / return-to-route come from the server), and steps. Each step has the maneuver
 * type (STEP_MANEUVER_TYPE_*), iOS's own sign text ("Take exit 8B for I-580 East") and list text, road names, shield,
 * exit number, distance, time and endIndex (index into polyline where the maneuver ends).
 * Per step also: spoken (iOS's per-turn voice lines, each valid between start and end metres before the maneuver, longest
 * variant first, road names written out in full; "{distance}" tokens carry their metres in args) and lanes (lane arrows,
 * which lanes can do the maneuver). The route line is iOS's own path line (pathLeg, decoded on the box by pathcodec.py):
 * ~1 point per 30 m, with elevation per point (elevationCm, same length as polyline; empty if the server sent none).
 *
 * Logging: DiagLog lines "iosnav route ..." (request, HTTP code, route count, failures).
 * Status: compile-only; box relay verified with curl (SF -> Oakland: 3 routes, 11 steps). App path UNVERIFIED.
 */
final class NavRoute {
    static final String RELAY_URL = "https://204-168-163-118.sslip.io/navroute/v1/directions";

    /** One maneuver of the route. */
    static final class Step {
        String maneuver = "";      // e.g. STEP_MANEUVER_TYPE_RIGHT_TURN
        String sign = "";          // iOS sign text, e.g. "Turn right onto Telegraph Ave"
        String list = "";          // iOS list text (longer form)
        List<String> names = new ArrayList<>();
        String shield;             // route shield text, e.g. "101" (null when none)
        String exit;               // exit number, e.g. "8B" (null when none)
        boolean toFreeway;
        double distanceMeters;
        int expectedTimeSec;
        int endIndex = -1;         // polyline index where this maneuver ends (-1 unknown)
        final List<Line> spoken = new ArrayList<>();   // per-turn voice lines (INITIAL / PREPARE / EXECUTE ...)
        final List<LaneSet> lanes = new ArrayList<>(); // lane arrows (LANE_MANEUVER / LANE_MID_STEP)
        final List<SignEvent> signs = new ArrayList<>(); // iOS sign texts per distance window (signGuidance events)
    }

    /**
     * One iOS sign text for a distance window (GuidanceEvent.signGuidance, relay 'signs'): detail e.g. "Stay on {Shield1}
     * North" with shields {token -> text, type} (84000001 Interstate, 84000011 US route), valid while the distance to the
     * maneuver is in [end, start] (both 0 = the whole step). title = "{distance}" (to the maneuver), "{valid_distance}"
     * (to the window's end) or null (no distance line). rank = stackRanking; arrow = arrow override ("" none).
     */
    static final class SignEvent {
        int start, end, rank; String detail = "", title, arrow = "";
        final java.util.Map<String, String[]> shields = new java.util.LinkedHashMap<>();   // token -> {text, type}
    }

    /**
     * One per-turn voice line. texts = variants, longest first, road names written out ("Hyde Street"), plain text;
     * phonetic = the same variants exactly as iOS gets them, for a voice that reads Apple's TTS markup: ESC\tn=...\
     * tags kept and road names in Nuance L&H+ phonetics (ESC\toi=lhp\'ha&Id_'stR+it ESC\toi=orth\); empty when the
     * relay's second (phonetic) request returned a different route. distanceMeters = value for "{distance}" (-1 none).
     */
    static final class Line {
        String type = ""; int start, end; int distanceMeters = -1;
        final List<String> texts = new ArrayList<>();
        final List<String> phonetic = new ArrayList<>();

        /**
         * The line to speak: the phonetic form when the voice reads Apple's TTS markup (road names in Nuance L&H+
         * phonetics; names Apple has no phonetics for are already written inside it), the written form otherwise
         * (Gemini, Google). Falls back to written when no phonetic form came back. variant 0 = longest.
         */
        String forVoice(int variant, boolean voiceReadsApplePhonetics) {
            if (voiceReadsApplePhonetics && variant < phonetic.size()) return phonetic.get(variant);
            return variant < texts.size() ? texts.get(variant) : "";
        }
    }

    /** Lane arrows valid between start and end metres before the maneuver; lanes left to right. */
    static final class LaneSet {
        String type = ""; int start, end;
        final List<Lane> lanes = new ArrayList<>();
    }

    /** One lane: ok = lane can do the maneuver; arrows e.g. LEFT, STRAIGHT, SLIGHT_RIGHT. */
    static final class Lane { boolean ok, preferred; final List<String> arrows = new ArrayList<>(); }

    /** A spoken line the server provides, valid between start and end metres-to-go. */
    static final class Spoken { int start, end; String text = ""; }

    String name, label;
    double distanceMeters;
    int expectedTimeSec, staticTravelTimeSec, historicTravelTimeSec;
    final List<double[]> polyline = new ArrayList<>();   // {lat, lng}
    final List<Integer> elevationCm = new ArrayList<>(); // height above sea level per polyline point, cm
    final List<Step> steps = new ArrayList<>();
    final List<Spoken> spoken = new ArrayList<>();
    final List<Integer> trafficColors = new ArrayList<>(), trafficColorOffsets = new ArrayList<>();
    /** Traffic lights / stop signs on this route (iOS WaypointRoute.trafficSignals): {lat, lng, 1 light | 2 stop sign}. */
    final List<double[]> signals = new ArrayList<>();
    /** The server's arrival rules for this leg (iOS _MNArrivalUpdaterState); null when it sent none. */
    NavEngine.Arrival arrival;

    /** Request options (2026-12-05): iOS driving preferences + the car's course for a fetch from where it is (-1 none). */
    static final class Options { boolean avoidTolls, avoidHighways; double course = -1; }

    interface Callback {
        void onRoutes(List<NavRoute> routes);   // first = main route; called on the worker thread
        void onError(String reason);
    }

    private static final ExecutorService POOL = Executors.newSingleThreadExecutor();

    /** Fetches routes from (lat,lng) to (lat,lng); mode = drive | walk | cycle | transit. Runs off the main thread. */
    static void fetch(double fromLat, double fromLng, double toLat, double toLng, String mode, Callback cb) {
        fetch(fromLat, fromLng, toLat, toLng, mode, new Options(), cb);
    }

    /** Same, with Avoid Tolls / Avoid Highways and the car's course (relay passes them to iOS's request). */
    static void fetch(double fromLat, double fromLng, double toLat, double toLng, String mode, Options opt, Callback cb) {
        POOL.execute(() -> {
            HttpURLConnection c = null;
            long t0 = System.currentTimeMillis();
            try {
                JSONObject body = new JSONObject()
                        .put("from", new JSONArray().put(fromLat).put(fromLng))
                        .put("to", new JSONArray().put(toLat).put(toLng))
                        .put("mode", mode);
                if (opt.avoidTolls) body.put("avoidTolls", true);
                if (opt.avoidHighways) body.put("avoidHighways", true);
                if (opt.course >= 0 && opt.course < 360) body.put("course", opt.course);
                c = (HttpURLConnection) new URL(RELAY_URL).openConnection();
                c.setConnectTimeout(10_000); c.setReadTimeout(45_000);   // relay itself answers within ~32 s (review B33)
                c.setRequestMethod("POST"); c.setDoOutput(true);
                c.setRequestProperty("Content-Type", "application/json");
                c.setRequestProperty("X-Nav-Token", BuildConfig.NAV_TTS_TOKEN);
                try (OutputStream o = c.getOutputStream()) { o.write(body.toString().getBytes(StandardCharsets.UTF_8)); }
                int code = c.getResponseCode();
                if (code != 200) {
                    DiagLog.log("iosnav route http=" + code + " mode=" + mode);
                    cb.onError("HTTP " + code);
                    return;
                }
                ByteArrayOutputStream buf = new ByteArrayOutputStream();
                try (InputStream in = c.getInputStream()) {
                    byte[] b = new byte[16384]; int n;
                    while ((n = in.read(b)) > 0) buf.write(b, 0, n);
                }
                List<NavRoute> routes = parse(new JSONObject(buf.toString("UTF-8")));
                DiagLog.log("iosnav route ok tolls=" + opt.avoidTolls + " hw=" + opt.avoidHighways + " course=" + (opt.course >= 0)
                        + " routes=" + routes.size() + " ms=" + (System.currentTimeMillis() - t0)
                        + (routes.isEmpty() ? "" : " steps=" + routes.get(0).steps.size() + " pts=" + routes.get(0).polyline.size()));
                cb.onRoutes(routes);
            } catch (Exception e) {
                DiagLog.log("iosnav route failed " + e.getClass().getSimpleName() + ": " + e.getMessage());
                cb.onError(e.getClass().getSimpleName());
            } finally {
                if (c != null) c.disconnect();
            }
        });
    }

    /** Parses the relay's compact JSON ({status, routes:[...]}). */
    static List<NavRoute> parse(JSONObject j) {
        if (!"DIRECTIONS_RESPONSE_STATUS_SUCCESS".equals(j.optString("status"))) return Collections.emptyList();
        List<NavRoute> out = new ArrayList<>();
        JSONArray rs = j.optJSONArray("routes");
        for (int i = 0; rs != null && i < rs.length(); i++) {
            JSONObject r = rs.optJSONObject(i);
            if (r == null) continue;
            NavRoute n = new NavRoute();
            n.name = r.optString("name", null);
            n.label = r.optString("label", "");
            n.distanceMeters = r.optDouble("distanceMeters", 0);
            n.expectedTimeSec = r.optInt("expectedTime", 0);
            n.staticTravelTimeSec = r.optInt("staticTravelTime", 0);
            n.historicTravelTimeSec = r.optInt("historicTravelTime", 0);
            JSONArray pl = r.optJSONArray("polyline");
            for (int k = 0; pl != null && k < pl.length(); k++) {
                JSONArray p = pl.optJSONArray(k);
                if (p != null && p.length() == 2) n.polyline.add(new double[]{p.optDouble(0), p.optDouble(1)});
            }
            ints(r.optJSONArray("elevationCm"), n.elevationCm);
            ints(r.optJSONArray("trafficColors"), n.trafficColors);
            ints(r.optJSONArray("trafficColorOffsets"), n.trafficColorOffsets);
            JSONArray sg = r.optJSONArray("signals");
            for (int k = 0; sg != null && k < sg.length(); k++) {
                JSONArray g = sg.optJSONArray(k);
                if (g != null && g.length() == 3) n.signals.add(new double[]{g.optDouble(0), g.optDouble(1), g.optDouble(2)});
            }
            JSONObject arv = r.optJSONObject("arrival");
            if (arv != null) {
                NavEngine.Arrival a = new NavEngine.Arrival();
                a.endOfRouteDistance = arv.isNull("endOfRouteDistance") ? -1 : arv.optDouble("endOfRouteDistance", -1);
                a.gateDistance = arv.isNull("gateDistance") ? -1 : arv.optDouble("gateDistance", -1);
                JSONArray ps = arv.optJSONArray("points");
                for (int k = 0; ps != null && k < ps.length(); k++) {
                    JSONObject p = ps.optJSONObject(k);
                    if (p != null && p.has("lat") && p.has("lng")) a.points.add(new double[]{p.optDouble("lat"), p.optDouble("lng"), p.optDouble("radius", 0)});
                }
                JSONArray gs = arv.optJSONArray("regions");
                for (int k = 0; gs != null && k < gs.length(); k++) {
                    JSONObject g = gs.optJSONObject(k);
                    if (g == null || !g.has("southLat")) continue;
                    String act = g.optString("action", "");
                    double action = act.endsWith("ISSUE_ARRIVAL") ? 2 : act.endsWith("ISSUE_ARRIVAL_OFF_ROUTE") ? 3 : 0;
                    a.boxes.add(new double[]{g.optDouble("southLat"), g.optDouble("westLng"), g.optDouble("northLat"), g.optDouble("eastLng"), action});
                }
                n.arrival = a;
            }
            JSONArray sp = r.optJSONArray("spoken");
            for (int k = 0; sp != null && k < sp.length(); k++) {
                JSONObject o = sp.optJSONObject(k);
                if (o == null) continue;
                Spoken s = new Spoken(); s.start = o.optInt("start"); s.end = o.optInt("end"); s.text = o.optString("text");
                n.spoken.add(s);
            }
            JSONArray st = r.optJSONArray("steps");
            for (int k = 0; st != null && k < st.length(); k++) {
                JSONObject o = st.optJSONObject(k);
                if (o == null) continue;
                Step s = new Step();
                s.maneuver = o.optString("maneuver"); s.sign = o.optString("sign"); s.list = o.optString("list");
                JSONArray nm = o.optJSONArray("names");
                for (int q = 0; nm != null && q < nm.length(); q++) s.names.add(nm.optString(q));
                s.shield = o.isNull("shield") ? null : o.optString("shield", null);
                s.exit = o.isNull("exit") ? null : o.optString("exit", null);
                s.toFreeway = o.optBoolean("toFreeway");
                s.distanceMeters = o.optDouble("distanceMeters", 0);
                s.expectedTimeSec = o.optInt("expectedTime", 0);
                s.endIndex = o.isNull("endIndex") ? -1 : o.optInt("endIndex", -1);
                JSONArray ls = o.optJSONArray("spoken");
                for (int q = 0; ls != null && q < ls.length(); q++) {
                    JSONObject x = ls.optJSONObject(q);
                    if (x == null) continue;
                    Line l = new Line();
                    l.type = x.optString("type"); l.start = x.optInt("start"); l.end = x.optInt("end");
                    JSONArray tx = x.optJSONArray("texts");
                    for (int t = 0; tx != null && t < tx.length(); t++) l.texts.add(tx.optString(t));
                    JSONArray ph = x.optJSONArray("phonetic");
                    for (int t = 0; ph != null && t < ph.length(); t++) l.phonetic.add(ph.optString(t));
                    JSONArray ar = x.optJSONArray("args");
                    for (int t = 0; ar != null && t < ar.length(); t++) {
                        JSONObject g = ar.optJSONObject(t);
                        if (g != null && "{distance}".equals(g.optString("token")) && !g.isNull("meters")) l.distanceMeters = g.optInt("meters", -1);
                    }
                    s.spoken.add(l);
                }
                JSONArray la = o.optJSONArray("lanes");
                for (int q = 0; la != null && q < la.length(); q++) {
                    JSONObject x = la.optJSONObject(q);
                    if (x == null) continue;
                    LaneSet ln = new LaneSet();
                    ln.type = x.optString("type"); ln.start = x.optInt("start"); ln.end = x.optInt("end");
                    JSONArray lz = x.optJSONArray("lanes");
                    for (int t = 0; lz != null && t < lz.length(); t++) {
                        JSONObject y = lz.optJSONObject(t);
                        if (y == null) continue;
                        Lane lane = new Lane(); lane.ok = y.optBoolean("ok"); lane.preferred = y.optBoolean("preferred");
                        JSONArray aw = y.optJSONArray("arrows");
                        for (int u = 0; aw != null && u < aw.length(); u++) lane.arrows.add(aw.optString(u));
                        ln.lanes.add(lane);
                    }
                    s.lanes.add(ln);
                }
                JSONArray sn = o.optJSONArray("signs");
                for (int q = 0; sn != null && q < sn.length(); q++) {
                    JSONObject x = sn.optJSONObject(q);
                    if (x == null) continue;
                    SignEvent e = new SignEvent();
                    e.start = x.optInt("start"); e.end = x.optInt("end"); e.rank = x.optInt("rank");
                    e.detail = x.optString("detail", ""); e.arrow = x.optString("arrow", "");
                    e.title = x.isNull("title") ? null : x.optString("title", null);
                    JSONObject sh = x.optJSONObject("shields");
                    if (sh != null) for (java.util.Iterator<String> it = sh.keys(); it.hasNext(); ) {
                        String tk = it.next(); JSONObject v = sh.optJSONObject(tk);
                        if (v != null) e.shields.put(tk, new String[]{v.optString("text", ""), String.valueOf(v.optLong("type", 0))});
                    }
                    s.signs.add(e);
                }
                n.steps.add(s);
            }
            out.add(n);
        }
        return out;
    }

    private static void ints(JSONArray a, List<Integer> into) {
        for (int k = 0; a != null && k < a.length(); k++) into.add(a.optInt(k));
    }
}
