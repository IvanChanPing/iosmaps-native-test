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
    // User's shortlist (2026-12-05): Achernar (default) / Kore / Aoede / Leda, then the phone's Google voice (best
    // installed, offline preferred) and the best Google voice that streams online.
    static final String[] CHOICES = {"Achernar", "Kore", "Aoede", "Leda", "Google", "Google (best online)"};
    static final String GOOGLE = "Google", GOOGLE_ONLINE = "Google (best online)";

    interface Done { void run(); }
    /** Reports whether a prompt actually started playing (false = audio focus refused, e.g. during a call). */
    interface Started { void started(boolean ok); }

    private final Context ctx;
    private final AudioAttributes attrs;
    // One request at a time, in route order: the Gemini key is on the free tier (3 lines/minute per model, verified
    // 2026-12-04), so the box relay queues calls; asking in order makes the first turns ready first.
    private final ExecutorService pool = Executors.newSingleThreadExecutor();
    // A line that is about to be spoken but is not downloaded yet jumps the prefetch queue on its own thread
    // (user 2026-12-06: "wait a set reasonable time, then default").
    private final ExecutorService urgent = Executors.newSingleThreadExecutor();
    private boolean waiting;   // a prompt is waiting (at most NAV_VOICE_WAIT_MS) for its Gemini audio
    private final Set<String> inFlight = ConcurrentHashMap.newKeySet();
    private final File dir;
    private TextToSpeech tts; private boolean ttsReady;
    private volatile Voice bestOffline, bestOnline;   // "Google" / "Google (best online)"; null = engine default
    private MediaPlayer player;
    private Done onDone;
    // Reliable delivery (2026-12-05, gap list "Reliable prompt delivery"): a prompt that arrives while another is playing,
    // or before the phone voice has started, waits here (oldest first, at most 4) instead of cutting the current one off
    // or being dropped. Callbacks from the speech engine come back on the main thread.
    private final java.util.ArrayDeque<Object[]> pending = new java.util.ArrayDeque<>();
    private final android.os.Handler main = new android.os.Handler(android.os.Looper.getMainLooper());
    private boolean ttsSpeaking;
    // Audio focus per prompt (Codex review B08/B26): taken when a prompt really starts playing, given back when it ends or
    // is stopped; a call / another app taking focus stops the prompt. utteranceId is unique per prompt so a late callback
    // from an earlier prompt cannot finish a newer one (B27).
    private android.media.AudioFocusRequest focus;
    private String utteranceId = "";
    private int utteranceSeq;
    private Started onStarted;
    private volatile boolean ttsFailed;   // engine init failed: never wait for it

    NavVoice(Context ctx, AudioAttributes attrs) {
        this.ctx = ctx.getApplicationContext();
        this.attrs = attrs;
        dir = new File(this.ctx.getCacheDir(), "navtts");
        //noinspection ResultOfMethodCallIgnored
        dir.mkdirs();
        tts = new TextToSpeech(this.ctx, status -> {
            // Released before the engine finished starting (activity relaunched; emulator run 48215793320 crashed here
            // with an NPE on tts.setLanguage). AOSP documents onInit may arrive when the field is not set. Main thread only.
            if (tts == null) { DiagLog.log("iosnav voice init after release ignored status=" + status); return; }
            ttsReady = status == TextToSpeech.SUCCESS;
            if (ttsReady) {
                tts.setLanguage(Locale.US);
                tts.setAudioAttributes(attrs);
                Set<Voice> all = tts.getVoices();
                Voice best = bestGoogleVoice(all);
                bestOffline = best;
                bestOnline = bestOnlineVoice(all);
                if (best != null) tts.setVoice(best);
                DiagLog.log("iosnav voice google online pick=" + (bestOnline == null ? "none (falls back to offline pick)"
                        : bestOnline.getName() + " quality=" + bestOnline.getQuality() + " latency=" + bestOnline.getLatency()));
                logVoiceInventory(tts.getDefaultEngine(), all);
                tts.setOnUtteranceProgressListener(new android.speech.tts.UtteranceProgressListener() {
                    @Override public void onStart(String id) { }
                    @Override public void onDone(String id) { main.post(() -> { if (id.equals(utteranceId)) finished(); }); }
                    @Override public void onError(String id) { main.post(() -> { if (id.equals(utteranceId)) finished(); }); DiagLog.log("iosnav voice google error id=" + id); }
                    @Override public void onStop(String id, boolean interrupted) { main.post(() -> { if (id.equals(utteranceId)) finished(); }); }
                });
                main.post(this::playNext);   // prompts that came before the engine was ready
                DiagLog.log("iosnav voice google ready voice=" + (best == null ? "default" : best.getName()
                        + " quality=" + best.getQuality() + " network=" + best.isNetworkConnectionRequired()));
            } else { ttsFailed = true; DiagLog.log("iosnav voice google init failed status=" + status); main.post(this::playNext); }
        });
        DiagLog.log("iosnav voice relayToken=" + (hasRelay() ? "present" : "absent (Google voice only)"));
        probeOnPhoneGeminiVoice();
    }

    /**
     * "Google (best online)": US English voices that need the network (Google streams them), highest quality first,
     * lowest latency among equal quality. Null when the engine lists none.
     */
    private static Voice bestOnlineVoice(Set<Voice> voices) {
        if (voices == null) return null;
        Voice best = null;
        for (Voice v : voices) {
            Locale l = v.getLocale();
            if (!"en".equals(l.getLanguage()) || !"US".equals(l.getCountry()) || !v.isNetworkConnectionRequired()) continue;
            if (best == null || v.getQuality() > best.getQuality()
                    || (v.getQuality() == best.getQuality() && v.getLatency() < best.getLatency())) best = v;
        }
        return best;
    }

    /**
     * Test-build inventory (user request 2026-12-05): one DiagLog line per voice the phone's TTS engine offers, with its
     * quality (Voice.QUALITY_* 100..500), latency (Voice.LATENCY_* 100..500), whether it needs internet and whether it is
     * installed. Uploaded through DiagLog (diagnostics builds) so the list is read on the box, never relayed by the user.
     */
    private static void logVoiceInventory(String engine, Set<Voice> voices) {
        if (voices == null) { DiagLog.log("iosnav voice-inv engine=" + engine + " voices=null"); return; }
        java.util.List<Voice> sorted = new java.util.ArrayList<>(voices);
        sorted.sort((a, b) -> a.getName().compareTo(b.getName()));
        DiagLog.log("iosnav voice-inv engine=" + engine + " total=" + sorted.size());
        for (Voice v : sorted) {
            java.util.Set<String> f = v.getFeatures();
            DiagLog.log("iosnav voice-inv " + v.getName() + " locale=" + v.getLocale().toLanguageTag() + " quality=" + v.getQuality()
                    + " latency=" + v.getLatency() + " network=" + v.isNetworkConnectionRequired()
                    + " installed=" + (f == null || !f.contains(TextToSpeech.Engine.KEY_FEATURE_NOT_INSTALLED)));
        }
        DiagLog.log("iosnav voice-inv end");
    }

    /**
     * Asks the phone whether the on-phone Gemini voice (ML Kit GenAI Text-to-Speech, com.google.mlkit:genai-text-to-speech
     * 1.0.0-alpha1, served by the Speech Recognition & Synthesis app) is available, per voice: AVAILABLE / DOWNLOADABLE /
     * DOWNLOADING / UNAVAILABLE (FeatureStatus 3/1/2/0). Logs only — nothing is downloaded or spoken.
     * getSupportedVoices and checkStatus are Kotlin suspend functions (javap: last parameter kotlin.coroutines.Continuation),
     * so Java calls them through {@link #await}. Runs on its own thread; every failure is logged, not swallowed.
     */
    private static void probeOnPhoneGeminiVoice() {
        new Thread(() -> {
            com.google.mlkit.genai.texttospeech.SpeechSynthesizer client = null;
            try {
                client = com.google.mlkit.genai.texttospeech.SpeechSynthesis.getClient(
                        com.google.mlkit.genai.texttospeech.SpeechSynthesizerOptions.builder(Locale.US).build());
                final com.google.mlkit.genai.texttospeech.SpeechSynthesizer c = client;
                Object vs = await(k -> c.getSupportedVoices(Locale.US, k));
                if (!(vs instanceof java.util.List)) { DiagLog.log("iosnav gemini-tts voices failed: " + vs); return; }
                java.util.List<?> list = (java.util.List<?>) vs;
                DiagLog.log("iosnav gemini-tts voices=" + list.size());
                for (Object o : list) {
                    com.google.mlkit.genai.texttospeech.VoiceInfo v = (com.google.mlkit.genai.texttospeech.VoiceInfo) o;
                    Object st = await(k -> c.checkStatus(v, k));
                    String s = st instanceof Integer ? statusName((Integer) st) : "failed: " + st;
                    DiagLog.log("iosnav gemini-tts " + v.getName() + " " + v.getGender() + " " + v.getLocale().toLanguageTag() + " status=" + s);
                }
            } catch (Throwable t) {
                DiagLog.log("iosnav gemini-tts probe error " + t.getClass().getName() + ": " + t.getMessage());
            } finally {
                if (client != null) try { client.close(); } catch (Throwable ignored) { }
            }
        }, "gemini-tts-probe").start();
    }

    private static String statusName(int s) {
        switch (s) {
            case 3: return "AVAILABLE";
            case 1: return "DOWNLOADABLE";
            case 2: return "DOWNLOADING";
            case 0: return "UNAVAILABLE";
            default: return "UNKNOWN(" + s + ")";
        }
    }

    interface SuspendCall { Object call(kotlin.coroutines.Continuation<Object> k); }

    /**
     * Calls a Kotlin suspend function from Java: returns its value when it completes at once, otherwise waits (max 30 s)
     * for resumeWith. A failure arrives as kotlin.Result.Failure, whose toString() names the exception; callers log it.
     */
    private static Object await(SuspendCall f) throws Exception {
        java.util.concurrent.CompletableFuture<Object> done = new java.util.concurrent.CompletableFuture<>();
        Object r = f.call(new kotlin.coroutines.Continuation<Object>() {
            @Override public kotlin.coroutines.CoroutineContext getContext() { return kotlin.coroutines.EmptyCoroutineContext.INSTANCE; }
            @Override public void resumeWith(Object result) { done.complete(result); }
        });
        if (r != kotlin.coroutines.intrinsics.IntrinsicsKt.getCOROUTINE_SUSPENDED()) return r;
        return done.get(30, java.util.concurrent.TimeUnit.SECONDS);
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
        for (String line : lines) fetch(voice, line, pool);
        DiagLog.log("iosnav voice prefetch voice=" + voice + " lines=" + lines.size());
    }

    /** Speaks one line; calls done when playback ends (either engine). Volume 0..1. */
    void speak(String voice, String text, float volume, Done done) { speak(voice, text, volume, done, null); }

    /** Same, and reports whether it really started (focus granted, engine accepted it). */
    void speak(String voice, String text, float volume, Done done, Started started) { speak(voice, text, volume, done, started, false); }

    private void speak(String voice, String text, float volume, Done done, Started started, boolean waited) {
        if (busy() || (!ttsReady && !ttsFailed && tts != null && !(isGemini(voice) && hasRelay() && file(voice, text).exists()))) {
            if (pending.size() >= 4) {
                Object[] dropped = pending.pollFirst();
                DiagLog.log("iosnav voice queue full, dropped \"" + dropped[1] + "\"");
                if (dropped[4] != null) ((Started) dropped[4]).started(false);
            }
            pending.addLast(new Object[]{voice, text, volume, done, started});
            DiagLog.log("iosnav voice queued (" + (busy() ? "speaking" : "engine starting") + ") n=" + pending.size() + " \"" + text + "\"");
            return;
        }
        // Gemini audio not downloaded yet: fetch it now (ahead of the prefetch queue) and wait a set time (live hook
        // NAV_VOICE_WAIT_MS, default 4 s; 0 = never wait). Ready in time -> Gemini voice; otherwise the Google voice.
        if (!waited && isGemini(voice) && hasRelay() && !file(voice, text).exists()) {
            final long waitMs = (long) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("NAV_VOICE_WAIT_MS", 4000);
            if (waitMs > 0) {
                fetch(voice, text, urgent);
                waiting = true;
                final long t0 = android.os.SystemClock.uptimeMillis();
                DiagLog.log("iosnav voice waiting for gemini max=" + waitMs + "ms \"" + text + "\"");
                main.postDelayed(new Runnable() {
                    @Override public void run() {
                        if (!waiting) return;   // stopped meanwhile
                        long waited = android.os.SystemClock.uptimeMillis() - t0;
                        boolean ready = file(voice, text).exists();
                        if (!ready && waited < waitMs) { main.postDelayed(this, 150); return; }
                        waiting = false;
                        DiagLog.log("iosnav voice wait " + (ready ? "ready" : "timed out -> google") + " ms=" + waited + " \"" + text + "\"");
                        speak(voice, text, volume, done, started, true);
                    }
                }, 150);
                return;
            }
        }
        if (!takeFocus()) {
            DiagLog.log("iosnav voice skipped: audio focus refused (call in progress?) \"" + text + "\"");
            if (started != null) started.started(false);
            if (done != null) done.run();
            playNext();
            return;
        }
        onDone = done; onStarted = started;
        File f = file(voice, text);
        if (isGemini(voice) && hasRelay() && f.exists()) {
            MediaPlayer mp = new MediaPlayer();
            try {
                mp.setAudioAttributes(attrs);
                mp.setDataSource(f.getAbsolutePath());
                mp.setVolume(volume, volume);
                mp.setOnCompletionListener(p -> { if (p == player) finished(); });
                mp.setOnErrorListener((p, w, e) -> { DiagLog.log("iosnav voice gemini play error " + w + "/" + e); if (p == player) finished(); return true; });
                mp.setOnPreparedListener(p -> { if (p == player) { p.start(); reportStarted(true); } });
                player = mp;
                mp.prepareAsync();   // off the main thread (review B28)
                DiagLog.log("iosnav voice engine=gemini voice=" + voice + " \"" + text + "\"");
                return;
            } catch (Exception e) {
                if (player == mp) player = null;
                mp.release();
                DiagLog.log("iosnav voice gemini play failed " + e.getClass().getSimpleName() + " -> google");
            }
        } else if (isGemini(voice)) {
            DiagLog.log("iosnav voice gemini not ready (" + (hasRelay() ? "not fetched yet" : "no token") + ") -> google");
            if (hasRelay()) fetch(voice, text, pool);   // ready for the next time this line is spoken
        }
        if (!ttsReady) { DiagLog.log("iosnav voice google not ready, line skipped"); reportStarted(false); finished(); return; }
        android.os.Bundle p = new android.os.Bundle();
        p.putFloat(TextToSpeech.Engine.KEY_PARAM_VOLUME, volume);
        Voice want = GOOGLE_ONLINE.equals(voice) && bestOnline != null ? bestOnline : bestOffline;
        if (want != null && !want.equals(tts.getVoice())) tts.setVoice(want);
        ttsSpeaking = true;
        utteranceId = "iosnav-" + (++utteranceSeq);
        if (tts.speak(text, TextToSpeech.QUEUE_FLUSH, p, utteranceId) == TextToSpeech.ERROR) {   // review B07: never wait forever
            DiagLog.log("iosnav voice google refused the line");
            reportStarted(false); finished(); return;
        }
        reportStarted(true);
        DiagLog.log("iosnav voice engine=google voice=" + (want == null ? "default" : want.getName()) + " \"" + text + "\"");
    }

    void stop() {
        pending.clear();
        stopCurrent();
    }

    /** Drops prompts still waiting (a new route / step makes them stale); the one playing finishes. */
    void clearPending() {
        for (Object[] n : pending) if (n[4] != null) ((Started) n[4]).started(false);
        if (!pending.isEmpty()) DiagLog.log("iosnav voice dropped " + pending.size() + " stale queued prompt(s)");
        pending.clear();
    }

    private void stopCurrent() {
        ttsSpeaking = false; waiting = false; utteranceId = ""; onDone = null; onStarted = null;
        if (player != null) { MediaPlayer mp = player; player = null; try { mp.stop(); } catch (IllegalStateException ignored) { } mp.release(); }
        if (tts != null) tts.stop();
        releaseFocus();
    }

    private void reportStarted(boolean ok) { Started s = onStarted; onStarted = null; if (s != null) s.started(ok); }

    private boolean takeFocus() {
        android.media.AudioManager am = (android.media.AudioManager) ctx.getSystemService(Context.AUDIO_SERVICE);
        if (am == null) return true;
        releaseFocus();
        focus = new android.media.AudioFocusRequest.Builder(android.media.AudioManager.AUDIOFOCUS_GAIN_TRANSIENT_MAY_DUCK)
                .setAudioAttributes(attrs)
                .setOnAudioFocusChangeListener(change -> {
                    if (change == android.media.AudioManager.AUDIOFOCUS_LOSS || change == android.media.AudioManager.AUDIOFOCUS_LOSS_TRANSIENT) {
                        DiagLog.log("iosnav voice audio focus lost (" + change + ") -> prompt stopped");
                        stopCurrent(); playNext();
                    }
                }, main).build();
        if (am.requestAudioFocus(focus) == android.media.AudioManager.AUDIOFOCUS_REQUEST_FAILED) { focus = null; return false; }
        return true;
    }

    private void releaseFocus() {
        if (focus == null) return;
        android.media.AudioManager am = (android.media.AudioManager) ctx.getSystemService(Context.AUDIO_SERVICE);
        if (am != null) am.abandonAudioFocusRequest(focus);
        focus = null;
    }

    private boolean busy() { return player != null || ttsSpeaking || waiting; }

    private void playNext() {
        if (busy() || pending.isEmpty()) return;
        Object[] n = pending.pollFirst();
        speak((String) n[0], (String) n[1], (Float) n[2], (Done) n[3], (Started) n[4]);
    }

    void release() {
        stop();
        pool.shutdownNow();
        urgent.shutdownNow();
        if (tts != null) { tts.shutdown(); tts = null; }
    }

    private void finished() {
        if (player != null) { player.release(); player = null; }
        ttsSpeaking = false; utteranceId = "";
        reportStarted(false);   // ended before it was reported as started (prepare error)
        releaseFocus();
        Done d = onDone; onDone = null;
        if (d != null) d.run();
        playNext();
    }

    private static boolean isGemini(String voice) { return !GOOGLE.equals(voice) && !GOOGLE_ONLINE.equals(voice); }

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

    /** Downloads one line on the given queue. The urgent queue may repeat a line still waiting in the prefetch queue;
     *  each task re-checks the cache when it starts and writes its own temp file, so the duplicate is skipped or harmless. */
    private void fetch(String voice, String text, ExecutorService queue) {
        File f = file(voice, text);
        if (f.exists()) return;
        final String key = (queue == urgent ? "u:" : "p:") + f.getName();
        if (!inFlight.add(key)) return;
        queue.execute(() -> {
            if (f.exists()) { inFlight.remove(key); return; }
            long t0 = System.currentTimeMillis();
            int fb0 = BoxNet.fallbacks();
            try {
                org.json.JSONObject body = new org.json.JSONObject().put("text", text).put("voice", voice);
                // Through BoxNet (2026-12-06): a failed name lookup of the sslip.io relay falls back to its address.
                okhttp3.Request req = new okhttp3.Request.Builder().url(RELAY_URL)
                        .header("X-Nav-Token", BuildConfig.NAV_TTS_TOKEN)
                        .post(okhttp3.RequestBody.create(body.toString().getBytes(StandardCharsets.UTF_8),
                                okhttp3.MediaType.get("application/json"))).build();
                File tmp = new File(dir, f.getName() + "." + Thread.currentThread().getId() + ".tmp");
                try (okhttp3.Response r = BoxNet.client(null, 240_000).newCall(req).execute()) {   // relay may queue for minutes
                    int code = r.code();
                    if (code != 200) { DiagLog.log("iosnav voice fetch http=" + code + " voice=" + voice); return; }
                    try (InputStream in = r.body().byteStream(); OutputStream o = new FileOutputStream(tmp)) {
                        byte[] buf = new byte[16384]; int n;
                        while ((n = in.read(buf)) > 0) o.write(buf, 0, n);
                    }
                }
                if (BoxNet.fallbacks() != fb0) DiagLog.log("iosnav voice fetch used address fallback (name lookup failed)");
                if (!tmp.renameTo(f)) DiagLog.log("iosnav voice cache rename failed");
                DiagLog.log("iosnav voice fetched ms=" + (System.currentTimeMillis() - t0) + " bytes=" + f.length() + " \"" + text + "\"");
            } catch (Exception e) {
                DiagLog.log("iosnav voice fetch failed " + e.getClass().getSimpleName() + ": " + e.getMessage());
            } finally {
                inFlight.remove(key);
            }
        });
    }

}
