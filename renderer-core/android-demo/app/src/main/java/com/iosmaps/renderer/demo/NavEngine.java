package com.iosmaps.renderer.demo;

import java.util.ArrayList;
import java.util.List;

/**
 * NavEngine — live turn-by-turn tracking for a REAL route (not the demo): matches every GPS fix to the route, advances
 * the steps, measures distance to the next maneuver / to the end, estimates time left, detects going off route and
 * when to reroute, projects the car along the route when GPS goes quiet, and detects arrival.
 *
 * Plain Java (no Android types) so the box can replay drives through it (tools/NavEngineReplay.java, not shipped).
 * Every rule is a port of iOS 24B156 code read with REA (decompiles in /tmp/navtrk/c, journal
 * docs/NAV_DATA_DIRECTIONS_JOURNAL.md entry "2026-12-05 iOS route tracking spec"); values that are NOT iOS's are marked
 * DESIGN or UNREAD.
 *
 * Route matching = -[GEORouteMatcher matchToRouteWithLocation:previousRouteMatch:] (GeoServices):
 *   - segments: from the start of the step of the previous match, every route segment whose nearest point is within
 *     maxMatchDistanceFromPreviousRouteMatch (1000 m, -[GEORouteMatcher initWithRoute:auditToken:]); iteration stops at
 *     the first segment beyond 1000 m once past the previous match (_forEachSegmentNearLocation:previousRouteMatch:handler:).
 *   - candidate (_candidateForSegment:location:previousRouteMatch:): when the course is usable, rejected if the segment's
 *     bearing differs from the course by more than courseAccuracy + 45 deg; score = 1 - d / (horizontalAccuracy + 50)
 *     (+ _scoreModifierForStep, which returns 0); good match = score > 0. Best 3 kept (_considerCandidateMatch:), top wins.
 *   - a fix with horizontalAccuracy > 200 m keeps the previous match (GEONavigationDrivingMapMatcher matchLocation).
 * Tracker = -[MNTurnByTurnLocationTracker _updateStateForLocation:] (Navigation): good route match -> on route, miss count 0;
 *   a miss -> miss count + 1, off route once the count passes 4 (5th miss). iOS reroutes when its road matcher puts the car
 *   on a different road (MNLocation state 2); this app has no road matcher (iOS needs road tiles for it), so DESIGN: it
 *   asks for a reroute on that 5th miss.
 * Reroute permission = _allowRerouteForLocation:outError: with NavigationConfig defaults: previous reroute >= 25 m away
 *   (MinimumDistanceBetweenReroutes) and >= 3 s ago (MinimumTimeBetweenReroutes); at most 5 (RerouteThrottleCount) per
 *   30 s (RerouteThrottleInterval). Near the origin iOS also suppresses (GeoServices MaxDistanceFromOriginToSuppressReroute):
 *   that default is UNREAD, so the check is off (live key NAV_REROUTE_ORIGIN_SUPPRESS_M, default 0 = off).
 * Arrival = -[_MNArrivalUpdaterState _checkForArrival]: the server's arrival parameters when present (distance left
 *   along the leg <= endOfRouteDistanceThreshold, inside an arrival point's radius, or inside an arrival map region);
 *   otherwise -[GEOComposedRoute checkDrivingArrivalForCoordinate:...]: less than 10 m left along the route, or within
 *   30 m (straight line) of the route's last point.
 * GPS gap = MNTunnelLocationProjector: after LocationOverdueTimeoutForTunnel (3 s) without a fix while on route, the car
 *   is moved along the route at its last speed; a real fix ends projection only if horizontalAccuracy <= 65 m, course >= 0
 *   and speed >= 0 (-[MNDrivingTurnByTurnLocationTracker _matchedLocationForLocation:]).
 * Distances use the haversine with R = 6367000 m, as iOS's matcher does.
 *
 * Logging: the caller logs state changes (DiagLog "iosnav engine ..."); this class only returns results.
 * Status: box JVM replay only (see the journal); never run on a phone yet.
 */
