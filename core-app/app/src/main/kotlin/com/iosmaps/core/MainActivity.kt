package com.iosmaps.core

import android.app.ActivityManager
import android.app.ApplicationExitInfo
import android.content.Context
import android.content.SharedPreferences
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.os.Build
import android.os.Bundle
import android.util.Base64
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.widget.Switch
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.text.BasicText
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.viewinterop.AndroidView
import java.io.File
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

/**
 * MainActivity — the only screen of "iOS Maps Core" (launcher label). Compose shell only: all map work (network, decode,
 * Vulkan drawing) is native, in libiosmapscore (app/src/main/cpp). This file hosts the map surface and shows the core's status.
 * Status: slice 1 (one Apple tile), CI-emulator checked only.
 */
class MainActivity : ComponentActivity() {
    // networkWatch — tells the native core when the default network is usable (connected, or validated = DNS and internet
    // checked by the system), so a tile load that failed offline or before DNS was ready retries at once instead of
    // waiting out its back-off. Callbacks arrive on ConnectivityManager's own handler thread (one thread, so no locking);
    // only real transitions are reported (new network, or validated changing), never repeated capability updates such as
    // signal strength, so the back-off is not cut short again and again.
    private val networkWatch = object : ConnectivityManager.NetworkCallback() {
        private var lastReported: Pair<Network, Boolean>? = null
        private fun report(network: Network, validated: Boolean) {
            val key = network to validated
            if (key == lastReported) return
            lastReported = key
            NativeCore.networkChanged()
        }
        override fun onAvailable(network: Network) = report(network, false)
        override fun onCapabilitiesChanged(network: Network, capabilities: NetworkCapabilities) =
            report(network, capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED))
        override fun onLost(network: Network) {
            if (lastReported?.first == network) lastReported = null
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        // Built tiles live in the app's cache folder (Android may clear it when storage is low; the map then downloads again).
        NativeCore.start(assets, Build.MODEL, BuildConfig.DIAG_URL, BuildConfig.BUILD_ID, File(cacheDir, "tiles").absolutePath)
        NativeCore.observeStatus()
        installJavaCrashNote()
        if (savedInstanceState == null) Thread({ reportPreviousExits() }, "exit-report").start()
        getSystemService(ConnectivityManager::class.java).registerDefaultNetworkCallback(networkWatch)
        setContent { CoreScreen() }
    }

    // Retry admission follows the activity lifecycle (resumed = in front of the user), not the surface: screen-off can
    // pause the activity while its surface stays alive.
    override fun onResume() {
        super.onResume()
        NativeCore.setResumed(true)
    }

    override fun onPause() {
        NativeCore.setResumed(false)
        super.onPause()
    }

    override fun onDestroy() {
        getSystemService(ConnectivityManager::class.java).unregisterNetworkCallback(networkWatch)
        super.onDestroy()
    }

    // crashReport — on launch (background thread "exit-report"), uploads why the app's earlier runs ended, so a crash on the
    // phone reaches the developer with no user action: Android's ApplicationExitInfo (API 30+) reason/status/memory/description,
    // for a native crash (API 31+) the system crash report = tombstone protobuf, base64 in 480-char parts (decode on the box with
    // protoc + AOSP debuggerd tombstone.proto, symbolise with the release's iosmaps-core-arm64-symbols.so), for other reasons
    // the trace text (e.g. ANR thread dump), plus the Java stack saved by javaCrashNote. Each exit is reported once (newest
    // reported timestamp kept in SharedPreferences "exitinfo").
    private fun reportPreviousExits() {
        File(filesDir, JAVA_CRASH_FILE).takeIf { it.exists() }?.let { note ->
            note.readLines().take(80).forEach { NativeCore.log("javacrash $it") }
            note.delete()
        }
        val prefs = getSharedPreferences("exitinfo", MODE_PRIVATE)
        val seen = prefs.getLong("lastTimestamp", 0L)
        val exits = getSystemService(ActivityManager::class.java).getHistoricalProcessExitReasons(null, 0, 5)
        for (exit in exits.sortedBy { it.timestamp }) {
            if (exit.timestamp <= seen) continue
            NativeCore.log("exitinfo time=${exit.timestamp} reason=${exit.reason} status=${exit.status} importance=${exit.importance} " +
                "pss=${exit.pss}kB rss=${exit.rss}kB desc=${exit.description}")
            val trace = try { exit.traceInputStream?.use { it.readBytes() } } catch (e: Exception) {
                NativeCore.log("exitinfo time=${exit.timestamp} trace unreadable: $e"); null
            } ?: continue
            if (exit.reason == ApplicationExitInfo.REASON_CRASH_NATIVE) {
                val parts = Base64.encodeToString(trace, Base64.NO_WRAP).chunked(480)
                parts.forEachIndexed { i, part -> NativeCore.log("exitinfo tombstone time=${exit.timestamp} part=${i + 1}/${parts.size} $part") }
            } else {
                String(trace).lineSequence().take(400).forEach { NativeCore.log("exitinfo trace $it") }
            }
        }
        exits.maxOfOrNull { it.timestamp }?.let { if (it > seen) prefs.edit().putLong("lastTimestamp", it).apply() }
    }

