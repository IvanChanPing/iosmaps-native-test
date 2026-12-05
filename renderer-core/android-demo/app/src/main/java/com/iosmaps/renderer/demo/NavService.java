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
    private LocationManager lm;
    // All four callbacks overridden: below Android 11 the provider callbacks are abstract (review B01).
    private final LocationListener gps = new LocationListener() {
        @Override public void onLocationChanged(Location l) { onGps(l); }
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

    @Override public int onStartCommand(Intent intent, int flags, int startId) {
        Notification n = build("Directions", "Locating");
        try {
            if (Build.VERSION.SDK_INT >= 29) startForeground(NOTIFICATION_ID, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_LOCATION);
            else startForeground(NOTIFICATION_ID, n);
        } catch (RuntimeException e) {   // e.g. location permission missing -> Android refuses a location foreground service
            DiagLog.log("iosnav service startForeground failed " + e.getClass().getSimpleName() + ": " + e.getMessage());
            NavSession s = NavSession.current();
            if (s != null) s.serviceFailed("Navigation could not start in the background (" + e.getClass().getSimpleName() + ").");
            stopSelf();
            return START_NOT_STICKY;
        }
        session = NavSession.current();
        if (session == null || session.isEnded()) {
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

    private void startGps() {
        boolean fine = checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) == PackageManager.PERMISSION_GRANTED;
        boolean coarse = checkSelfPermission(Manifest.permission.ACCESS_COARSE_LOCATION) == PackageManager.PERMISSION_GRANTED;
        if (session != null) session.setPrecise(fine);
        if (!fine && !coarse) { DiagLog.log("iosnav service no location permission"); session.serviceFailed("Location permission is off"); return; }
        lm = getSystemService(LocationManager.class);
        String provider = fine ? LocationManager.GPS_PROVIDER : LocationManager.NETWORK_PROVIDER;
        try {
            if (!lm.isProviderEnabled(provider)) {
                DiagLog.log("iosnav service provider " + provider + " is OFF (Location Services off?)");
                session.serviceFailed("Location Services Is Off");
            }
            lm.requestLocationUpdates(provider, 1000L, 0f, gps, Looper.getMainLooper());
            Location last = lm.getLastKnownLocation(provider);
            // a recent last fix (< 30 s) starts the route request at once instead of waiting for the first new fix
            if (last != null && System.currentTimeMillis() - last.getTime() < 30_000) onGps(last);
            DiagLog.log("iosnav service gps on provider=" + provider + " last=" + (last != null));
        } catch (SecurityException e) {
            DiagLog.log("iosnav service gps refused " + e.getMessage());
        }
    }

    private void onGps(Location l) {
        NavSession s = NavSession.current();
        if (s != null) s.onLocation(l);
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

    @Override public void onDestroy() {
        running = false;
        if (lm != null) lm.removeUpdates(gps);
        if (session != null) session.removeListener(this);
        DiagLog.log("iosnav service destroyed");
        super.onDestroy();
    }

    @Override public IBinder onBind(Intent intent) { return null; }
}
