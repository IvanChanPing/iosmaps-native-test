package com.iosmaps.renderer.demo;

import android.content.Context;
import android.content.pm.ApplicationInfo;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.os.Build;
import android.util.Log;
import java.nio.charset.StandardCharsets;
import java.util.ArrayDeque;

/**
 * DiagLog — DEBUG-ONLY performance trace for the tile loader and renderer (Claude 2026-12-01).
 * What it is: a bounded in-memory queue of "DBG/perf" lines, POSTed every 3 s to the box collector
 * via a private build-configured HTTPS endpoint so the developer reads the trace
 * without the user forwarding anything. Lines also go to logcat under tag DBG/perf.
 * Contract: log() never blocks the caller (main or GL thread); queue drops oldest past 3000 lines;
 * upload runs on its own daemon thread bound to a validated INTERNET network; failed batches are requeued.
 * Removal: this class and every DiagLog.log call are temporary (debugging-mode Phase 3 strips them).
 */
final class DiagLog {
    private static final String ENDPOINT = BuildConfig.DIAGNOSTIC_URL;
    private static volatile boolean enabled;
    private static final int MAX_QUEUE = 3000, MAX_LINE = 600;
    private static final int MAX_FRAME_LINE = 8192, MAX_QUEUE_CHARS = MAX_QUEUE * MAX_LINE;
    // 64KiB payload plus a bounded recovery line stays below the collector's verified 128KiB ceiling.
    private static final int MAX_BATCH_BYTES = 64 * 1024;
    private static final ArrayDeque<String> queue = new ArrayDeque<>();
    private static int queueChars;   // guarded by queue; extended summaries must not enlarge the old aggregate RAM bound
    private static long queueDropped; // cumulative, including failed-batch requeue overflow
    private static final GpuUploadTrace uploadTrace = new GpuUploadTrace();
    private static volatile ConnectivityManager connectivity;
    private static Thread uploader;
    private static volatile Context appContext;
    private static String lastError; private static int failedBatches; private static boolean toastShown;
    private static int reportedFallbacks;   // BoxNet address fallbacks already written to the log
    private static final long START = System.nanoTime();

    private DiagLog() { }

    static synchronized void init(Context context) {
        if (uploader != null || enabled) return;
        enabled = (context.getApplicationInfo().flags & ApplicationInfo.FLAG_DEBUGGABLE) != 0;
        if (!enabled) return;
        if (ENDPOINT.isEmpty()) { log("session start diag=combined-v3 upload=unconfigured"); return; }
        connectivity = context.getSystemService(ConnectivityManager.class);
        appContext = context.getApplicationContext();
        uploader = new Thread(DiagLog::run, "diag-upload");
        uploader.setDaemon(true);
        uploader.start();
        log("session start diag=combined-v3 build=" + BuildConfig.DIAGNOSTIC_BUILD_ID + " model=" + Build.MODEL + " sdk=" + Build.VERSION.SDK_INT
                + " cpus=" + Runtime.getRuntime().availableProcessors()
                + " maxMemMB=" + (Runtime.getRuntime().maxMemory() >> 20));
    }

    /** Purpose: retain the appended Flyover heap fields on the existing HTTP path. Invocation: existing log callers.
     *  Contract: only the 2 s Flyover summary gets 8192 chars; all other lines keep 600, and total queued characters
     *  keep the old 3000*600 bound. Logcat may truncate independently; uploader sends the retained complete line.
     *  Verification: source/parse review only; no Android build or runtime was requested. */
    static void log(String line) {
        if (!enabled) return;
        String text = String.format(java.util.Locale.US, "%.3f %s", (System.nanoTime() - START) / 1e9, line);
        int limit = line.startsWith("flyover frame ") ? MAX_FRAME_LINE : MAX_LINE;
        if (text.length() > limit) text = text.substring(0, limit);
        Log.i("DBG/perf", text);
        if (ENDPOINT.isEmpty()) return;
        synchronized (queue) {
            while (queue.size() >= MAX_QUEUE || queueChars + text.length() > MAX_QUEUE_CHARS) {
                queueChars -= queue.removeFirst().length(); queueDropped++;
            }
            queue.addLast(text);
            queueChars += text.length();
        }
    }

    /** Purpose: bounded per-callback collection without GL-thread text formatting or I/O.
     * Invocation: NativeGpuRenderer's outer finally, including zero/failed callbacks.
     * Contract: debug-gated numeric ring; existing uploader serializes it before each batch.
     * Five backend counters are copied into v2 rows before the render owner resets them.
     * Verification: host ring/schema tests; actual collector arrival awaits diagnostic CI build.
     */
    static void frame(long session, long frame, long context, long revision, int requested, int mode,
                      long startUs, long intervalUs, long wallUs, long bytes, long foregroundUs, long treeSetupUs,
                      int outcome, long[] methodBytes, long[] methodNanos) {
        if (enabled && !ENDPOINT.isEmpty()) uploadTrace.record(session, frame, context, revision, requested, mode,
                startUs, intervalUs, wallUs, bytes, foregroundUs, treeSetupUs, outcome, methodBytes, methodNanos);
    }

