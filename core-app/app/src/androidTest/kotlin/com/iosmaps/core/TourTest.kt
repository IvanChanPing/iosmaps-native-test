package com.iosmaps.core

import android.graphics.Point
import android.os.Debug
import android.os.Process
import android.os.SystemClock
import android.system.Os
import android.system.OsConstants
import android.util.Log
import androidx.test.ext.junit.runners.AndroidJUnit4
import androidx.test.ext.junit.rules.ActivityScenarioRule
import androidx.test.platform.app.InstrumentationRegistry
import androidx.test.uiautomator.By
import androidx.test.uiautomator.Direction
import androidx.test.uiautomator.UiDevice
import androidx.test.uiautomator.UiSelector
import androidx.test.uiautomator.Until
import java.io.File
import kotlin.math.abs
import kotlin.math.pow
import org.junit.Test
import org.junit.Rule
import org.junit.runner.RunWith

/**
 * Purpose: measure a long map session through real touches, including quiet observation and revisits.
 * Invocation: core_collect.py runs TourTest separately from GestureTest; core_session_report.py reads its markers.
 * Contract: test-thread only, no native hooks or app state changes; camera feedback comes from this PID's logcat.
 * Screenshots and /proc CPU samples reach the runner automatically. Failed injection/feedback fails this test.
 * Visual: drives the full-screen Map at zoom 12 through 19 and back; saves immediate and still map pictures.
 * Verification: core-app.yml compiles and exercises this on the x86_64 software-Vulkan emulator only.
 */
@RunWith(AndroidJUnit4::class)
class TourTest {
    @get:Rule val activity = ActivityScenarioRule(MainActivity::class.java)
    private val instrumentation = InstrumentationRegistry.getInstrumentation()
    private val device = UiDevice.getInstance(instrumentation)
    private val context = instrumentation.targetContext
    private val pid = Process.myPid()
    private val gesture = Regex("gesture end .*camera zoom=([0-9.]+) centre=([0-9.]+),([0-9.]+)")

    // Purpose: observe actual native camera feedback after synchronous system input, excluding old app processes.
    // Invocation: zoom and phase boundaries. Contract: missing feedback is a harness failure, never an assumed zoom.
    // Verification: reporter also requires measured 12/19/12 endpoints and nonempty gesture evidence.
    private fun camera(): List<Double> {
        val lines = device.executeShellCommand("logcat -d -t 4000 -v threadtime -s iosmapscore:I")
        val line = lines.lineSequence().filter { it.trim().split(Regex("\\s+")).getOrNull(2) == pid.toString() }
            .mapNotNull { gesture.find(it) }.lastOrNull()
        checkNotNull(line) { "no native camera feedback for pid=$pid" }
        return (1..3).map { line.groupValues[it].toDouble() }
    }

    // Purpose: reach a named zoom using canonical two-pointer injection and the camera's measured log2 ratio.
    // Invocation: each tour zoom transition. Contract: <=12 bounded corrections; no app configuration backdoor.
    // UiObject divides integer coordinate distances by steps before converting to float. One pixel per step ensures
    // the final MOVE reaches the endpoint; its terminal UP coordinates do not drive this app's MOVE-only camera.
    // Verification: each resulting native camera zoom is checked within 0.08 and included in phase markers.
    private fun zoomTo(target: Double) {
        repeat(12) {
            val delta = target - camera()[0]
            if (abs(delta) < 0.08) return
            val bounds = checkNotNull(device.findObject(By.desc("Map").pkg(context.packageName))).visibleBounds
            val change = delta.coerceIn(-1.0, 1.0)
            val start = bounds.width() * if (change > 0) 0.12 else 0.24
            val end = start * 2.0.pow(change)
            val cx = bounds.centerX()
            val cy = bounds.centerY()
            val map = device.findObject(UiSelector().description("Map").packageName(context.packageName))
            val steps = abs(end.toInt() - start.toInt()).coerceAtLeast(1)
            check(map.performTwoPointerGesture(Point(cx - start.toInt(), cy), Point(cx + start.toInt(), cy),
                Point(cx - end.toInt(), cy), Point(cx + end.toInt(), cy), steps)) { "pinch injection failed" }
        }
        error("zoom $target not reached; actual=${camera()}")
    }

