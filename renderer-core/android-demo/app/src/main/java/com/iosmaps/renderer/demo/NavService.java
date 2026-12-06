package com.iosmaps.renderer.demo;

import android.Manifest;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.pm.ServiceInfo;
import android.location.Location;
import android.location.LocationListener;
import android.location.LocationManager;
import android.os.Build;
import android.os.IBinder;
import android.os.Looper;

/**
 * NavService — foreground service ("location" type) that keeps a live trip (NavSession) running while the app is in the
 * background or the screen is off: it owns the GPS listener and the ongoing "navigation notification".
 *
 * navNotification — the persistent notification while a trip runs (channel "Navigation", silent): title = next turn
 *   ("0.3 mi · Turn right onto Market St"), text = "Arrive 5:42 PM · 12 min · 3.1 mi" (or Locating / Rerouting… /
 *   Directions Not Available / Arrived); tapping it reopens the map with the nav screen (MapActivity, single top).
 * GPS: LocationManager GPS provider, 1 s / 0 m (iOS MNLocationProviderCLParameters: best-for-navigation accuracy,
 *   no distance filter). Only-approximate permission -> NavSession.setPrecise(false) (iOS "Precise Location: Off").
 * Started by NavSession.start(), stopped by NavSession.end(). If Android restarts the service without a session (process
 * death), it stops itself; MapActivity then offers "Resume Route to …".
 * Logging: DiagLog "iosnav service ...". Status: compile-only; phone UNVERIFIED.
 */
public final class NavService extends Service implements NavSession.Listener {
    static final String CHANNEL = "navigation";
    static final int NOTIFICATION_ID = 4711;
    // Purpose: correlate GPS delivery without retaining locations. Invocation: service creation and GPS events.
    // Contract: IDs/counters are diagnostic-only; four initial callbacks plus target changes avoid queue flooding.
    // Verification: source/Java parsing; actual phone delivery remains UNVERIFIED.
    private static final java.util.concurrent.atomic.AtomicLong DIAGNOSTIC_IDS = new java.util.concurrent.atomic.AtomicLong();
    private static final int DIAGNOSTIC_CALLBACK_SAMPLES = 4;
    private final long diagnosticId = DIAGNOSTIC_IDS.incrementAndGet();
    private long diagnosticCallbacks, diagnosticCacheForwards;
    private long diagnosticLastCurrentId = -1;
    private LocationManager lm;
    // All four callbacks overridden: below Android 11 the provider callbacks are abstract (review B01).
    private final LocationListener gps = new LocationListener() {
        @Override public void onLocationChanged(Location l) { onGps(l, "callback"); }
        @Override public void onProviderEnabled(String p) { DiagLog.log("iosnav service provider " + p + " on"); }
        @Override public void onProviderDisabled(String p) {
            DiagLog.log("iosnav service provider " + p + " off");
            NavSession s = NavSession.current();
            if (s != null) s.serviceFailed("Location Services Is Off");
        }
        @Override public void onStatusChanged(String p, int status, android.os.Bundle extras) { }
    };
    private static boolean running;
    static boolean isRunning() { return running; }
    private NavSession session;
    private String lastText = "";
    private long lastPost;

    static void start(Context ctx) {
        Intent i = new Intent(ctx, NavService.class);
        if (Build.VERSION.SDK_INT >= 26) ctx.startForegroundService(i); else ctx.startService(i);
    }
    static void stop(Context ctx) { ctx.stopService(new Intent(ctx, NavService.class)); }

    @Override public void onCreate() {
        super.onCreate();
        NotificationManager nm = getSystemService(NotificationManager.class);
        if (Build.VERSION.SDK_INT >= 26 && nm.getNotificationChannel(CHANNEL) == null) {
            NotificationChannel ch = new NotificationChannel(CHANNEL, "Navigation", NotificationManager.IMPORTANCE_LOW);
            ch.setDescription("Next turn while directions are running");
            ch.setShowBadge(false);
            nm.createNotificationChannel(ch);
        }
    }