final class NavEngine {
    // ---- iOS values (REA, see class comment) ----
    static final double MAX_MATCH_DISTANCE_M = 1000;      // GEORouteMatcher field 0x20 = 1000.0
    static final double ACCURACY_PAD_M = 50;              // score = 1 - d / (acc + 50)
    static final double COURSE_PAD_DEG = 45;              // reject when |delta| > courseAccuracy + 45
    static final double IGNORE_ACCURACY_ABOVE_M = 200;    // driving map matcher keeps the previous match
    static final int OFF_ROUTE_MISSES = 5;                // state 3 once the count passes 4
    static final double MIN_REROUTE_DISTANCE_M = 25;      // MinimumDistanceBetweenReroutes
    static final long MIN_REROUTE_INTERVAL_MS = 3_000;    // MinimumTimeBetweenReroutes
    static final int REROUTE_THROTTLE_COUNT = 5;          // RerouteThrottleCount
    static final long REROUTE_THROTTLE_WINDOW_MS = 30_000; // RerouteThrottleInterval
    static final long GPS_OVERDUE_MS = 3_000;             // LocationOverdueTimeoutForTunnel
    static final double PROJECTION_EXIT_ACCURACY_M = 65;  // accept a real fix while projecting
    static final double ARRIVAL_LEFT_ON_ROUTE_M = 10;     // GEOComposedRoute checkDrivingArrival...
    static final double ARRIVAL_RADIUS_M = 30;
    static final double EARTH_R = 6367000;
    static final double PRE_ARRIVAL_REROUTE_ACCURACY_M = 50;   // MinLocationAccuracyForPreArrivalReroute

    /** One GPS fix. Negative accuracy / course / speed = not available (CLLocation convention). */
    static final class Fix {
        double lat, lng, accuracy = -1, course = -1, courseAccuracy = -1, speed = -1; long timeMs;
        Fix(double lat, double lng, double accuracy, double course, double courseAccuracy, double speed, long timeMs) {
            this.lat = lat; this.lng = lng; this.accuracy = accuracy; this.course = course;
            this.courseAccuracy = courseAccuracy; this.speed = speed; this.timeMs = timeMs;
        }
    }

    /** Arrival rules the server sent for this leg (null fields = none). */
    static final class Arrival {
        double endOfRouteDistance = -1, gateDistance = -1;
        final List<double[]> points = new ArrayList<>();   // {lat, lng, radius}
        final List<double[]> boxes = new ArrayList<>();    // {south, west, north, east, action}
    }

    /** What the screen needs after each fix. */
    static final class Status {
        boolean onRoute, offRoute, wantsReroute, arrived, projecting, goodMatch;
        int step;                     // index of the maneuver being approached (steps[step] ends at its endIndex)
        double toManeuver;            // metres along the route to that maneuver
        double remaining;             // metres along the route to the end
        double remainingSec;          // time left from the route's step times
        double along;                 // metres from the start of the route to the car
        double lat, lng, course;      // car position snapped to the route + route direction there (deg)
        double distanceFromRoute;     // metres from the raw fix to the route (0 when projecting)
        double speed;                 // m/s (last real fix; -1 unknown)
        int misses;                   // consecutive off-route fixes
        String note = "";             // why: "match", "miss", "ignored-accuracy", "projected", "arrived-...", "reroute-..."
    }

    private final double[] lat, lng, cum;    // route points and distance from start (m)
    private final int[] stepEnd;             // per step: route point index where its maneuver is
    private final double[] stepEndDist;      // per step: distance from start to its maneuver
    private final int[] stepTime;            // per step: expected seconds
    private final Arrival arrival;
    private final double total;
    private final double originSuppressM;

    // tracker state
    private double prevAlong = -1; private int prevSeg = -1; private int prevStep = 0;
    private int misses; private boolean offRoute, arrived;
    private final List<Long> rerouteTimes = new ArrayList<>();
    private double[] lastReroute;            // {lat, lng}
    private Fix lastFix; private long lastRealMs; private boolean projecting;
    private double lastSpeed = -1;
    private Status last;

