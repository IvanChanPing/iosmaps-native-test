package com.iosmaps.renderer.demo;

import android.content.Context;
import android.content.SharedPreferences;
import android.location.Location;
import android.os.Handler;
import android.os.Looper;

import java.util.ArrayList;
import java.util.List;

/**
 * NavSession — one LIVE trip to a chosen place (not the demo): GPS fix -> NavEngine -> what the nav screen, the map
 * overlay and the notification show. Lives in the app process while NavService (foreground service) keeps it alive, so
 * guidance continues when the app is in the background or the screen is off, and a recreated MapActivity (rotation,
 * returning from the notification) re-attaches to the same trip (NavSession.current()).
 *
 * How a trip starts: long-press the map -> "Dropped Pin" card -> "Directions" (MapActivity) -> NavSession.start().
 * Phases (the screen shows each one, nothing silent):
 *   LOCATING  — waiting for the first GPS fix (iOS string "Locating");
 *   LOADING   — asking the relay for iOS's route ("Getting directions to …");
 *   FAILED    — no route ("Directions Not Available" + "Try Again"); failReason says why (HTTP code / no network / empty);
 *   GUIDING   — following the route;  REROUTING — off route, new route requested ("Rerouting…");
 *   ARRIVED   — at the destination ("Arrived"); iOS AutomaticallyEndOnArrival default is false, so the trip stays
 *               until End Route.
 * Route refresh: every 120 s (iOS NavigationConfig ETAUpdateInterval, REA) the route is asked again from the car's
 * position; when it is the same way (same remaining maneuvers) it replaces the current one silently, which updates the
 * time left and traffic; a different way is only logged (offering it is a separate feature).
 * Reroute: NavEngine decides (iOS rules), this asks the relay from the fix with the car's course.
 * Settings used: Avoid Tolls / Avoid Highways (IosNavView keys, sent with every request).
 * Restore after the app process dies: the destination is saved (prefs "nav-trip"); MapActivity offers iOS's
 * "Resume Route to <name>" banner on next start.
 * Logging: DiagLog "iosnav session ..." (auto-uploaded in diagnostics builds).
 * Status: compile-only + NavEngine box replay; phone UNVERIFIED.
 */
final class NavSession {
    enum Phase { LOCATING, LOADING, FAILED, GUIDING, REROUTING, ARRIVED }
    interface Listener { void onSession(NavSession s); }

    static final long ETA_UPDATE_INTERVAL_MS = 120_000;   // NavigationConfig ETAUpdateInterval 120 s (REA)
    static final String PREFS = "nav-trip";

    private static NavSession current;
    static NavSession current() { return current; }

    // Purpose: correlate accepted/rejected fixes with a particular live trip, without retaining location data.
    // Invocation: session creation and existing GPS/end paths. Contract: diagnostic-only process-local IDs;
    // sample four fixes plus decision changes to preserve the existing bounded upload queue.
    // Verification: Java parsing/source review; real GPS decision traces remain UNVERIFIED.
    private static final java.util.concurrent.atomic.AtomicLong DIAGNOSTIC_IDS = new java.util.concurrent.atomic.AtomicLong();
    private static final int DIAGNOSTIC_FIX_SAMPLES = 4;
    final long diagnosticId = DIAGNOSTIC_IDS.incrementAndGet();
    private long diagnosticFixCount, diagnosticAcceptedFixes, diagnosticStaleFixes;
    private String diagnosticLastFixDecision;

    final double destLat, destLng; final String destName;
    Phase phase = Phase.LOCATING;
    String failReason = "";
    NavRoute route;                       // route being driven
    List<NavRoute> alternates = new ArrayList<>();
    NavEngine engine;
    NavEngine.Status status;              // latest engine result (null before the route)
    NavEngine.Fix lastFix;                // latest real GPS fix
    long lastFixMs;                       // System.currentTimeMillis() of it
    boolean stepsOnly;                    // iOS 'Steps' mode: browse the route, no turn-by-turn voice
    boolean preciseLocation = true;       // false when only approximate location is allowed
    int routeVersion;                     // +1 whenever a new route is installed (screen rebuilds its step list)
    private final Context app;
    private final SharedPreferences settings;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final List<Listener> listeners = new ArrayList<>();
    private int requestGen;
    private long lastRefreshMs;
    private boolean ended;
    private NavPrompter prompter;         // speaks the turn lines (lives with the trip, not with the screen)