    // Purpose: distinguish foreground-service entry from successful GPS registration.
    // Invocation: existing live trip start/retry. Contract: diagnostic scalars only; start/stop behavior unchanged.
    // Verification: Java parsing/source review; runtime registration and permissions remain UNVERIFIED.
    @Override public int onStartCommand(Intent intent, int flags, int startId) {
        DiagLog.log("iosnav gps-diag service-enter " + diagnosticState(NavSession.current()) + " startId=" + startId);
        Notification n = build("Directions", "Locating");
        try {
            if (Build.VERSION.SDK_INT >= 29) startForeground(NOTIFICATION_ID, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_LOCATION);
            else startForeground(NOTIFICATION_ID, n);
            DiagLog.log("iosnav gps-diag foreground-ok " + diagnosticState(NavSession.current()));
        } catch (RuntimeException e) {   // e.g. location permission missing -> Android refuses a location foreground service
            DiagLog.log("iosnav gps-diag foreground-error " + diagnosticState(NavSession.current()) + " type=" + e.getClass().getSimpleName());
            DiagLog.log("iosnav service startForeground failed " + e.getClass().getSimpleName() + ": " + e.getMessage());
            NavSession s = NavSession.current();
            if (s != null) s.serviceFailed("Navigation could not start in the background (" + e.getClass().getSimpleName() + ").");
            stopSelf();
            return START_NOT_STICKY;
        }
        session = NavSession.current();
        if (session == null || session.isEnded()) {
            DiagLog.log("iosnav gps-diag no-active-trip " + diagnosticState(session));
            DiagLog.log("iosnav service started without a trip -> stop");
            stopSelf();
            return START_NOT_STICKY;
        }
        running = true;
        session.addListener(this);
        startGps();
        DiagLog.log("iosnav service started");
        return START_NOT_STICKY;
    }