    /**
     * @param polyline route points {lat, lng}
     * @param stepEndIndex per step, the polyline index of its maneuver (NavRoute.Step.endIndex; -1 = unknown: then the
     *                     step's own distance is used)
     * @param stepDistance per step, metres (used only when an endIndex is missing)
     * @param stepSeconds  per step, expected seconds
     */
    NavEngine(List<double[]> polyline, int[] stepEndIndex, double[] stepDistance, int[] stepSeconds, Arrival arrival,
              double originSuppressM) {
        int n = polyline.size();
        lat = new double[n]; lng = new double[n]; cum = new double[n];
        for (int i = 0; i < n; i++) {
            lat[i] = polyline.get(i)[0]; lng[i] = polyline.get(i)[1];
            if (i > 0) cum[i] = cum[i - 1] + hav(lat[i - 1], lng[i - 1], lat[i], lng[i]);
        }
        total = n == 0 ? 0 : cum[n - 1];
        int s = stepEndIndex.length;
        stepEnd = new int[s]; stepEndDist = new double[s]; stepTime = stepSeconds.clone();
        double acc = 0;
        for (int i = 0; i < s; i++) {
            acc += stepDistance[i];
            int e = stepEndIndex[i];
            if (e >= 0 && e < n) { stepEnd[i] = e; stepEndDist[i] = cum[e]; }
            else { stepEndDist[i] = Math.min(total, acc); stepEnd[i] = indexAt(stepEndDist[i]); }
            if (i > 0 && stepEndDist[i] < stepEndDist[i - 1]) stepEndDist[i] = stepEndDist[i - 1];
        }
        if (s > 0) stepEndDist[s - 1] = Math.max(stepEndDist[s - 1], total);
        this.arrival = arrival;
        this.originSuppressM = originSuppressM;
    }

    double totalMeters() { return total; }
    int stepCount() { return stepEnd.length; }
    double stepEndDistance(int i) { return stepEndDist[i]; }

    /** Feeds one real GPS fix. */
    Status onFix(Fix f) {
        if (projecting) {
            if (f.accuracy < 0 || f.accuracy > PROJECTION_EXIT_ACCURACY_M || f.course < 0 || f.speed < 0) {
                Status s = copyLast("projected-ignore-fix");
                return s;
            }
            projecting = false;
        }
        if (f.accuracy > IGNORE_ACCURACY_ABOVE_M && last != null) return copyLast("ignored-accuracy");
        // only an accepted fix counts as "GPS alive" (review B03: rejected fixes must not stop projection)
        lastRealMs = f.timeMs;
        if (f.speed >= 0) lastSpeed = f.speed;
        lastFix = f;
        return track(f, match(f), false);
    }

    /** Called about once a second; moves the car along the route when GPS has been quiet for 3 s while on route. */
    Status onTick(long nowMs) {
        if (last == null || arrived || !last.onRoute || lastRealMs == 0) return null;
        if (nowMs - lastRealMs < GPS_OVERDUE_MS) return null;
        double v = lastSpeed > 0 ? lastSpeed : 0;
        double dt = (nowMs - (projecting ? projectedAt : lastRealMs)) / 1000.0;
        projecting = true; projectedAt = nowMs;
        // DESIGN (review B02): projection never passes the maneuver ahead (which way the car went there is unknown) and
        // can never cause arrival; iOS's exact projection limit is not read.
        double along = Math.min(Math.min(total, stepEndDist[last.step]), last.along + v * dt);
        Match m = new Match(); m.along = along; m.seg = segAt(along); m.good = true; m.distance = 0;
        double[] p = pointAt(along); m.lat = p[0]; m.lng = p[1];
        return track(null, m, true);
    }
    private long projectedAt;

    /** Throws away the tracking state after a new route is installed (reroute / refresh). */
    static NavEngine replaceRoute(NavEngine old, NavEngine fresh) {
        if (old != null) {
            fresh.rerouteTimes.addAll(old.rerouteTimes);
            fresh.lastReroute = old.lastReroute;
            fresh.lastSpeed = old.lastSpeed;
        }
        return fresh;
    }

    /** Records that a reroute was requested at f (iOS _handleOffRouteForLocation adds the date + location). */
    void noteReroute(Fix f) {
        rerouteTimes.add(f.timeMs);
        while (rerouteTimes.size() > REROUTE_THROTTLE_COUNT) rerouteTimes.remove(0);
        lastReroute = new double[]{f.lat, f.lng};
    }