    /** Purpose: deliver bounded diagnostic batches through the existing uploader without HTTP413 loops.
     * Invocation: diag-upload daemon every three seconds. Contract: dequeue at most 64KiB UTF-8;
     * remaining lines stay queued, failure requeues only this batch within the existing aggregate bound.
     * Verification: source/type analysis and collector limit read; phone delivery requires diagnostic build. */
    private static void run() {
        while (true) {
            try { Thread.sleep(3000); } catch (InterruptedException e) { return; }
            long lost;
            synchronized (queue) { lost = queueDropped; }
            for (String line : uploadTrace.drain(lost)) log(line);
            StringBuilder body = new StringBuilder();
            synchronized (queue) {
                int batchBytes = 0;
                while (!queue.isEmpty()) {
                    String line = queue.peekFirst();
                    int bytes = line.getBytes(StandardCharsets.UTF_8).length + 1;
                    if (batchBytes + bytes > MAX_BATCH_BYTES) break;
                    queue.removeFirst(); queueChars -= line.length();
                    body.append(line).append('\n');
                    batchBytes += bytes;
                }
            }
            if (body.length() == 0) continue;
            // No silent loss (Claude 2026-12-01: builds 16-19 delivered nothing and every error was swallowed + the batch
            // dropped). Try the validated network, then the default route; on failure keep the batch (bounded), record
            // the exact error, show it once on screen, and report it inside the first batch that gets through.
            String text = body.toString();
            if (failedBatches > 0 && lastError != null)
                text = "upload recovered after " + failedBatches + " failed batches; last error: " + lastError.substring(0, Math.min(384, lastError.length())) + "\n" + text;
            String error = post(text, validatedNetwork());
            if (error != null) error = error + " | default route: " + post(text, null);
            if (error == null || error.endsWith("default route: null")) {
                failedBatches = 0; lastError = null;
                int fb = BoxNet.fallbacks();
                if (fb != reportedFallbacks) { reportedFallbacks = fb; log("upload name lookup failed " + fb + "x so far; used the address fallback (BoxNet)"); }
                continue;
            }
            failedBatches++; lastError = error;
            Log.w("DBG/perf", "upload failed (" + failedBatches + "): " + error);
            synchronized (queue) {
                String[] lines = body.toString().split("\n");
                for (int i = lines.length - 1; i >= 0; i--) {
                    if (queue.size() >= MAX_QUEUE || queueChars + lines[i].length() > MAX_QUEUE_CHARS) {
                        queueDropped += i + 1; break;
                    }
                    queue.addFirst(lines[i]); queueChars += lines[i].length();
                }
            }
            showUploadErrorOnce(error);
        }
    }

    /** One POST; returns null on HTTP 2xx, else the exception/status text. Goes through BoxNet so a failed name
     *  lookup of the sslip.io collector falls back to its address (user 2026-12-06 screenshot: UnknownHostException). */
    private static String post(String text, Network network) {
        try {
            byte[] bytes = text.getBytes(StandardCharsets.UTF_8);
            okhttp3.Request req = new okhttp3.Request.Builder().url(ENDPOINT)
                    .header("X-Device", Build.MODEL)
                    .post(okhttp3.RequestBody.create(bytes, okhttp3.MediaType.get("text/plain; charset=utf-8"))).build();
            try (okhttp3.Response r = BoxNet.client(network, 10000).newCall(req).execute()) {
                int code = r.code();
                return code >= 200 && code < 300 ? null : "HTTP " + code;
            }
        } catch (Exception e) {
            return e.getClass().getSimpleName() + ": " + e.getMessage();
        }
    }
    private static void showUploadErrorOnce(String error) {
        Context ctx = appContext;
        if (toastShown || ctx == null) return;
        toastShown = true;
        new android.os.Handler(android.os.Looper.getMainLooper()).post(() ->
                android.widget.Toast.makeText(ctx, "Map log upload failed: " + error, android.widget.Toast.LENGTH_LONG).show());
    }

    private static Network validatedNetwork() {
        ConnectivityManager cm = connectivity;
        if (cm == null) return null;
        for (Network n : cm.getAllNetworks()) {
            NetworkCapabilities caps = cm.getNetworkCapabilities(n);
            if (caps != null && caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                    && caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED)) return n;
        }
        return null;
    }
}