    // javaCrashNote — an uncaught Java/Kotlin exception's stack is written to files/java-crash.txt before the process dies
    // (the log upload thread cannot flush in time); reportPreviousExits uploads it on the next launch. Installed once per
    // process and chained to the previous handler, so the normal crash behaviour is unchanged.
    private fun installJavaCrashNote() {
        if (crashNoteInstalled) return
        crashNoteInstalled = true
        val dir = filesDir
        val previous = Thread.getDefaultUncaughtExceptionHandler()
        Thread.setDefaultUncaughtExceptionHandler { thread, error ->
            runCatching { File(dir, JAVA_CRASH_FILE).writeText("thread=${thread.name}\n" + error.stackTraceToString()) }
            previous?.uncaughtException(thread, error)
        }
    }

    private companion object {
        const val JAVA_CRASH_FILE = "java-crash.txt"
        @Volatile var crashNoteInstalled = false
    }
}

// forwardTouch — the pointers that are still down after this event (the one lifted by ACTION_POINTER_UP is left out; UP and
// CANCEL send none), in raw view pixels, with the masked action. Nothing else happens on the UI thread.
private fun forwardTouch(event: MotionEvent) {
    val action = event.actionMasked
    val lifted = if (action == MotionEvent.ACTION_POINTER_UP) event.actionIndex else -1
    val keep = if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) 0
               else event.pointerCount - (if (lifted >= 0) 1 else 0)
    val ids = IntArray(keep); val xs = FloatArray(keep); val ys = FloatArray(keep)
    var n = 0
    if (keep > 0) for (i in 0 until event.pointerCount) {
        if (i == lifted) continue
        ids[n] = event.getPointerId(i); xs[n] = event.getX(i); ys[n] = event.getY(i); n++
    }
    NativeCore.touch(action, ids, xs, ys)
}