    private NavSession(Context ctx, double lat, double lng, String name) {
        app = ctx.getApplicationContext();
        destLat = lat; destLng = lng; destName = name;
        settings = app.getSharedPreferences("ios-nav-settings", Context.MODE_PRIVATE);
    }

    /** Purpose: start a live trip and identify it across service/fix diagnostics.
     * Invocation: existing Directions, Real Nav and Resume flow through MapActivity.
     * Contract: end the previous trip, persist this destination and start GPS as before; IDs only label diagnostics.
     * Verification: Java parsing/source review; phone start and diagnostic delivery remain UNVERIFIED. */
    static NavSession start(Context ctx, double lat, double lng, String name) { return start(ctx, lat, lng, name, false); }

    /** steps = iOS 'Steps' trip: same route + GPS, but the screen browses maneuvers and nothing is spoken. */
    static NavSession start(Context ctx, double lat, double lng, String name, boolean steps) {
        if (current != null) current.end("replaced");
        current = new NavSession(ctx, lat, lng, name);
        current.stepsOnly = steps;
        current.prompter = new NavPrompter(ctx);
        ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
                .putLong("lat", Double.doubleToLongBits(lat)).putLong("lng", Double.doubleToLongBits(lng))
                .putString("name", name).apply();
        DiagLog.log("iosnav session start dest=" + name + " trip=" + current.diagnosticId);
        NavService.start(ctx);
        current.ui.postDelayed(current.tick, 1000);
        return current;
    }

    /** Saved destination of a trip that was running when the app process ended, or null. */
    static Object[] savedTrip(Context ctx) {
        SharedPreferences p = ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        if (!p.contains("name")) return null;
        return new Object[]{Double.longBitsToDouble(p.getLong("lat", 0)), Double.longBitsToDouble(p.getLong("lng", 0)), p.getString("name", "")};
    }
    static void clearSavedTrip(Context ctx) { ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().clear().apply(); }

    void addListener(Listener l) { if (!listeners.contains(l)) listeners.add(l); l.onSession(this); }
    void removeListener(Listener l) { listeners.remove(l); }

    /** Purpose: stop the existing trip and retain sampled GPS totals for diagnosis.
     * Invocation: End Route or session replacement. Contract: existing teardown/order and saved-trip clearing remain;
     * counters are diagnostic only and repeated end calls cannot change the terminal decision.
     * Verification: Java parsing/source review; phone teardown and correlation remain UNVERIFIED. */
    void end(String why) {
        if (ended) { DiagLog.log("iosnav gps-diag already-ended trip=" + diagnosticId); return; }
        ended = true; requestGen++;
        ui.removeCallbacks(tick);
        clearSavedTrip(app);
        if (current == this) current = null;
        NavService.stop(app);
        if (prompter != null) prompter.release();
        DiagLog.log("iosnav session end why=" + why + " trip=" + diagnosticId + " fixes=" + diagnosticFixCount
                + " accepted=" + diagnosticAcceptedFixes + " stale=" + diagnosticStaleFixes);
        for (Listener l : new ArrayList<>(listeners)) l.onSession(this);
        listeners.clear();
    }
    boolean isEnded() { return ended; }

    /** "Try Again" after FAILED. */
    void retry() {
        if (ended) return;
        DiagLog.log("iosnav session retry");
        if (!preciseLocation) { fail(false, "precise"); return; }
        if (lastFix == null || !NavService.isRunning()) {   // GPS / service failed earlier: start it again
            setPhase(Phase.LOCATING);
            NavService.start(app);
            return;
        }
        requestRoute(lastFix, false);
    }

