package com.iosmaps.core

import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.os.Build
import android.os.Bundle
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.text.BasicText
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.viewinterop.AndroidView
import kotlinx.coroutines.delay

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
        NativeCore.start(assets, Build.MODEL, BuildConfig.DIAG_URL, BuildConfig.BUILD_ID)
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
    var status by remember { mutableStateOf("") }
    // Status text refresh: twice a second from the native core (stage, timings). Not per frame.
    LaunchedEffect(Unit) { while (true) { status = NativeCore.status(); delay(500) } }
    Box(Modifier.fillMaxSize()) {
        // mapSurface — full-screen SurfaceView; native Vulkan draws into it (render thread in core.cpp). Its touch listener
        // only forwards raw pointers (pan / pinch are recognised natively, camera.cpp).
        // Purpose: expose the map by content description; SurfaceView inherits the accessibility class android.view.View.
        // Invocation: GestureTest selects "Map" through UiAutomator. Contract: identity only; touch/surface ownership unchanged.
        // Visual: full-screen map below the status text; no visible label added. Verification: scenario 3 in core-app.yml (CI).
        AndroidView(modifier = Modifier.fillMaxSize(), factory = { context ->
            SurfaceView(context).apply {
                contentDescription = "Map"
                setOnTouchListener { view, event -> forwardTouch(event); if (event.actionMasked == MotionEvent.ACTION_UP) view.performClick(); true }
                holder.addCallback(object : SurfaceHolder.Callback {
                    override fun surfaceCreated(holder: SurfaceHolder) {}
                    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) =
                        NativeCore.surface(holder.surface, width, height)
                    // Blocks until the native render thread has let go of the surface (Android surface contract).
                    override fun surfaceDestroyed(holder: SurfaceHolder) = NativeCore.surfaceGone()
                })
            }
        })
        // statusText — small white monospace-ish text on a translucent black box, top-left: native stage + timings.
        BasicText(
            status,
            style = TextStyle(color = Color.White, fontSize = 11.sp),
            modifier = Modifier.align(Alignment.TopStart).padding(top = 40.dp, start = 8.dp)
                .background(Color(0x99000000)).padding(6.dp),
        )
    }
}
