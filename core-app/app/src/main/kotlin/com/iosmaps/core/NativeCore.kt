package com.iosmaps.core

import android.content.res.AssetManager
import android.view.Surface

/** NativeCore — the whole JNI surface of libiosmapscore (core_jni.cpp). Four calls; nothing per frame or per tile. */
object NativeCore {
    init { System.loadLibrary("iosmapscore") }

    /** Starts the core once per process: log upload, CA bundle from assets, then the tile load on a native thread.
     *  [tileCacheDir]: folder where built tiles are stored so they are never built twice (the app's cache folder). */
    external fun start(assets: AssetManager, device: String, diagUrl: String, buildId: String, tileCacheDir: String)
    /** Surface created or resized (SurfaceHolder.surfaceChanged). */
    external fun surface(surface: Surface, width: Int, height: Int)
    /** Surface going away; returns after the render thread released it. */
    external fun surfaceGone()
    /** The default network became usable (MainActivity's network callback): a load waiting in its retry back-off tries now. */
    external fun networkChanged()
    /** MainActivity onResume (true) / onPause (false): network retries only start while the activity is resumed. */
    external fun setResumed(resumed: Boolean)
    /** Short multi-line status for the on-screen text. */
    external fun status(): String
    /** Map-surface touch: MotionEvent.actionMasked + the pointers still down after it (raw pixels). Gestures are native. */
    external fun touch(action: Int, ids: IntArray, xs: FloatArray, ys: FloatArray)
    /** One line into the core's uploaded log (crash reports from MainActivity.reportPreviousExits). Call after start(). */
    external fun log(line: String)
}
