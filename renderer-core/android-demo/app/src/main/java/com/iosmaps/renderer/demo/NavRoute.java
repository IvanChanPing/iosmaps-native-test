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
 * NavRoute — real turn-by-turn route data for the iOS nav screen (IosNavView). NOT CONNECTED YET:
 * nothing calls this class; IosNavView still plays its DEMO route (user 2026-12-04: "put in, to be connected later").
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
 * Not included yet: lane arrows (server sent none for the routes tested), per-turn spoken text, routing-path-leg line.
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
    }

    /** A spoken line the server provides, valid between start and end metres-to-go. */
    static final class Spoken { int start, end; String text = ""; }

    String name, label;
    double distanceMeters;
    int expectedTimeSec, staticTravelTimeSec, historicTravelTimeSec;
    final List<double[]> polyline = new ArrayList<>();   // {lat, lng}
    final List<Step> steps = new ArrayList<>();
    final List<Spoken> spoken = new ArrayList<>();
    final List<Integer> trafficColors = new ArrayList<>(), trafficColorOffsets = new ArrayList<>();

    interface Callback {
        void onRoutes(List<NavRoute> routes);   // first = main route; called on the worker thread
        void onError(String reason);
    }

    private static final ExecutorService POOL = Executors.newSingleThreadExecutor();

    /** Fetches routes from (lat,lng) to (lat,lng); mode = drive | walk | cycle | transit. Runs off the main thread. */
    static void fetch(double fromLat, double fromLng, double toLat, double toLng, String mode, Callback cb) {
        POOL.execute(() -> {
            HttpURLConnection c = null;
            long t0 = System.currentTimeMillis();
            try {
                JSONObject body = new JSONObject()
                        .put("from", new JSONArray().put(fromLat).put(fromLng))
                        .put("to", new JSONArray().put(toLat).put(toLng))
                        .put("mode", mode);
                c = (HttpURLConnection) new URL(RELAY_URL).openConnection();
                c.setConnectTimeout(10_000); c.setReadTimeout(30_000);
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
                DiagLog.log("iosnav route ok routes=" + routes.size() + " ms=" + (System.currentTimeMillis() - t0)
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
            ints(r.optJSONArray("trafficColors"), n.trafficColors);
            ints(r.optJSONArray("trafficColorOffsets"), n.trafficColorOffsets);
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