    /** _allowRerouteForLocation:outError: — returns null when allowed, else the reason. */
    String rerouteBlockedReason(Fix f) {
        if (originSuppressM > 0 && lat.length > 0 && hav(f.lat, f.lng, lat[0], lng[0]) < originSuppressM)
            return "too close to origin";
        if (!rerouteTimes.isEmpty()) {
            if (lastReroute != null && hav(f.lat, f.lng, lastReroute[0], lastReroute[1]) < MIN_REROUTE_DISTANCE_M)
                return "too close to the previous reroute location";
            if (f.timeMs - rerouteTimes.get(rerouteTimes.size() - 1) < MIN_REROUTE_INTERVAL_MS)
                return "previous reroute is too recent";
        }
        if (rerouteTimes.size() >= REROUTE_THROTTLE_COUNT
                && f.timeMs - rerouteTimes.get(rerouteTimes.size() - REROUTE_THROTTLE_COUNT) < REROUTE_THROTTLE_WINDOW_MS)
            return "throttled: " + REROUTE_THROTTLE_COUNT + " reroutes in " + REROUTE_THROTTLE_WINDOW_MS / 1000 + " s";
        return null;
    }

    // ---------------------------------------------------------------------------------------------------------------

    private static final class Match { double along, lat, lng, distance, score; int seg; boolean good; }

    /** GEORouteMatcher: best of the segment candidates (null when no segment is within 1000 m). */
    private Match match(Fix f) {
        int n = lat.length;
        if (n < 2) return null;
        // from the start of the step before the previous match's step, so a match that jumped past a turn too early can
        // come back (review B18)
        int startSeg = prevAlong < 0 ? 0 : Math.max(0, stepStartIndex(Math.max(0, prevStep - 1)));
        boolean useCourse = f.course >= 0 && f.courseAccuracy >= 0;   // DESIGN: Android without bearing accuracy -> no course test
        double acc = f.accuracy >= 0 ? f.accuracy : 0;
        Match[] top = new Match[3];
        double cosLat = Math.cos(Math.toRadians(f.lat));
        for (int i = startSeg; i < n - 1; i++) {
            double[] q = closest(f.lat, f.lng, cosLat, i);
            double d = hav(f.lat, f.lng, q[0], q[1]);
            if (d > MAX_MATCH_DISTANCE_M) {
                if (prevSeg >= 0 && i > prevSeg) break;   // past the previous match and far away: stop
                continue;
            }
            if (useCourse) {
                double delta = angleDiff(bearing(lat[i], lng[i], lat[i + 1], lng[i + 1]), f.course);
                if (Math.abs(delta) > f.courseAccuracy + COURSE_PAD_DEG) continue;
            }
            Match m = new Match();
            m.seg = i; m.lat = q[0]; m.lng = q[1]; m.distance = d;
            m.along = cum[i] + hav(lat[i], lng[i], q[0], q[1]);
            m.score = 1 - d / (acc + ACCURACY_PAD_M);
            m.good = m.score > 0;
            for (int k = 0; k < 3; k++) {
                if (top[k] == null || m.score > top[k].score) {
                    for (int j = 2; j > k; j--) top[j] = top[j - 1];
                    top[k] = m; break;
                }
            }
        }
        return top[0];
    }