    // Purpose: capture every thread, including the main TID omitted by native top-eight CPU summaries.
    // Invocation: phase boundaries and each two-second still observation. Contract: raw ticks plus monotonic time/hz;
    // reporter computes deltas per PID/TID, so disappearing/new threads and first samples are not false zeroes.
    // Verification: reporter fixtures check exact main-thread deltas; raw samples remain in logcat artifacts.
    private fun cpu() {
        val hz = Os.sysconf(OsConstants._SC_CLK_TCK)
        val elapsed = SystemClock.elapsedRealtime()
        File("/proc/self/task").listFiles()?.forEach { task ->
            try {
                val stat = File(task, "stat").readText()
                val end = stat.lastIndexOf(')')
                val fields = stat.substring(end + 2).trim().split(Regex("\\s+"))
                val ticks = fields[11].toLong() + fields[12].toLong()
                val name = stat.substring(stat.indexOf('(') + 1, end).replace(' ', '_')
                Log.i("coreci", "TOUR_CPU pid=$pid tid=${task.name} name=$name ticks=$ticks hz=$hz elapsed=$elapsed")
            } catch (failure: java.io.IOException) {
                Log.i("coreci", "TOUR_CPU_GONE tid=${task.name} reason=${failure.javaClass.simpleName}")
            }
        }
    }

    // Purpose: collect input, immediate image, and eight seconds of truly still measurements as distinct intervals.
    // Invocation: every named tour phase. Contract: observation duration is a measurement window, not a readiness guess;
    // map bounds and crop margin exclude the top status overlay/system edges. Both images exported even on later failure.
    // Verification: reporter requires both images and complete phase ordering, and measures their background fraction.
    private fun phase(name: String, revisit: Boolean = false, action: () -> Unit) {
        val map = checkNotNull(device.findObject(By.desc("Map").pkg(context.packageName)))
        val b = map.visibleBounds
        Log.i("coreci", "TOUR_BEGIN $name revisit=${if (revisit) 1 else 0} rect=${b.left},${b.top},${b.right},${b.bottom}")
        cpu()
        action()
        check(device.takeScreenshot(File(context.filesDir, "tour-$name-moving.png"))) { "screenshot failed" }
        Log.i("coreci", "TOUR_STILL $name camera=${camera().joinToString(",")}")
        repeat(4) {
            SystemClock.sleep(2_000) // exactly eight seconds of still observation, with four CPU samples
            cpu()
        }
        check(device.takeScreenshot(File(context.filesDir, "tour-$name-still.png"))) { "screenshot failed" }
        Log.i("coreci", "TOUR_END $name camera=${camera().joinToString(",")}")
    }

    // Purpose: inspect physical toggle separately from retained recreation/moving/still observations.
    // Contract: immediate system screenshot after checked-state receipt, no delay/readiness hook; collector exports it.
    // Verification: reporter rejects black pixels in this image as well as both existing phase captures.
    private fun captureToggle(name: String) {
        check(device.takeScreenshot(File(context.filesDir, "tour-$name-toggle.png"))) { "toggle screenshot failed" }
    }

    // Purpose: identify Java/UI method stacks behind the existing per-thread CPU measurements.
    // Invocation: AFTER TOUR_DONE, so sampling overhead never enters the named comparison phases.
    // Contract: platform sampling, 8 MiB bound, 1 ms interval, one active pan sequence plus an eight-second still window;
    // always stop/flush on failure. The collector exports this exact private test artifact automatically.
    // Verification: Actions requires a nonempty trace; inspect its main TID separately from instrumentation/native waits.
    private fun sampleMainThread() {
        val trace = File(context.filesDir, "tour-main-thread.trace")
        Log.i("coreci", "PROFILE_BEGIN pid=$pid file=${trace.name} intervalUs=1000 bufferBytes=8388608")
        Debug.startMethodTracingSampling(trace.absolutePath, 8 * 1024 * 1024, 1000)
        try {
            val map = checkNotNull(device.findObject(By.desc("Map").pkg(context.packageName)))
            map.setGestureMarginPercentage(0.15f)
            cpu()
            repeat(2) {
                map.swipe(Direction.LEFT, 0.6f, 6000)
                map.swipe(Direction.RIGHT, 0.6f, 6000)
            }
            Log.i("coreci", "PROFILE_STILL pid=$pid")
            repeat(4) {
                SystemClock.sleep(2_000) // bounded CPU/stack observation window, not a readiness delay
                cpu()
            }
        } finally {
            Debug.stopMethodTracing()
            Log.i("coreci", "PROFILE_END pid=$pid bytes=${trace.length()}")
        }
        check(trace.isFile && trace.length() > 0) { "method sample was not written" }
    }

