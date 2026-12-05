package com.iosmaps.renderer.demo;

import android.content.Context;
import android.content.SharedPreferences;

import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Set;

/**
 * NavPrompter — speaks iOS's own turn lines for a LIVE trip. Owned by NavSession (which NavService keeps alive), so the
 * voice keeps talking when the screen is off, another app is open, or the map activity was destroyed (the demo route
 * keeps using IosNavView's own voice).
 *
 * Which line: of the current step's spoken lines, the one whose window [end, start] (metres before the maneuver, from
 * iOS's guidance events) holds the car's distance to the maneuver; several -> the most recent (smallest start).
 * Delivery: a line counts as spoken only once playback really started; when audio focus is refused (a call) it stays
 * eligible while its window lasts. On a new route or a new step, prompts still waiting for the voice are dropped so an
 * old turn is never read out after it was passed. Settings read from IosNavView's keys: Voice level (only "All Voice
 * Guidance" speaks turn lines), Spoken Voice, Voice Volume, Directions Wake Device.
 * Logging: DiagLog "iosnav prompt ...". Status: compile-only; phone UNVERIFIED.
 */
final class NavPrompter {
    private final Context app;
    private final SharedPreferences prefs;
    private final NavVoice voice;
    private final Set<String> spoken = new HashSet<>();
    private int routeVersion = -1, step = -1;
    private boolean stopped;

    NavPrompter(Context ctx) {
        app = ctx.getApplicationContext();
        prefs = app.getSharedPreferences("ios-nav-settings", Context.MODE_PRIVATE);
        voice = new NavVoice(app, IosNavView.NAV_SPEECH);
    }

    /** Called on every session update (main thread). */
    void onSession(NavSession s) {
        if (stopped) return;
        if (s.phase == NavSession.Phase.ARRIVED || s.phase == NavSession.Phase.FAILED || s.isEnded()) {
            if (step != -2) { voice.clearPending(); step = -2; DiagLog.log("iosnav prompt idle phase=" + s.phase); }
            return;
        }
        if (s.route == null || s.status == null || s.phase != NavSession.Phase.GUIDING) return;
        boolean metric = IosNavView.isMetric(prefs);
        if (s.routeVersion != routeVersion) {
            routeVersion = s.routeVersion; spoken.clear(); voice.clearPending(); step = -1;
            List<String> lines = new ArrayList<>();
            for (NavRoute.Step rs : s.route.steps) for (NavRoute.Line ln : rs.spoken) lines.add(IosNavView.lineTextFor(ln, metric));
            voice.prefetch(spokenVoice(), lines);
        }
        int st = s.status.step;
        if (st != step) { if (step >= 0) voice.clearPending(); step = st; }
        if (st < 0 || st >= s.route.steps.size()) return;
        NavRoute.Step rs = s.route.steps.get(st);
        double left = s.status.toManeuver;
        int pick = -1;
        for (int i = 0; i < rs.spoken.size(); i++) {
            NavRoute.Line ln = rs.spoken.get(i);
            if (left > ln.start || left < ln.end || spoken.contains(key(st, i))) continue;
            if (pick < 0 || ln.start < rs.spoken.get(pick).start) pick = i;
        }
        if (pick < 0) return;
        if (prefs.getInt(IosNavView.KEY_VOICE_LEVEL, 0) != 0) return;   // alerts only / muted: no turn lines
        NavRoute.Line ln = rs.spoken.get(pick);
        final List<String> claimed = new ArrayList<>();
        for (int i = 0; i < rs.spoken.size(); i++) if (rs.spoken.get(i).start >= ln.start && spoken.add(key(st, i))) claimed.add(key(st, i));
        String text = IosNavView.lineTextFor(ln, metric);
        int volChoice = Math.max(0, Math.min(2, prefs.getInt(IosNavView.KEY_VOICE_VOLUME, 1)));
        float vol = Math.min(1f, IosNavView.VOICE_VOLUMES[volChoice]);
        wake();
        DiagLog.log("iosnav prompt step=" + st + " type=" + ln.type + " window=" + ln.end + ".." + ln.start + " at=" + Math.round(left) + " \"" + text + "\"");
        voice.speak(spokenVoice(), text, vol, null, ok -> {
            if (!ok) { spoken.removeAll(claimed); DiagLog.log("iosnav prompt not delivered (focus refused) -> retry while its window lasts"); }
        });
    }

    void release() { stopped = true; voice.release(); }

    private static String key(int step, int i) { return step + ":" + i; }

    private String spokenVoice() {
        String v = prefs.getString(IosNavView.KEY_SPOKEN_VOICE, NavVoice.CHOICES[0]);
        for (String c : NavVoice.CHOICES) if (c.equals(v)) return v;
        return NavVoice.CHOICES[0];
    }

    /** "Directions Wake Device": light a sleeping screen for 10 s for the prompt (same rule as IosNavView). */
    @SuppressWarnings("deprecation")
    private void wake() {
        if (!prefs.getBoolean(IosNavView.KEY_WAKE_DEVICE, true)) return;
        android.os.PowerManager pm = (android.os.PowerManager) app.getSystemService(Context.POWER_SERVICE);
        if (pm == null || pm.isInteractive()) return;
        pm.newWakeLock(android.os.PowerManager.SCREEN_BRIGHT_WAKE_LOCK | android.os.PowerManager.ACQUIRE_CAUSES_WAKEUP,
                "iosmaps:navprompt").acquire(10_000);
    }
}