    private Status track(Fix f, Match m, boolean projected) {
        Status s = new Status();
        s.projecting = projected;
        s.speed = lastSpeed;
        if (m != null && m.good) {
            misses = 0; offRoute = false;
            prevAlong = m.along; prevSeg = m.seg;
            s.goodMatch = true; s.note = projected ? "projected" : "match";
        } else {
            misses++;
            if (misses >= OFF_ROUTE_MISSES) offRoute = true;
            s.note = m == null ? "miss-none-within-1000m" : "miss";
        }
        s.misses = misses;
        s.offRoute = offRoute;
        s.onRoute = !offRoute;
        // Position shown: the snapped point while on route; the raw fix once off route.
        double along = prevAlong < 0 ? 0 : prevAlong;
        if (s.onRoute || f == null) {
            double[] p = pointAt(along); s.lat = p[0]; s.lng = p[1]; s.course = courseAt(along);
        } else {
            s.lat = f.lat; s.lng = f.lng; s.course = f.course >= 0 ? f.course : courseAt(along);
        }
        s.distanceFromRoute = m == null ? -1 : m.distance;
        s.along = along;
        int st = 0;   // movement-driven step: the first maneuver still ahead of the car (can go back, review B18)
        while (st < stepEndDist.length - 1 && along >= stepEndDist[st]) st++;
        prevStep = st;
        s.step = st;
        s.toManeuver = Math.max(0, stepEndDist[st] - along);
        s.remaining = Math.max(0, total - along);
        s.remainingSec = remainingSeconds(along, st);
        if (f != null && offRoute && !arrived) {
            String why = rerouteBlockedReason(f);
            // iOS _handleOffRouteForLocation: in the pre-arrival region no reroute unless accuracy < 50 m
            // (MinLocationAccuracyForPreArrivalReroute). DESIGN: pre-arrival region = within the server's arrival gate
            // distance (iOS's own pre-arrival test, _checkForPreArrival, was not fully read).
            if (why == null && arrival != null && arrival.gateDistance >= 0 && s.remaining <= arrival.gateDistance
                    && (f.accuracy < 0 || f.accuracy >= PRE_ARRIVAL_REROUTE_ACCURACY_M))
                why = "pre-arrival and accuracy " + Math.round(f.accuracy) + " m >= 50 m";
            s.wantsReroute = why == null;
            if (why != null) s.note = "reroute-blocked: " + why;
        }
        if (!arrived && f != null && arrivedAt(f, s)) arrived = true;
        s.arrived = arrived;
        if (arrived) { s.wantsReroute = false; if (!s.note.startsWith("arrived")) s.note = "arrived"; }
        last = s;
        return s;
    }

    /**
     * _MNArrivalUpdaterState _checkForArrival order: (1) nothing before the gate distance; (2) on route: within
     * endOfRouteDistance of the end; (3) regions: action 2 counts on route, action 3 off route (fix grown by its accuracy);
     * (4) on route, arrival points are skipped (iOS uses them on route only on parking-lot roads, which this app cannot
     * tell); off route: within a point's radius.
     */
    private boolean arrivedAt(Fix f, Status s) {
        if (arrival != null && (arrival.endOfRouteDistance >= 0 || !arrival.points.isEmpty() || !arrival.boxes.isEmpty())) {
            if (arrival.gateDistance >= 0 && s.remaining > arrival.gateDistance) return false;
            if (arrival.endOfRouteDistance >= 0 && s.onRoute && s.remaining <= arrival.endOfRouteDistance) {
                s.note = "arrived-end-of-route-distance"; return true;
            }
            double grow = f.accuracy > 0 ? f.accuracy : 0;
            double dLat = grow / 111_320.0, dLng = grow / (111_320.0 * Math.max(0.01, Math.cos(Math.toRadians(f.lat))));
            for (double[] b : arrival.boxes) {
                boolean counts = s.onRoute ? b[4] == 2 : b[4] == 3;
                if (counts && f.lat >= b[0] - dLat && f.lat <= b[2] + dLat && f.lng >= b[1] - dLng && f.lng <= b[3] + dLng) {
                    s.note = "arrived-arrival-region"; return true;
                }
            }
            if (s.onRoute) return false;
            for (double[] p : arrival.points) if (hav(f.lat, f.lng, p[0], p[1]) <= p[2]) { s.note = "arrived-arrival-point"; return true; }
            return false;
        }
        double left = s.remaining + (s.onRoute ? 0 : Math.max(0, s.distanceFromRoute));
        if (left < ARRIVAL_LEFT_ON_ROUTE_M) { s.note = "arrived-left-on-route"; return true; }
        int n = lat.length;
        if (n > 0 && hav(f.lat, f.lng, lat[n - 1], lng[n - 1]) <= ARRIVAL_RADIUS_M) { s.note = "arrived-radius"; return true; }
        return false;
    }

    /** Time left: the rest of the current step's time (by distance share) plus every later step's time. */
    private double remainingSec(double along, int st) {
        double sec = 0;
        double start = st == 0 ? 0 : stepEndDist[st - 1], len = stepEndDist[st] - start;
        double frac = len <= 0 ? 0 : Math.max(0, Math.min(1, (stepEndDist[st] - along) / len));
        sec += stepTime[st] * frac;
        for (int i = st + 1; i < stepTime.length; i++) sec += stepTime[i];
        return sec;
    }
    private double remainingSeconds(double along, int st) { return stepTime.length == 0 ? 0 : remainingSec(along, st); }