    // Purpose: explain cache withholding separately from GPS registration and callback delivery.
    // Invocation: existing service start. Contract: preserve provider selection and the strict <30 s wall-age gate;
    // elapsed age is diagnostic only. No coordinates or raw Location values enter the existing bounded uploader.
    // Verification: Java parsing/source review; cached and fresh phone observations remain UNVERIFIED.
    private void startGps() {
        boolean fine = checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) == PackageManager.PERMISSION_GRANTED;
        boolean coarse = checkSelfPermission(Manifest.permission.ACCESS_COARSE_LOCATION) == PackageManager.PERMISSION_GRANTED;
        DiagLog.log("iosnav gps-diag permissions " + diagnosticState(NavSession.current()) + " fine=" + fine + " coarse=" + coarse);
        if (session != null) session.setPrecise(fine);
        if (!fine && !coarse) { DiagLog.log("iosnav service no location permission"); session.serviceFailed("Location permission is off"); return; }
        lm = getSystemService(LocationManager.class);
        // Fused (GPS + Wi-Fi + cell, best-for-navigation) on Android 12+: GPS alone delivered no fix at all in 5-43 s on the
        // phone (imelog 2026-12-06, five Real Nav trips: "service gps on provider=gps last=true", zero callbacks) and the
        // trip sat on Locating. iOS uses CoreLocation's blended best-for-navigation source the same way. Older Android: GPS.
        boolean fused = fine && Build.VERSION.SDK_INT >= 31 && lm.hasProvider(LocationManager.FUSED_PROVIDER);
        String provider = fused ? LocationManager.FUSED_PROVIDER : fine ? LocationManager.GPS_PROVIDER : LocationManager.NETWORK_PROVIDER;
        try {
            boolean providerEnabled = lm.isProviderEnabled(provider);
            DiagLog.log("iosnav gps-diag register-enter " + diagnosticState(NavSession.current()) + " provider=" + provider + " enabled=" + providerEnabled);
            if (!providerEnabled) {
                DiagLog.log("iosnav service provider " + provider + " is OFF (Location Services off?)");
                session.serviceFailed("Location Services Is Off");
            }
            if (fused) lm.requestLocationUpdates(provider, new android.location.LocationRequest.Builder(1000L)
                    .setQuality(android.location.LocationRequest.QUALITY_HIGH_ACCURACY).setMinUpdateDistanceMeters(0f).build(),
                    getMainExecutor(), gps);
            else lm.requestLocationUpdates(provider, 1000L, 0f, gps, Looper.getMainLooper());
            DiagLog.log("iosnav gps-diag register-return " + diagnosticState(NavSession.current()) + " provider=" + provider);
            Location last = lm.getLastKnownLocation(provider);
            if (fused) {   // the fused cache can lag a fresher GPS-only fix: take the newer of the two
                Location g = lm.getLastKnownLocation(LocationManager.GPS_PROVIDER);
                if (g != null && (last == null || g.getElapsedRealtimeNanos() > last.getElapsedRealtimeNanos())) last = g;
            }
            // a recent last fix (< 30 s) starts the route request at once instead of waiting for the first new fix
            long wallAgeMs = last != null ? System.currentTimeMillis() - last.getTime() : -1;
            boolean forwardCached = last != null && wallAgeMs < 30_000;
            long elapsedAgeMs = last != null ? (android.os.SystemClock.elapsedRealtimeNanos() - last.getElapsedRealtimeNanos()) / 1_000_000L : -1;
            DiagLog.log("iosnav gps-diag cache " + diagnosticState(NavSession.current()) + " present=" + (last != null)
                    + " wallAgeMs=" + wallAgeMs + " elapsedAgeMs=" + elapsedAgeMs
                    + " decision=" + (forwardCached ? "forward" : last == null ? "absent" : "wall-age-withheld"));
            if (forwardCached) onGps(last, "cache");
            DiagLog.log("iosnav service gps on provider=" + provider + " last=" + (last != null));
        } catch (SecurityException e) {
            DiagLog.log("iosnav gps-diag registration-or-cache-error " + diagnosticState(NavSession.current()) + " type=" + e.getClass().getSimpleName());
            DiagLog.log("iosnav service gps refused " + e.getMessage());
        }
    }

    // Purpose: observe receipt before a null/current-session gate can discard a real callback.
    // Invocation: LocationListener or cached-fix forwarding. Contract: keep delivery to current() unchanged;
    // sample four callbacks and every target change, with total counts retained for service teardown.
    // Verification: Java parsing/source review; OS-to-app delivery remains UNVERIFIED.
    private void onGps(Location l, String source) {
        NavSession s = NavSession.current();
        boolean callback = source.equals("callback");
        long sequence = callback ? ++diagnosticCallbacks : ++diagnosticCacheForwards;
        long currentId = s == null ? 0 : s.diagnosticId;
        if (!callback || sequence <= DIAGNOSTIC_CALLBACK_SAMPLES || currentId != diagnosticLastCurrentId)
            DiagLog.log("iosnav gps-diag delivery " + diagnosticState(s) + " source=" + source + " seq=" + sequence
                    + " decision=" + (s == null ? "drop-no-current" : "forward") + " capturedMatchesCurrent=" + (session == s));
        diagnosticLastCurrentId = currentId;
        if (s != null) s.onLocation(l);
    }

    // Purpose: compact service/trip identity for existing diagnostics. Invocation: lifecycle and delivery records.
    // Contract: scalar process-local IDs only; no Location access or change to the session chosen for delivery.
    // Verification: Java parsing/source review; emitted phone correlation remains UNVERIFIED.
    private String diagnosticState(NavSession active) {
        return "service=" + diagnosticId + " captured=" + (session == null ? 0 : session.diagnosticId)
                + " current=" + (active == null ? 0 : active.diagnosticId);
    }

    @Override public void onSession(NavSession s) {
        if (s.isEnded()) { stopSelf(); return; }
        String[] t = IosNavView.notificationText(s, this);
        String key = t[0] + "\n" + t[1];
        long now = System.currentTimeMillis();
        if (key.equals(lastText) || now - lastPost < 1000) return;   // at most one update a second
        lastText = key; lastPost = now;
        getSystemService(NotificationManager.class).notify(NOTIFICATION_ID, build(t[0], t[1]));
    }

    private Notification build(String title, String text) {
        Intent open = new Intent(this, MapActivity.class).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP | Intent.FLAG_ACTIVITY_CLEAR_TOP);
        PendingIntent pi = PendingIntent.getActivity(this, 0, open, PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
        Notification.Builder b = Build.VERSION.SDK_INT >= 26 ? new Notification.Builder(this, CHANNEL) : new Notification.Builder(this);
        b.setSmallIcon(android.R.drawable.ic_menu_directions)
                .setContentTitle(title).setContentText(text)
                .setOngoing(true).setOnlyAlertOnce(true).setShowWhen(false)
                .setCategory(Notification.CATEGORY_NAVIGATION)
                .setVisibility(Notification.VISIBILITY_PUBLIC)   // lock screen shows the next turn
                .setContentIntent(pi);
        if (Build.VERSION.SDK_INT >= 31) b.setForegroundServiceBehavior(Notification.FOREGROUND_SERVICE_IMMEDIATE);
        return b.build();
    }

    // Purpose: retain delivery totals after sampled callbacks. Invocation: existing service destruction.
    // Contract: existing listener cleanup order is preserved; counters do not decide navigation state.
    // Verification: Java parsing/source review; real service teardown remains UNVERIFIED.
    @Override public void onDestroy() {
        DiagLog.log("iosnav gps-diag service-destroy " + diagnosticState(NavSession.current())
                + " callbacks=" + diagnosticCallbacks + " cacheForwards=" + diagnosticCacheForwards);
        running = false;
        if (lm != null) lm.removeUpdates(gps);
        DiagLog.log("iosnav gps-diag listener-cleanup " + diagnosticState(NavSession.current()) + " managerPresent=" + (lm != null));
        if (session != null) session.removeListener(this);
        DiagLog.log("iosnav service destroyed");
        super.onDestroy();
    }

    @Override public IBinder onBind(Intent intent) { return null; }
}