    @Test
    fun manhattanTour() {
        fun map() = checkNotNull(device.wait(Until.findObject(By.desc("Map").pkg(context.packageName)), 30_000))
            .also { it.setGestureMarginPercentage(0.15f) }
        // A tiny real pan obtains the initial native camera receipt without assuming the app's start zoom.
        map().swipe(Direction.LEFT, 0.02f, 1500)
        phase("z12-start") { zoomTo(12.0) }
        for ((zoom, direction) in listOf(14.0 to Direction.LEFT, 16.0 to Direction.UP, 19.0 to Direction.LEFT)) {
            phase("z${zoom.toInt()}-anchor") {
                zoomTo(zoom)
                // Purpose: measure the requested full street/label/building load over land, beyond the Hudson anchor.
                // Invocation: z16 transition through real existing map swipes; source camera feedback still gates zoom.
                // Contract: additive physical input, all out/back blocks and eight-second still checks remain unchanged.
                // Verification: Actions must show submitted road/place labels and footprint parts, with retained images.
                if (zoom == 16.0) repeat(8) { map().swipe(Direction.LEFT, 0.8f, 8000) }
            }
            if (zoom == 16.0) {
                // Purpose: exercise the real labelled switch over dense street content and restore from platform prefs.
                // Invocation: physical UI clicks and maintained ActivityScenario recreation, no settings/JNI backdoor.
                // Contract: camera/gesture route unchanged, native presented counters prove actual off/on draw policy;
                // both existing eight-second capture windows and the full original tour remain required.
                val before = camera()
                phase("markings-off") {
                    val control = checkNotNull(device.wait(Until.findObject(By.desc("Lanes & crosswalks").pkg(context.packageName)), 30_000))
                    check(control.isChecked) { "lane/crosswalk option not initially on" }
                    control.click()
                    check(device.wait(Until.hasObject(By.desc("Lanes & crosswalks").checked(false)), 30_000))
                    captureToggle("markings-off")
                    activity.getScenario().recreate()
                    check(device.wait(Until.hasObject(By.desc("Lanes & crosswalks").checked(false)), 30_000)) { "option did not restore" }
                }
                phase("markings-on") {
                    checkNotNull(device.findObject(By.desc("Lanes & crosswalks").pkg(context.packageName))).click()
                    check(device.wait(Until.hasObject(By.desc("Lanes & crosswalks").checked(true)), 30_000))
                    captureToggle("markings-on")
                }
                check(camera() == before) { "switch touches reached the map gesture path" }
                // Purpose: capture compact roofs/walls and exercise persisted mode through real UI actions.
                // Contract: UI recreation retains camera/GPU cache; full existing tour continues in2D.
                // Visual: same dense blocks in oblique3D then flat2D. Verification: report requires actual solid draws.
                phase("buildings-3d") {
                    checkNotNull(device.findObject(By.desc("3D buildings").pkg(context.packageName))).click()
                    check(device.wait(Until.hasObject(By.desc("3D buildings").checked(true)), 30_000))
                    captureToggle("buildings-3d")
                    activity.getScenario().recreate()
                    check(device.wait(Until.hasObject(By.desc("3D buildings").checked(true)), 30_000))
                }
                phase("buildings-2d") {
                    checkNotNull(device.findObject(By.desc("3D buildings").pkg(context.packageName))).click()
                    check(device.wait(Until.hasObject(By.desc("3D buildings").checked(false)), 30_000))
                    captureToggle("buildings-2d")
                }
                check(camera() == before) { "3D switch touches reached map gestures" }
            }
            val reverse = if (direction == Direction.LEFT) Direction.RIGHT else Direction.DOWN
            for ((leg, dir) in listOf("out" to direction, "back" to reverse)) {
                for (block in 0 until 4) {
                    phase("z${zoom.toInt()}-$leg-$block", leg == "back") {
                        repeat(4) { map().swipe(dir, 0.8f, 8000) }
                        // Purpose: inject the same fast physical gesture on this non-scrollable map SurfaceView.
                        // Contract: UiAutomator2.4.1 fling uses swipeRect(reverse(dir),1,8000), then waits five seconds
                        // for a scroll event this custom map does not emit. Preserve its direction, distance and speed
                        // through the public swipe API; native camera receipts and all eight-second still checks remain.
                        // Verification: CI48828818146 records24 such timeouts (120s); rerun the complete tour on Actions.
                        map().swipe(Direction.reverse(dir), 1.0f, 8000)
                    }
                }
            }
        }
        phase("z12-return", true) { zoomTo(12.0) }
        phase("z19-revisit", true) { zoomTo(19.0) }
        phase("z12-finish", true) { zoomTo(12.0) }
        Log.i("coreci", "TOUR_DONE pid=$pid")
        sampleMainThread()
    }
}