    /** Purpose: distinguish each existing location acceptance gate before the first route request.
     * Invocation: NavService cached or listener delivery on the main thread. Contract: ended/precise checks retain
     * their order; >10 s elapsed age stays rejected. Only diagnostic counters/records are added, without coordinates.
     * Verification: Java parsing/source review; actual callback receipt and acceptance remain UNVERIFIED. */
    void onLocation(Location l) {
        diagnosticFixCount++;
        if (ended || !preciseLocation) { traceFix(ended ? "ended" : "imprecise", -1); return; }   // precise location required
        // fix time = when the fix was taken (elapsed-realtime age), not when it was delivered (review B03)
        long ageMs = (android.os.SystemClock.elapsedRealtimeNanos() - l.getElapsedRealtimeNanos()) / 1_000_000L;
        if (ageMs > 10_000) { diagnosticStaleFixes++; traceFix("stale", ageMs); DiagLog.log("iosnav session stale fix ignored ageMs=" + ageMs); return; }
        NavEngine.Fix f = new NavEngine.Fix(l.getLatitude(), l.getLongitude(),
                l.hasAccuracy() ? l.getAccuracy() : -1,
                l.hasBearing() ? l.getBearing() : -1,
                l.hasBearingAccuracy() ? l.getBearingAccuracyDegrees() : -1,
                l.hasSpeed() ? l.getSpeed() : -1,
                System.currentTimeMillis() - Math.max(0, ageMs));
        lastFix = f; lastFixMs = f.timeMs;
        diagnosticAcceptedFixes++;
        if (phase == Phase.FAILED) { traceFix("waiting-retry", ageMs); return; }   // waiting for Try Again
        if (phase == Phase.LOCATING) { traceFix("request-route", ageMs); requestRoute(f, false); return; }
        traceFix("accepted", ageMs);
        if (engine == null) { notifyListeners(); return; }
        NavEngine.Status s = engine.onFix(f);
        apply(s, f);
    }

    // Purpose: bounded, coordinate-free evidence for otherwise silent GPS gates.
    // Invocation: onLocation at the actual decision. Contract: first four decisions plus changes; age -1 means
    // not inspected because an earlier gate rejected delivery. Counts continue when repeated records are omitted.
    // Verification: Java parsing/source review; upload and phone decision coverage remain UNVERIFIED.
    private void traceFix(String decision, long ageMs) {
        if (diagnosticFixCount <= DIAGNOSTIC_FIX_SAMPLES || !decision.equals(diagnosticLastFixDecision))
            DiagLog.log("iosnav gps-diag fix trip=" + diagnosticId + " seq=" + diagnosticFixCount + " decision=" + decision
                    + " elapsedAgeMs=" + ageMs + " phase=" + phase + " ended=" + ended + " precise=" + preciseLocation
                    + " gen=" + requestGen);
        diagnosticLastFixDecision = decision;
    }

    /** NavService says only approximate location is allowed (no turn-by-turn without precise location). */
    void setPrecise(boolean precise) {
        if (preciseLocation == precise) return;
        preciseLocation = precise;
        DiagLog.log("iosnav session precise=" + precise);
        if (!precise) fail(false, "precise"); else notifyListeners();
    }

    /** NavService could not run GPS (foreground start refused, Location Services off, no permission). */
    void serviceFailed(String reason) {
        if (ended) return;
        DiagLog.log("iosnav session service failed: " + reason);
        failReason = reason; requestGen++;
        setPhase(Phase.FAILED);
    }

    private void apply(NavEngine.Status s, NavEngine.Fix f) {
        NavEngine.Status prev = status;
        status = s;
        if (prev == null || prev.step != s.step || prev.offRoute != s.offRoute || prev.arrived != s.arrived || prev.projecting != s.projecting)
            DiagLog.log("iosnav engine step=" + s.step + " toManeuver=" + Math.round(s.toManeuver) + " remaining=" + Math.round(s.remaining)
                    + " sec=" + Math.round(s.remainingSec) + " onRoute=" + s.onRoute + " misses=" + s.misses + " projecting=" + s.projecting
                    + " dFromRoute=" + Math.round(s.distanceFromRoute) + " note=" + s.note);
        if (s.arrived && phase != Phase.ARRIVED) { setPhase(Phase.ARRIVED); return; }
        if (s.wantsReroute && phase == Phase.GUIDING && f != null) {
            engine.noteReroute(f);
            requestRoute(f, true);
            return;
        }
        if (f != null && phase == Phase.GUIDING && f.timeMs - lastRefreshMs >= ETA_UPDATE_INTERVAL_MS && s.onRoute) refresh(f);
        notifyListeners();
    }

    // 1 s clock: GPS-gap projection (NavEngine.onTick) and a redraw so "Locating" can appear when fixes stop.
    private final Runnable tick = new Runnable() {
        @Override public void run() {
            if (ended) return;
            if (engine != null && (phase == Phase.GUIDING || phase == Phase.REROUTING)) {
                NavEngine.Status s = engine.onTick(System.currentTimeMillis());
                if (s != null) apply(s, null); else notifyListeners();
            } else notifyListeners();
            ui.postDelayed(this, 1000);
        }
    };

