package com.iosmaps.core

import android.content.res.AssetManager
import android.view.Surface
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlin.concurrent.thread

/** NativeCore — JNI lifecycle/input boundary and a conflated status stream; no per-frame status polling. */
object NativeCore {
    init { System.loadLibrary("iosmapscore") }

    private val statusUpdates = MutableStateFlow("iOS Maps Core — starting")
    val statusText = statusUpdates.asStateFlow()
    private var statusObserverStarted = false

    /** Purpose: deliver changed native status without main-thread JNI, periodic wakeups or Activity retention.
     * Invocation: MainActivity after start; synchronized guard keeps one observer across Activity recreation.
     * Contract: process lifetime like the native core, one latest StateFlow value, native wait releases its lock and
     * suppresses delivery while paused. A recreated screen immediately collects the retained value.
     * Verification: Actions lifecycle/tour; the named core-status thread is visible to the existing CPU sampler. */
    @Synchronized fun observeStatus() {
        if (statusObserverStarted) return
        statusObserverStarted = true
        thread(name = "core-status", isDaemon = true) {
            var previous = ""
            while (true) {
                previous = awaitStatus(previous)
                statusUpdates.value = previous
            }
        }
    }
    private external fun awaitStatus(previous: String): String

    /** Starts the core once per process: log upload, CA bundle from assets, then the tile load on a native thread.
     *  [tileCacheDir]: folder where built tiles are stored so they are never built twice (the app's cache folder). */
    external fun start(assets: AssetManager, device: String, diagUrl: String, buildId: String, tileCacheDir: String)
    /** Surface created or resized (SurfaceHolder.surfaceChanged). */
    external fun surface(surface: Surface, width: Int, height: Int)
    /** Surface going away; returns after the render thread released it. */
    external fun surfaceGone()
    /** Purpose: join Vulkan redraw to window synchronization without blocking UI.
     * Invocation: Callback2 after surfaceChanged; issue ticket before scheduling the waiter.
     * Contract: one temporary waiter per callback; presentation/retirement releases it, no polling.
     * Framework completion stays off UI even for a missing/failed surface: it may itself wait for a BLAST transaction.
     * Verification: Actions immediate toggle/recreate PNG gate. */
    fun redrawSurface(drawingFinished: Runnable) {
        val ticket = requestSurfaceRedraw()
        thread(name = "surface-redraw", isDaemon = true) {
            try { if (ticket != 0L) awaitSurfaceRedraw(ticket) } finally { drawingFinished.run() }
        }
    }
    private external fun requestSurfaceRedraw(): Long
    private external fun awaitSurfaceRedraw(ticket: Long)
    /** Purpose: display-only lane/crosswalk switch; no geometry or network changes.
     * Invocation: restored preferences or the labelled map control. Contract: short native event/wake only.
     * Verification: Actions real toggle clicks and submitted detail counters. */
    external fun setMarkingsVisible(visible: Boolean)
    /** Persisted45degree oblique view; retained geometry, labels and native input share the same camera. */
    external fun setOblique(enabled: Boolean)
    /** The default network became usable (MainActivity's network callback): a load waiting in its retry back-off tries now. */
    external fun networkChanged()
    /** MainActivity onResume (true) / onPause (false): network retries only start while the activity is resumed. */
    external fun setResumed(resumed: Boolean)
    /** Android onTrimMemory level (20 = UI hidden, 40 = background); the render thread frees tiles, atlas and caches. */
    external fun trimMemory(level: Int)
    /** Short multi-line status for the on-screen text. */
    external fun status(): String
    /** Map-surface touch: MotionEvent.actionMasked + the pointers still down after it (raw pixels). Gestures are native. */
    external fun touch(action: Int, ids: IntArray, xs: FloatArray, ys: FloatArray)
    /** One line into the core's uploaded log (crash reports from MainActivity.reportPreviousExits). Call after start(). */
    external fun log(line: String)
}
