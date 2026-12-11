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
import java.io.File
import java.io.IOException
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

    // Purpose: target the map's accessibility identity, independent of its reported View class.
    // Invocation: CI scenario 3. Contract: on lookup failure dump before instrumentation exits, in app-private storage;
    // core-app.yml exports it to capture/. Preserve the lookup failure if dumping fails (attach the I/O error).
    // Verification: CI checks native gesture/zoom/tile logs; local compilation and emulator execution are excluded.
    @Test
    fun panAndPinch() {
        val context = instrumentation.targetContext
        context.startActivity(Intent(context, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
        // Fresh node per gesture: UiObject2 is bound to one View and may go stale across lifecycle/UI changes.
        fun map() = (device.wait(Until.findObject(By.desc("Map").pkg(context.packageName)), 30_000)
            ?: run {
                val failure = IllegalStateException("map surface not found (content description: Map)")
                try {
                    device.dumpWindowHierarchy(File(context.filesDir, "s3-map-missing.xml"))
                } catch (dumpFailure: IOException) {
                    failure.addSuppressed(dumpFailure)
                }
                throw failure
            }).also { it.setGestureMarginPercentage(0.15f) }
        map() // retain the original required initial lookup and missing-map evidence path
        phase("PHASE3_LOADED", 30_000)
        map().swipe(Direction.LEFT, 0.6f, 1500)   // pan: content moves left, the camera moves east
        phase("PHASE3_PANNED", 15_000)
        map().pinchOpen(0.8f, 1500)               // zoom in
        phase("PHASE3_ZOOMED_IN", 15_000)
        map().pinchClose(0.8f, 1500)              // zoom out
        map().pinchClose(0.8f, 1500)
        phase("PHASE3_ZOOMED_OUT", 15_000)
        // Stress (user 2026-12-10: the phone build died "when I pushed it too hard"): 12 rounds of fast full pinches, flings
        // and fast swipes in all four directions, back to back, then the app must still be running and showing the map.
        val directions = arrayOf(Direction.LEFT, Direction.UP, Direction.RIGHT, Direction.DOWN)
        for (round in 0 until 12) {
            map().pinchOpen(1f, 6000)
            // Same physical fling path, without waiting for nonexistent SurfaceView scroll-finished events.
            map().swipe(Direction.reverse(directions[round % 4]), 1f, 8000)
            map().pinchClose(1f, 6000)
            map().swipe(directions[(round + 2) % 4], 0.8f, 8000)
        }
        phase("PHASE3_STRESSED", 10_000)
        // Purpose: expose late tile-arrival regressions with the camera held still.
        // Invocation: end of the real gesture scenario. Contract: leave the map untouched;
        // core_gesture_check requires full coverage and zero lost area through this interval.
        // Verification: retained STILL screenshot plus per-second native coverage records in CI.
        phase("PHASE3_STILL", 10_000)
        check(device.executeShellCommand("pidof ${context.packageName}").isNotBlank()) { "app process gone after the stress gestures" }
        checkNotNull(device.findObject(By.desc("Map").pkg(context.packageName))) { "map gone after the stress gestures" }
    }
}