    /** Seconds since the last real GPS fix (Long.MAX_VALUE before the first). */
    long secondsWithoutFix() { return lastFixMs == 0 ? Long.MAX_VALUE : (System.currentTimeMillis() - lastFixMs) / 1000; }

    private NavRoute.Options options(NavEngine.Fix f) {
        NavRoute.Options o = new NavRoute.Options();
        o.avoidTolls = settings.getBoolean(IosNavView.KEY_AVOID_TOLLS, false);
        o.avoidHighways = settings.getBoolean(IosNavView.KEY_AVOID_HIGHWAYS, false);
        o.course = f != null && f.course >= 0 && f.speed > 0 ? f.course : -1;   // course only when moving
        return o;
    }

    // Purpose: correlate the first native route request with its accepted fix and trip.
    // Invocation: accepted LOCATING fix, retry or reroute. Contract: existing generation and phase ordering retained;
    // adding IDs to the existing log does not change fetch arguments, callbacks or cancellation.
    // Verification: Java parsing/source review; actual fix-to-request transition remains UNVERIFIED.
    private void requestRoute(NavEngine.Fix from, boolean reroute) { requestRoute(from, reroute, 0, ++requestGen); }

    /**
     * Same, attempt n of a request generation. A dropped connection (IOException) or a 5xx from the relay is retried
     * (user 2026-12-06: route lookups were failing after ~32 s on a slow box) up to NAV_ROUTE_RETRIES times (live hook,
     * default 2) after a random wait of 0..min(4 s, 1 s * 2^n) ("full jitter" backoff). The lookup is read-only and the
     * relay caches identical requests for 60 s, so repeating it is safe. 4xx answers are not retried.
     */
    private void requestRoute(NavEngine.Fix from, boolean reroute, int attempt, int gen) {
        setPhase(reroute ? Phase.REROUTING : Phase.LOADING);
        DiagLog.log("iosnav session request " + (reroute ? "reroute" : "route") + " trip=" + diagnosticId + " gen=" + gen + " attempt=" + attempt);
        NavRoute.fetch(from.lat, from.lng, destLat, destLng, "drive", options(from), new NavRoute.Callback() {
            @Override public void onRoutes(List<NavRoute> routes) {
                ui.post(() -> {
                    if (gen != requestGen || ended) return;
                    if (routes.isEmpty() || routes.get(0).steps.isEmpty() || routes.get(0).polyline.size() < 2) {
                        fail(reroute, "no route in the reply");
                        return;
                    }
                    if (!install(routes, reroute ? "reroute" : "route")) { fail(reroute, "no route in the reply"); return; }
                    lastRefreshMs = System.currentTimeMillis();
                    setPhase(Phase.GUIDING);
                    if (lastFix != null) apply(engine.onFix(lastFix), null);
                });
            }
            @Override public void onError(String reason) {
                ui.post(() -> {
                    if (gen != requestGen || ended) return;
                    int max = (int) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("NAV_ROUTE_RETRIES", 2d);
                    boolean transientError = !reason.startsWith("HTTP ") || reason.startsWith("HTTP 5");
                    if (transientError && attempt < max) {
                        long waitMs = (long) (Math.random() * Math.min(4000d, 1000d * (1 << attempt)));
                        DiagLog.log("iosnav session " + (reroute ? "reroute" : "route") + " retry " + (attempt + 1) + "/" + max
                                + " in " + waitMs + "ms after " + reason + " trip=" + diagnosticId + " gen=" + gen);
                        ui.postDelayed(() -> { if (gen == requestGen && !ended) requestRoute(from, reroute, attempt + 1, gen); }, waitMs);
                        return;
                    }
                    fail(reroute, reason);
                });
            }
        });
    }

    private void fail(boolean reroute, String reason) {
        DiagLog.log("iosnav session " + (reroute ? "reroute" : "route") + " failed: " + reason);
        if (reroute && engine != null) { setPhase(Phase.GUIDING); return; }   // keep the old route; NavEngine asks again later
        failReason = reason;
        setPhase(Phase.FAILED);
    }

