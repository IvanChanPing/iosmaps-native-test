package com.iosmaps.renderer.demo;

import android.content.Context;

/** GlPerfHint (Claude 2026-12-08, user: "read what the Google SDK version [iosmaps-rea] did to optimize the CPU and GPU;
 * can we do that"). Port of iosmaps-rea PerfHint.kt (ADPF, Android Performance Hint API) for this app's GL thread.
 * WHY: the map is drawn on GLSurfaceView's own GLThread. HWUI's frame-hint session (when an OEM enables it with
 * debug.hwui.use_hint_manager) covers only the UI thread + RenderThread (+CommonPool), never this thread, so the
 * scheduler gets no frame-deadline signal for the thread that does the map work.
 * HOW: one PerformanceHintManager session for the GL thread, target = one display refresh interval; every drawn frame
 * reports the time spent in onDrawFrame. The system boosts clocks/cores only while frames run long and lowers them when
 * they are short (source.android.com Performance Hint API). No frames drawn = no reports = no boost.
 * FALLBACKS (logged once each, map keeps the normal scheduler): API < 31; no PerformanceHintManager or
 * preferredUpdateRateNanos < 0 (device has no ADPF); createHintSession null/throws; any report exception -> off.
 * The GL thread can change on surface re-creation: a new tid closes and re-creates the session.
 * Live hook TESTAPP_ADPF (1 on, 0 off). Log: "adpf ..." (DiagLog auto-upload). Phone effect UNVERIFIED. */
final class GlPerfHint {
    private final Context context;
    private Object session;   // PerformanceHintManager.Session (API 31+), kept as Object for minSdk 26
    private int sessionTid = -1;
    private boolean off;
    private long reports, reportedNs, windowStart;

    GlPerfHint(Context context) { this.context = context.getApplicationContext(); }

    /** GL thread, once per drawn frame. */
    void report(long workNanos) {
        if (off || workNanos <= 0) return;
        if (com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_ADPF", 1d) < 0.5) { close(); return; }
        if (android.os.Build.VERSION.SDK_INT < 31) { stop("adpf off: api " + android.os.Build.VERSION.SDK_INT + " < 31"); return; }
        try { report31(workNanos); }
        catch (Exception e) { stop("adpf off: " + e.getClass().getSimpleName() + " " + e.getMessage()); }
    }

    @android.annotation.TargetApi(31)
    private void report31(long workNanos) {
        int tid = android.os.Process.myTid();
        if (session != null && tid != sessionTid) close();
        if (session == null) {
            android.os.PerformanceHintManager pm = context.getSystemService(android.os.PerformanceHintManager.class);
            if (pm == null || pm.getPreferredUpdateRateNanos() < 0) { stop("adpf off: device has no performance hint support"); return; }
            float hz = 60f;
            android.hardware.display.DisplayManager dm = context.getSystemService(android.hardware.display.DisplayManager.class);
            android.view.Display display = dm == null ? null : dm.getDisplay(android.view.Display.DEFAULT_DISPLAY);
            if (display != null && display.getRefreshRate() > 1f) hz = display.getRefreshRate();
            long target = (long) (1_000_000_000L / hz);
            android.os.PerformanceHintManager.Session s = pm.createHintSession(new int[] {tid}, target);
            if (s == null) { stop("adpf off: createHintSession refused"); return; }
            session = s; sessionTid = tid; windowStart = System.nanoTime();
            DiagLog.log("adpf on glTid=" + tid + " target=" + target / 1000 + "us hz=" + hz + " rate=" + pm.getPreferredUpdateRateNanos() / 1000
                    + "us soc=" + android.os.Build.SOC_MANUFACTURER + "/" + android.os.Build.SOC_MODEL);
        }
        ((android.os.PerformanceHintManager.Session) session).reportActualWorkDuration(workNanos);
        reports++; reportedNs += workNanos;
        long now = System.nanoTime();
        if (now - windowStart >= 10_000_000_000L) {   // one summary per 10 s while frames are drawn
            DiagLog.log("adpf reports=" + reports + " avgWorkUs=" + (reportedNs / Math.max(1, reports)) / 1000);
            reports = 0; reportedNs = 0; windowStart = now;
        }
    }

    private void stop(String why) { off = true; DiagLog.log(why); close(); }

    void close() {
        Object s = session; session = null; sessionTid = -1;
        if (s != null && android.os.Build.VERSION.SDK_INT >= 31) {
            try { ((android.os.PerformanceHintManager.Session) s).close(); } catch (Exception ignored) { }
        }
    }
}
