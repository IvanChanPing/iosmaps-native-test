package com.iosmaps.core

import android.content.Intent
import android.os.SystemClock
import android.util.Log
import androidx.test.ext.junit.runners.AndroidJUnit4
import androidx.test.platform.app.InstrumentationRegistry
import androidx.test.uiautomator.By
import androidx.test.uiautomator.Direction
import androidx.test.uiautomator.UiDevice
import androidx.test.uiautomator.Until
import org.junit.Test
import org.junit.runner.RunWith

/**
 * GestureTest — CI scenario 3 of iOS Maps Core (slice 3a). Real touch input through the system (UiAutomator injects
 * MotionEvents into the app window, the same path a finger takes): pan the map, pinch it open (zoom in), pinch it closed
 * twice (zoom out). Not a unit test: core-app.yml reads the app's own log (gesture / tile / frame lines) between the phase
 * markers this test writes (logcat tag coreci) and keeps the screenshots it takes with screencap.
 * Run: am instrument -w -e class com.iosmaps.core.GestureTest com.iosmaps.core.test/androidx.test.runner.AndroidJUnitRunner
 */
@RunWith(AndroidJUnit4::class)
class GestureTest {
    private val instrumentation = InstrumentationRegistry.getInstrumentation()
    private val device = UiDevice.getInstance(instrumentation)

    private fun phase(name: String, settleMs: Long) {
        SystemClock.sleep(settleMs)   // let tiles for the new view load and draw before the marker and screenshot
        Log.i("coreci", name)
        device.executeShellCommand("screencap -p /sdcard/Download/s3-$name.png")
    }

    @Test
    fun panAndPinch() {
        val context = instrumentation.targetContext
        context.startActivity(Intent(context, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
        val map = device.wait(Until.findObject(By.clazz("android.view.SurfaceView")), 30_000)
            ?: error("map surface not found")
        map.setGestureMarginPercentage(0.15f)   // keep fingers off the system gesture edges
        phase("PHASE3_LOADED", 30_000)
        map.swipe(Direction.LEFT, 0.6f, 1500)   // pan: content moves left, the camera moves east
        phase("PHASE3_PANNED", 15_000)
        map.pinchOpen(0.8f, 1500)               // zoom in
        phase("PHASE3_ZOOMED_IN", 15_000)
        map.pinchClose(0.8f, 1500)              // zoom out
        map.pinchClose(0.8f, 1500)
        phase("PHASE3_ZOOMED_OUT", 15_000)
    }
}
