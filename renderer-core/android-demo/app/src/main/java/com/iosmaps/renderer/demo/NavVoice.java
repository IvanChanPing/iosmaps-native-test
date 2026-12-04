package com.iosmaps.renderer.demo;

import android.content.Context;
import android.media.AudioAttributes;
import android.media.MediaPlayer;
import android.speech.tts.TextToSpeech;
import android.speech.tts.Voice;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.Collection;
import java.util.Locale;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * NavVoice — the spoken turn-by-turn voice of the iOS nav screen (IosNavView).
 *
 * What it does: speaks each guidance line with a Gemini voice (setting "Spoken Voice", default "Kore"); falls back to
 * the best Google text-to-speech voice installed on the phone whenever the Gemini audio for a line is not ready
 * (no network, relay error, not fetched yet) or when the user picks "Google" in the setting.
 *
 * Why a relay: this app is built on public GitHub CI, so the Gemini API key must never be inside it. The box relay
 * (navtts-relay.service, POST https://204-168-163-118.sslip.io/navtts/v1/speak) holds the key; this class sends only
 * {"text","voice"} plus the X-Nav-Token that CI injects from the GitHub secret NAV_TTS_TOKEN
 * (BuildConfig.NAV_TTS_TOKEN). A build without the secret has an empty token and uses the Google voice only.
 *
 * Gemini needs ~4 s per line and the free-tier key allows 3 lines a minute, so {@link #prefetch} asks for every line of
 * the route, in order, when navigation starts (an 18-line route takes ~6 min to be fully ready); finished
 * WAVs (16-bit mono 24 kHz) are cached in cacheDir/navtts by sha256(voice|text) and played with MediaPlayer using the
 * navigation-guidance audio attributes the caller passes in.
 *
 * Logging: DiagLog lines "iosnav voice ..." (engine used per line, fetch result, chosen Google voice).
 * Status: compile-only; playback on a phone UNVERIFIED. Relay call itself verified from the box with curl.
 */
final class NavVoice {
    static final String RELAY_URL = "https://204-168-163-118.sslip.io/navtts/v1/speak";
    /** Voices offered in the "Spoken Voice" setting (samples: trackers/static/gemini-voices/<Voice>.mp3). */
    static final String[] CHOICES = {"Kore", "Zephyr", "Puck", "Charon", "Fenrir", "Leda", "Orus", "Aoede", "Callirrhoe",
            "Autonoe", "Enceladus", "Iapetus", "Umbriel", "Algieba", "Despina", "Erinome", "Algenib", "Rasalgethi", "Laomedeia",
            "Achernar", "Alnilam", "Schedar", "Gacrux", "Pulcherrima", "Achird", "Zubenelgenubi", "Vindemiatrix", "Sadachbia",
            "Sadaltager", "Sulafat", "Google"};   // all 30 Gemini prebuilt voices (Gemini TTS docs), then the phone's Google voice

    interface Done { void run(); }

    private final Context ctx;
    private final AudioAttributes attrs;
    // One request at a time, in route order: the Gemini key is on the free tier (3 lines/minute per model, verified
    // 2026-12-04), so the box relay queues calls; asking in order makes the first turns ready first.
    private final ExecutorService pool = Executors.newSingleThreadExecutor();
    private final Set<String> inFlight = ConcurrentHashMap.newKeySet();
    private final File dir;
    private TextToSpeech tts; private boolean ttsReady;
    private MediaPlayer player;
    private Done onDone;

    NavVoice(Context ctx, AudioAttributes attrs) {
        this.ctx = ctx.getApplicationContext();
        this.attrs = attrs;
        dir = new File(this.ctx.getCacheDir(), "navtts");
        //noinspection ResultOfMethodCallIgnored
        dir.mkdirs();
        tts = new TextToSpeech(this.ctx, status -> {
            ttsReady = status == TextToSpeech.SUCCESS;
            if (ttsReady) {
                tts.setLanguage(Locale.US);
                tts.setAudioAttributes(attrs);
                Voice best = bestGoogleVoice(tts.getVoices());
                if (best != null) tts.setVoice(best);
                tts.setOnUtteranceProgressListener(new android.speech.tts.UtteranceProgressListener() {
                    @Override public void onStart(String id) { }
                    @Override public void onDone(String id) { finished(); }
                    @Override public void onError(String id) { finished(); DiagLog.log("iosnav voice google error id=" + id); }
                });
                DiagLog.log("iosnav voice google ready voice=" + (best == null ? "default" : best.getName()
                        + " quality=" + best.getQuality() + " network=" + best.isNetworkConnectionRequired()));
            } else DiagLog.log("iosnav voice google init failed status=" + status);
        });
        DiagLog.log("iosnav voice relayToken=" + (hasRelay() ? "present" : "absent (Google voice only)"));
    }

    static boolean hasRelay() { return !BuildConfig.NAV_TTS_TOKEN.isEmpty(); }

    /**
     * "Best Google voice available": US English voices that are installed, highest quality first; among equal quality
     * prefer one that works offline. Returns null when the engine lists none (engine default is used).
     */
    private static Voice bestGoogleVoice(Set<Voice> voices) {
        if (voices == null) return null;
        Voice best = null;
        for (Voice v : voices) {
            Locale l = v.getLocale();
            if (!"en".equals(l.getLanguage()) || !"US".equals(l.getCountry())) continue;
            if (v.getFeatures() != null && v.getFeatures().contains(TextToSpeech.Engine.KEY_FEATURE_NOT_INSTALLED)) continue;
            if (best == null || v.getQuality() > best.getQuality()
                    || (v.getQuality() == best.getQuality() && best.isNetworkConnectionRequired() && !v.isNetworkConnectionRequired()))
                best = v;
        }
        return best;
    }

    /** Fetches every line in the background so it is ready before it is needed (no-op for "Google" or no token). */
    void prefetch(String voice, Collection<String> lines) {
        if (!isGemini(voice) || !hasRelay()) return;
        for (String line : lines) fetch(voice, line);
        DiagLog.log("iosnav voice prefetch voice=" + voice + " lines=" + lines.size());
    }

    /** Speaks one line; calls done when playback ends (either engine). Volume 0..1. */
    void speak(String voice, String text, float volume, Done done) {
        stop();
        onDone = done;
        File f = file(voice, text);
        if (isGemini(voice) && hasRelay() && f.exists()) {
            try {
                MediaPlayer mp = new MediaPlayer();
                mp.setAudioAttributes(attrs);
                mp.setDataSource(f.getAbsolutePath());
                mp.prepare();   // local file of ~200 KB: fast
                mp.setVolume(volume, volume);
                mp.setOnCompletionListener(p -> finished());
                mp.setOnErrorListener((p, w, e) -> { DiagLog.log("iosnav voice gemini play error " + w + "/" + e); finished(); return true; });
                mp.start();
                player = mp;
                DiagLog.log("iosnav voice engine=gemini voice=" + voice + " \"" + text + "\"");
                return;
            } catch (Exception e) {
                DiagLog.log("iosnav voice gemini play failed " + e.getClass().getSimpleName() + " -> google");
            }
        } else if (isGemini(voice)) {
            DiagLog.log("iosnav voice gemini not ready (" + (hasRelay() ? "not fetched yet" : "no token") + ") -> google");
            if (hasRelay()) fetch(voice, text);   // ready for the next time this line is spoken
        }
        if (!ttsReady) { DiagLog.log("iosnav voice google not ready, line skipped"); finished(); return; }
        android.os.Bundle p = new android.os.Bundle();
        p.putFloat(TextToSpeech.Engine.KEY_PARAM_VOLUME, volume);
        tts.speak(text, TextToSpeech.QUEUE_FLUSH, p, "iosnav");
        DiagLog.log("iosnav voice engine=google \"" + text + "\"");
    }

    void stop() {
        if (player != null) { try { player.stop(); } catch (IllegalStateException ignored) { } player.release(); player = null; }
        if (tts != null) tts.stop();
    }

    void release() {
        stop();
        pool.shutdownNow();
        if (tts != null) { tts.shutdown(); tts = null; }
    }

    private void finished() {
        if (player != null) { player.release(); player = null; }
        Done d = onDone; onDone = null;
        if (d != null) d.run();
    }

    private static boolean isGemini(String voice) { return !"Google".equals(voice); }

    private File file(String voice, String text) {
        try {
            byte[] h = MessageDigest.getInstance("SHA-256").digest((voice + "|" + text).getBytes(StandardCharsets.UTF_8));
            StringBuilder sb = new StringBuilder();
            for (byte b : h) sb.append(String.format(Locale.US, "%02x", b));
            return new File(dir, sb + ".wav");
        } catch (java.security.NoSuchAlgorithmException e) {
            throw new IllegalStateException(e);
        }
    }

    private void fetch(String voice, String text) {
        File f = file(voice, text);
        if (f.exists() || !inFlight.add(f.getName())) return;
        pool.execute(() -> {
            HttpURLConnection c = null;
            long t0 = System.currentTimeMillis();
            try {
                c = (HttpURLConnection) new URL(RELAY_URL).openConnection();
                c.setConnectTimeout(10_000); c.setReadTimeout(240_000);   // relay may queue for minutes
                c.setRequestMethod("POST"); c.setDoOutput(true);
                c.setRequestProperty("Content-Type", "application/json");
                c.setRequestProperty("X-Nav-Token", BuildConfig.NAV_TTS_TOKEN);
                org.json.JSONObject body = new org.json.JSONObject().put("text", text).put("voice", voice);
                try (OutputStream o = c.getOutputStream()) { o.write(body.toString().getBytes(StandardCharsets.UTF_8)); }
                int code = c.getResponseCode();
                if (code != 200) { DiagLog.log("iosnav voice fetch http=" + code + " voice=" + voice); return; }
                File tmp = new File(dir, f.getName() + ".tmp");
                try (InputStream in = c.getInputStream(); OutputStream o = new FileOutputStream(tmp)) {
                    byte[] buf = new byte[16384]; int n;
                    while ((n = in.read(buf)) > 0) o.write(buf, 0, n);
                }
                if (!tmp.renameTo(f)) DiagLog.log("iosnav voice cache rename failed");
                DiagLog.log("iosnav voice fetched ms=" + (System.currentTimeMillis() - t0) + " bytes=" + f.length() + " \"" + text + "\"");
            } catch (Exception e) {
                DiagLog.log("iosnav voice fetch failed " + e.getClass().getSimpleName() + ": " + e.getMessage());
            } finally {
                if (c != null) c.disconnect();
                inFlight.remove(f.getName());
            }
        });
    }

}