    /** Silent route update (iOS ETAUpdateInterval): same remaining maneuvers -> take the fresh route (time, traffic). */
    private void refresh(NavEngine.Fix f) {
        lastRefreshMs = f.timeMs;
        final int gen = requestGen;
        NavRoute.fetch(f.lat, f.lng, destLat, destLng, "drive", options(f), new NavRoute.Callback() {
            @Override public void onRoutes(List<NavRoute> routes) {
                ui.post(() -> {
                    if (gen != requestGen || ended || phase != Phase.GUIDING || routes.isEmpty() || status == null) return;
                    NavRoute fresh = routes.get(0);
                    boolean same = sameWay(fresh, route, status.step);
                    DiagLog.log("iosnav session refresh same=" + same + " sec=" + fresh.expectedTimeSec + " (was " + Math.round(status.remainingSec) + ")");
                    if (same && install(routes, "refresh") && lastFix != null) apply(engine.onFix(lastFix), null);
                });
            }
            @Override public void onError(String reason) { DiagLog.log("iosnav session refresh failed " + reason); }
        });
    }

    /** The fresh route (starting at the car) does the same maneuvers as what is left of the current one. */
    static boolean sameWay(NavRoute fresh, NavRoute cur, int curStep) {
        if (cur == null) return false;
        List<String> a = new ArrayList<>(), b = new ArrayList<>();
        for (int i = 1; i < fresh.steps.size(); i++) a.add(key(fresh.steps.get(i)));
        for (int i = Math.max(curStep, 1); i < cur.steps.size(); i++) b.add(key(cur.steps.get(i)));
        return !a.isEmpty() && a.equals(b);
    }
    private static String key(NavRoute.Step s) { return s.maneuver + "|" + (s.names.isEmpty() ? "" : s.names.get(0)); }

    /**
     * The user tapped alternate route i on the map (2026-12-06): it becomes the route; the old route becomes an alternate.
     * Same path as a reroute install (engine, step list, voice prefetch follow routeVersion). Refreshes only take a fresh
     * route when it does the same remaining maneuvers, so a later refresh does not switch back on its own.
     */
    boolean selectAlternate(int i) {
        if (ended || route == null || i < 0 || i >= alternates.size()) return false;
        List<NavRoute> order = new ArrayList<>();
        order.add(alternates.get(i));
        order.add(route);
        for (int k = 0; k < alternates.size(); k++) if (k != i) order.add(alternates.get(k));
        if (!install(order, "alternate picked")) return false;
        lastRefreshMs = System.currentTimeMillis();
        if (lastFix != null) apply(engine.onFix(lastFix), null); else notifyListeners();
        return true;
    }

    /** Installs routes[0]; false (nothing changed) when it has no steps or no line to follow (review B15). */
    private boolean install(List<NavRoute> routes, String why) {
        NavRoute r = routes.get(0);
        int n = r.steps.size();
        if (n == 0 || r.polyline.size() < 2) { DiagLog.log("iosnav session install " + why + " rejected: empty route"); return false; }
        int[] ends = new int[n]; double[] dist = new double[n]; int[] secs = new int[n];
        for (int i = 0; i < n; i++) { NavRoute.Step s = r.steps.get(i); ends[i] = s.endIndex; dist[i] = s.distanceMeters; secs[i] = s.expectedTimeSec; }
        double originSuppress = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("NAV_REROUTE_ORIGIN_SUPPRESS_M", 0d);
        engine = NavEngine.replaceRoute(engine, new NavEngine(r.polyline, ends, dist, secs, r.arrival, originSuppress));
        route = r;
        alternates = new ArrayList<>(routes.subList(1, routes.size()));
        routeVersion++;
        DiagLog.log("iosnav session install " + why + " name=" + r.name + " steps=" + n + " m=" + Math.round(r.distanceMeters)
                + " s=" + r.expectedTimeSec + " arrival=" + (r.arrival != null) + " alternates=" + alternates.size());
        return true;
    }

    // Purpose: identify the trip/generation owning an existing phase transition.
    // Invocation: existing session state paths. Contract: preserve notification ordering and phase assignment;
    // diagnostic IDs do not choose states. Verification: Java parsing/source review; phone phases UNVERIFIED.
    private void setPhase(Phase p) {
        if (phase != p) DiagLog.log("iosnav session phase " + phase + " -> " + p + (p == Phase.FAILED ? " (" + failReason + ")" : "")
                + " trip=" + diagnosticId + " gen=" + requestGen);
        phase = p;
        notifyListeners();
    }

    private void notifyListeners() {
        if (prompter != null && !ended && !stepsOnly) prompter.onSession(this);
        for (Listener l : new ArrayList<>(listeners)) l.onSession(this);
    }
}
