package com.iosmaps.core

import android.os.Build
import android.os.Bundle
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
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        NativeCore.start(assets, Build.MODEL, BuildConfig.DIAG_URL, BuildConfig.BUILD_ID)
        setContent { CoreScreen() }
    }
}

@Composable
private fun CoreScreen() {
    var status by remember { mutableStateOf("") }
    // Status text refresh: twice a second from the native core (stage, timings). Not per frame.
    LaunchedEffect(Unit) { while (true) { status = NativeCore.status(); delay(500) } }
    Box(Modifier.fillMaxSize()) {
        // mapSurface — full-screen SurfaceView; native Vulkan draws into it (render thread in core.cpp).
        AndroidView(modifier = Modifier.fillMaxSize(), factory = { context ->
            SurfaceView(context).apply {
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