@Composable
private fun CoreScreen() {
    val app = LocalContext.current.applicationContext
    var preferences by remember { mutableStateOf<SharedPreferences?>(null) }
    var markingsVisible by remember { mutableStateOf(true) }
    var oblique by remember { mutableStateOf(false) }
    // Purpose: restore the display-only option before the first map surface, without disk reads on the UI thread.
    // Invocation: screen creation. Contract: platform preferences own persistence; native receives only a boolean.
    // Verification: Actions toggles/recreates this screen and checks the actual switch and native draw counters.
    LaunchedEffect(app) {
        val stored = withContext(Dispatchers.IO) {
            app.getSharedPreferences("map-display", Context.MODE_PRIVATE).let { Triple(it, it.getBoolean("markings", true), it.getBoolean("oblique", false)) }
        }
        NativeCore.setMarkingsVisible(stored.second)
        markingsVisible = stored.second
        NativeCore.setOblique(stored.third)
        oblique = stored.third
        preferences = stored.first
    }
    Box(Modifier.fillMaxSize()) {
        // mapSurface — full-screen SurfaceView; native Vulkan draws into it (render thread in core.cpp). Its touch listener
        // only forwards raw pointers (pan / pinch are recognised natively, camera.cpp).
        // Purpose: expose the map by content description; SurfaceView inherits the accessibility class android.view.View.
        // Invocation: GestureTest selects "Map" through UiAutomator. Contract: identity only; touch/surface ownership unchanged.
        // Visual: full-screen map below the status text; no visible label added. Verification: scenario 3 in core-app.yml (CI).
        if (preferences != null) AndroidView(modifier = Modifier.fillMaxSize(), factory = { context ->
            SurfaceView(context).apply {
                contentDescription = "Map"
                setOnTouchListener { view, event -> forwardTouch(event); if (event.actionMasked == MotionEvent.ACTION_UP) view.performClick(); true }
                // Purpose: synchronize new/resized map content with the window instead of declaring it ready at once.
                // Contract: Callback2 completes off UI after native present/retirement; no snapshot or visible overlay.
                // Verification: Actions retains immediate toggle/recreate captures and rejects black map regions.
                holder.addCallback(object : SurfaceHolder.Callback2 {
                    override fun surfaceCreated(holder: SurfaceHolder) {}
                    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) =
                        NativeCore.surface(holder.surface, width, height)
                    // Blocks until the native render thread has let go of the surface (Android surface contract).
                    override fun surfaceDestroyed(holder: SurfaceHolder) = NativeCore.surfaceGone()
                    override fun surfaceRedrawNeeded(holder: SurfaceHolder) = Unit // API31+ invokes the async override
                    override fun surfaceRedrawNeededAsync(holder: SurfaceHolder, drawingFinished: Runnable) =
                        NativeCore.redrawSurface(drawingFinished)
                })
            }
        })
        CoreStatus(Modifier.align(Alignment.TopStart))
        // Purpose: user-controlled2D/3D view, restored before Surface creation; no new work on the UI thread.
        // Invocation: independent platform Switch, consumes its own touches. Contract: platform preferences persist;
        // camera synchronization resets finger anchors and demands one frame, never rebuilds retained geometry.
        // Visual: small white "3D" switch above the lane control. Verification: Actions real click/recreate/3D captures.
        if (preferences != null) AndroidView(
            modifier = Modifier.align(Alignment.BottomEnd).padding(end = 8.dp, bottom = 96.dp),
            factory = { context ->
                Switch(context).apply {
                    text = "3D"
                    contentDescription = "3D buildings"
                    textSize = 12f
                    setTextColor(android.graphics.Color.WHITE)
                    setBackgroundColor(0x99000000.toInt())
                    val pad = (6 * resources.displayMetrics.density).toInt()
                    setPadding(pad, pad, pad, pad)
                    isChecked = oblique
                    setOnCheckedChangeListener { _, checked ->
                        oblique = checked
                        preferences?.edit()?.putBoolean("oblique", checked)?.apply()
                        NativeCore.setOblique(checked)
                    }
                }
            },
        )
        // markingsSwitch — small white labelled switch on translucent black at bottom-right, above system navigation.
        // Purpose: hide only lane paint/crosswalks immediately. Invocation: real click on this platform Switch.
        // Contract: its own View consumes touches; no event reaches forwardTouch. Default on; platform apply persists
        // changes asynchronously in order. Native logs/wakes one frame; immutable tile data and downloads are untouched.
        // Verification: Actions UI clicks, unchanged camera receipt and off/on draw screenshots.
        if (preferences != null) AndroidView(
            modifier = Modifier.align(Alignment.BottomEnd).padding(end = 8.dp, bottom = 48.dp),
            factory = { context ->
                Switch(context).apply {
                    text = "Lanes & crosswalks"
                    contentDescription = "Lanes & crosswalks"
                    textSize = 12f
                    setTextColor(android.graphics.Color.WHITE)
                    setBackgroundColor(0x99000000.toInt())
                    val pad = (6 * resources.displayMetrics.density).toInt()
                    setPadding(pad, pad, pad, pad)
                    isChecked = markingsVisible
                    setOnCheckedChangeListener { _, checked ->
                        markingsVisible = checked
                        preferences?.edit()?.putBoolean("markings", checked)?.apply()
                        NativeCore.setMarkingsVisible(checked)
                    }
                }
            },
        )
    }
}

/** Purpose: isolate status recomposition from the native map surface.
 * Invocation: CoreScreen's top-left overlay. Contract: collects the existing conflated native event stream; no timer,
 * JNI call, or map mutation on the UI thread. Native foreground admission suppresses background publications.
 * Visual: unchanged small white 11sp text on translucent black, 40dp from top and 8dp from left.
 * Verification: Actions startup/resume screenshots and per-thread tour CPU samples. */
@Composable
private fun CoreStatus(modifier: Modifier) {
    val status by NativeCore.statusText.collectAsState()
    BasicText(
        status,
        style = TextStyle(color = Color.White, fontSize = 11.sp),
        modifier = modifier.padding(top = 40.dp, start = 8.dp)
            .background(Color(0x99000000)).padding(6.dp),
    )
}
