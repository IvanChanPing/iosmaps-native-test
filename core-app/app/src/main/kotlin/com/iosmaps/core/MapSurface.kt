package com.iosmaps.core

import android.content.Context
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.ViewTreeObserver

/** Purpose: publish the window and its native map together after creation/resize, retaining the previous window frame.
 * Invocation: CoreScreen's AndroidView; touches/accessibility stay in that existing host.
 * Contract: native presentation alone is insufficient: SurfaceView also posts its transparent-region update to UI.
 * Cancel parent drawing until that update has run; SurfaceView's own pre-draw still creates the native surface.
 * No blocking UI call, frame copy, snapshot, fade, readiness timer or change to tile/cache ownership.
 * Visual: old map remains until the new map/window can be composed together.
 * Verification: Actions immediate toggle/recreate PNGs, including retained CI36's RGB48 grey-frame regression. */
internal class MapSurface(context: Context) : SurfaceView(context), SurfaceHolder.Callback2 {
    // UI-thread state only; the worker captures an immutable generation and posts its completion back to UI.
    private var generation = 0L
    private var frameReady = false
    private var observer: ViewTreeObserver? = null
    private val beforeWindowDraw = ViewTreeObserver.OnPreDrawListener {
        frameReady || visibility != VISIBLE || windowVisibility != VISIBLE
    }

    init { holder.addCallback(this) }

    override fun onAttachedToWindow() {
        super.onAttachedToWindow() // registers SurfaceView's surface-creation pre-draw before our draw gate
        frameReady = false
        observer = viewTreeObserver.also { it.addOnPreDrawListener(beforeWindowDraw) }
    }

    override fun onDetachedFromWindow() {
        ++generation
        frameReady = false
        observer?.takeIf { it.isAlive }?.removeOnPreDrawListener(beforeWindowDraw)
        observer = null
        super.onDetachedFromWindow()
    }

    override fun surfaceCreated(holder: SurfaceHolder) { frameReady = false }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        NativeCore.surface(holder.surface, width, height)
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        ++generation
        frameReady = false
        NativeCore.surfaceGone() // Android requires the renderer's actual release before this callback returns
    }

    override fun surfaceRedrawNeeded(holder: SurfaceHolder) = Unit // supported API31+ uses the async override

    override fun surfaceRedrawNeededAsync(holder: SurfaceHolder, drawingFinished: Runnable) {
        // Only redraw-needed arms the gate: Android can report surfaceChanged without requesting a redraw.
        // A newer callback invalidates an older completion even when both refer to the same Surface.
        val expected = ++generation
        frameReady = false
        NativeCore.redrawSurface(Runnable {
            // This framework callback may await a BLAST transaction, so it remains on the redraw worker.
            // Its performDrawFinished UI task is queued BEFORE our post, preserving the transparent-region ordering.
            drawingFinished.run()
            post {
                if (expected == generation && isAttachedToWindow) {
                    frameReady = true
                    invalidate()
                    NativeCore.log("surface window ready generation=$expected")
                }
            }
        })
    }
}
