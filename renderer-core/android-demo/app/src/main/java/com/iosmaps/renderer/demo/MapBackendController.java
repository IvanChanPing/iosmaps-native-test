package com.iosmaps.renderer.demo;

import android.content.Context;
import android.content.SharedPreferences;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import com.iosmaps.rea.flyover.FlyoverRules;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;
import java.util.function.IntConsumer;

/** Purpose: own requested/active/reason independently while the map still renders GLES.
 * Invocation: stable host attachment and the centered Force OpenGL ES switch.
 * Contract: UI-only policy, one serial process probe worker, at most one queued/running
 * probe per controller and one pending process-wide. Coalesce taps into the latest generation; do not retry failed
 * probes on frames or repeated rules. Only explicit Debug tests replace the GLES child.
 * Persisted taps outrank rules, including late cache/network publications. Detach drops
 * stale results and unregisters the rules listener; it never joins a driver on the UI.
 * Visual: existing map stays visible in Auto and Force GLES during development.
 * Verification: pure policy tests, source parsing/type delta and native probe matrix.
 */
final class MapBackendController {
    // A hung driver cannot accumulate Activities in an unbounded process work queue.
    // AbortPolicy reports saturation; CallerRuns would incorrectly load a driver on UI.
    private static final ExecutorService PROBES = new ThreadPoolExecutor(1, 1, 0, TimeUnit.MILLISECONDS,
            new ArrayBlockingQueue<>(1), r -> {
        Thread thread = new Thread(r, "map-vulkan-probe"); thread.setDaemon(true); return thread;
    });
    private final MapBackendSelection selection = new MapBackendSelection();
    private final SharedPreferences preferences;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private boolean attached;
    private final Runnable rulesChanged = () -> ui.post(() -> { if (attached) applyRules(); });
    private IntConsumer listener;
    private Runnable backendChanged;
    private long diagnosticId, diagnosticSerial;
    private boolean forceFailure;
    private VulkanFlatScene flat;
    private String active = "gles", activeReason = "development_gate";

    MapBackendController(Context context) {
        preferences = context.getSharedPreferences("map-backend", Context.MODE_PRIVATE);
        if (preferences.contains("requested")) {
            try {
                if (!selection.request(preferences.getInt("requested", MapBackendSelection.AUTO)))
                    DiagLog.log("backend selector rejected source=preferences reason=invalid_value");
            } catch (ClassCastException error) {
                DiagLog.log("backend selector rejected source=preferences reason=invalid_type");
            }
        } else applyRules();
        log("initial");
    }
    int requested() { return selection.requested(); }
    long diagnosticId() { return diagnosticId; }
    boolean forceFailure() { return forceFailure; }
    VulkanFlatScene flat() { return flat; }
    void setBackendChanged(Runnable value) { backendChanged = value; }
    /** Purpose: separate clear/fill/stroke development tests from normal Auto selection.
     * Invocation: MapActivity's Debug buttons. Contract: successful current probe/API29
     * and Auto required; each tap is a new intent, coalesced by the host while retiring.
     * Validation follows the explicit CI build flag; release builds cannot enter this test.
     * Visual: blue clear/path or forced failure returning to GLES. Verification: selector/GPU tests.
     */
    boolean diagnostic(boolean failInitialization) {
        return diagnostic(failInitialization,null);
    }
    boolean diagnostic(VulkanFlatScene source) { return diagnostic(false,source); }
    private boolean diagnostic(boolean failInitialization, VulkanFlatScene source) {
        if (!BuildConfig.DEBUG || Build.VERSION.SDK_INT < 29 || !selection.probeReady()) {
            DiagLog.log("backend diagnostic rejected reason=probe_or_gate"); return false;
        }
        forceFailure = failInitialization; flat = source; diagnosticId = ++diagnosticSerial;
        if (backendChanged != null) backendChanged.run();
        return true;
    }
    void gles() { diagnosticId = 0; flat = null; if (backendChanged != null) backendChanged.run(); }
    void active(String backend, String reason, long generation) {
        active = backend; activeReason = reason;
        DiagLog.log("backend select requested=" + (requested() == 0 ? "auto" : "force_gles") +
                " active=" + backend + " reason=" + reason + " generation=" + generation);
    }
    void vulkanFailure(String reason, long generation) {
        DiagLog.log("backend.switch from=vulkan to=gles reason=" + reason + " generation=" + generation);
        gles();
    }
    void setListener(IntConsumer value) { listener = value; if (value != null) value.accept(requested()); }

    /** Purpose: exact first-use default with user-choice precedence. Invocation: rule
     * publication, marshalled to UI. Contract: no preference write or repeated probe;
     * invalid numeric rules leave the last accepted mode. Verification: policy tests. */
    private void applyRules() {
        if (preferences.contains("requested")) return;
        double value = FlyoverRules.INSTANCE.dbl("TESTAPP_RENDER_BACKEND", MapBackendSelection.AUTO);
        if (!selection.ruleDefault(value)) {
            DiagLog.log("backend selector rejected source=rules reason=invalid_value"); return;
        }
        log("rules_" + FlyoverRules.INSTANCE.getCurrent().getSource());
        changed();
    }
    void request(int value) {
        if (!selection.request(value)) {
            DiagLog.log("backend selector rejected source=user reason=invalid_value"); return;
        }
        preferences.edit().putInt("requested", value).apply();
        if (value == MapBackendSelection.FORCE_GLES) { diagnosticId = 0; flat = null; }
        log("user"); changed();
    }
    private void changed() {
        if (listener != null) listener.accept(requested());
        if (backendChanged != null) backendChanged.run();
        startProbe();
    }
    void attach() {
        if (attached) return;
        attached = true; selection.attach();
        FlyoverRules.INSTANCE.addListener(rulesChanged);
        applyRules(); startProbe();
    }
    void detach() {
        attached = false; selection.detach();
        diagnosticId = 0; flat = null;
        FlyoverRules.INSTANCE.removeListener(rulesChanged);
        // Keep completion cleanup queued; generation checks suppress stale publication.
        // Removing it could strand the single in-flight slot across reattachment.
    }

    /** Purpose: load/query Vulkan lazily without holding the UI or EGL thread.
     * Invocation: one Auto attempt per generation. Contract: API floor before linkage;
     * returned capability data is preliminary, never an instruction to select Vulkan.
     * All asynchronous publication passes the same generation check. Verification:
     * policy tests cover old completions, Force/Auto and below-floor requests. */
    private void startProbe() {
        long token = selection.beginProbe(Build.VERSION.SDK_INT);
        if (token < 0) { log("selection"); return; }
        Runnable task = () -> {
            String result;
            try { result = VulkanProbe.inspect(); }
            catch (LinkageError | RuntimeException error) {
                result = "ok=0 stage=jni reason=" + error.getClass().getSimpleName();
            }
            String record = result == null ? "ok=0 stage=jni reason=null_result" : result;
            ui.post(() -> {
                if (selection.complete(token, record.startsWith("ok=1 "))) {
                    DiagLog.log("vk.cap generation=" + token + " " + record); log("probe");
                }
                if (attached) startProbe();
            });
        };
        try { PROBES.execute(task); }
        catch (RejectedExecutionException error) {
            selection.complete(token, false);
            DiagLog.log("vk.cap generation=" + token + " ok=0 stage=worker reason=queue_full");
            log("worker");
        }
    }
    private void log(String source) {
        DiagLog.log("backend select requested=" + (requested() == 0 ? "auto" : "force_gles") +
                " active=" + active + " reason=" + (active.equals("gles") ? selection.reason() : activeReason) +
                " generation=" + selection.generation() + " source=" + source);
    }
}