    private Status copyLast(String note) {
        if (last == null) { Status s = new Status(); s.note = note; return s; }
        Status s = new Status();
        s.onRoute = last.onRoute; s.offRoute = last.offRoute; s.arrived = last.arrived; s.projecting = projecting;
        s.goodMatch = last.goodMatch; s.step = last.step; s.toManeuver = last.toManeuver; s.remaining = last.remaining;
        s.remainingSec = last.remainingSec; s.along = last.along; s.lat = last.lat; s.lng = last.lng; s.course = last.course;
        s.distanceFromRoute = last.distanceFromRoute; s.speed = lastSpeed; s.misses = last.misses; s.note = note;
        return s;
    }

    // ---- geometry ----

    private int stepStartIndex(int step) { return step == 0 ? 0 : stepEnd[step - 1]; }

    private int segAt(double along) {
        int lo = 0, hi = cum.length - 1;
        while (lo < hi - 1) { int mid = (lo + hi) >>> 1; if (cum[mid] <= along) lo = mid; else hi = mid; }
        return lo;
    }
    private int indexAt(double along) { return cum.length == 0 ? 0 : Math.min(cum.length - 1, segAt(along) + 1); }

    /** Point on the route at a distance from the start. */
    double[] pointAt(double along) {
        int n = lat.length;
        if (n == 0) return new double[]{0, 0};
        if (n == 1 || along <= 0) return new double[]{lat[0], lng[0]};
        if (along >= total) return new double[]{lat[n - 1], lng[n - 1]};
        int i = segAt(along);
        double seg = cum[i + 1] - cum[i], t = seg <= 0 ? 0 : (along - cum[i]) / seg;
        return new double[]{lat[i] + (lat[i + 1] - lat[i]) * t, lng[i] + (lng[i + 1] - lng[i]) * t};
    }

    /** Direction of the route (deg from north) at a distance from the start. */
    double courseAt(double along) {
        int n = lat.length;
        if (n < 2) return 0;
        int i = Math.min(n - 2, segAt(Math.max(0, Math.min(total, along))));
        while (i < n - 2 && cum[i + 1] - cum[i] < 0.5) i++;
        return bearing(lat[i], lng[i], lat[i + 1], lng[i + 1]);
    }

    /** Nearest point of segment i to (la, lo), in a local flat frame (segments are short). */
    private double[] closest(double la, double lo, double cosLat, int i) {
        double ax = lng[i] * cosLat, ay = lat[i], bx = lng[i + 1] * cosLat, by = lat[i + 1], px = lo * cosLat, py = la;
        double dx = bx - ax, dy = by - ay, len2 = dx * dx + dy * dy;
        double t = len2 <= 0 ? 0 : Math.max(0, Math.min(1, ((px - ax) * dx + (py - ay) * dy) / len2));
        return new double[]{lat[i] + (lat[i + 1] - lat[i]) * t, lng[i] + (lng[i + 1] - lng[i]) * t};
    }

    static double hav(double la1, double lo1, double la2, double lo2) {
        double a = Math.sin(Math.toRadians(la2 - la1) / 2), b = Math.sin(Math.toRadians(lo2 - lo1) / 2);
        double h = a * a + b * b * Math.cos(Math.toRadians(la1)) * Math.cos(Math.toRadians(la2));
        return 2 * EARTH_R * Math.atan2(Math.sqrt(h), Math.sqrt(1 - h));
    }

    /** Initial bearing p1 -> p2, degrees 0..360 (same formula iOS's candidate test uses). */
    static double bearing(double la1, double lo1, double la2, double lo2) {
        double p1 = Math.toRadians(la1), p2 = Math.toRadians(la2), dl = Math.toRadians(lo2 - lo1);
        double y = Math.sin(dl) * Math.cos(p2), x = Math.cos(p1) * Math.sin(p2) - Math.sin(p1) * Math.cos(p2) * Math.cos(dl);
        double b = Math.toDegrees(Math.atan2(y, x)) % 360;
        return b < 0 ? b + 360 : b;
    }

    /** a - b folded into -180..180. */
    static double angleDiff(double a, double b) {
        double d = ((a % 360) + 360) % 360 - ((b % 360) + 360) % 360;
        if (d < -180) d += 360; else if (d > 180) d -= 360;
        return d;
    }
}
