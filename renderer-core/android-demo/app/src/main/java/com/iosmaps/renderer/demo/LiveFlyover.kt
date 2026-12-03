package com.iosmaps.renderer.demo

import android.app.ActivityManager
import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.os.Handler
import android.os.HandlerThread
import android.os.SystemClock
import com.iosmaps.rea.flyover.AppleFlyoverSource
import com.iosmaps.rea.flyover.FlyoverRules
import com.iosmaps.rea.flyover.HwAtlasDecoder
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.PriorityQueue
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.PriorityBlockingQueue
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference
import kotlin.concurrent.thread
import kotlin.math.PI
import kotlin.math.atan
import kotlin.math.cos
import kotlin.math.floor
import kotlin.math.hypot
import kotlin.math.ln
import kotlin.math.max
import kotlin.math.sin
import kotlin.math.sinh
import kotlin.math.tan

/**
 * LiveFlyover — the test app's "Flyover" mode (bottom-row button "Flyover", MapActivity): the LIVE iOS Flyover
 * (photo-textured 3D buildings + vegetation splats) streamed straight from Apple for wherever the camera is, drawn inside
 * the app's own native map renderer (NativeGpuRenderer -> TileGpuRenderer::drawLive -> live_flyover.hpp).
 *
 * Why: user 2026-12-02 — "put Flyover on the test app too, I want to see how it looks on that smoother map", with three
 * separate buttons Map / 3D / Flyover. Before this, the 3D button only showed 8 prebaked Las Vegas tiles (FlyoverAssets).
 *
 * Reused as-is from the Google-map app (branch claude/hw-heic-decode da4181c): AppleFlyoverSource (Apple manifest +
 * signed tile URLs, 16 parallel HTTP/2 requests, disk cache, per-slice diagnostics, v1490 fallback), R3dCodec (R3D mesh +
 * splats decoder), FlyoverRules (box-updatable format rules). One local change in this copy: the 3.1 m north shift that
 * lines Apple's mesh up with GOOGLE's map is off here (northCorrM = 0) because this map is drawn from iOS's own tiles.
 *
 * Same rules the user approved on the Google-map branch (claude/5zer-splat-shading, 2026-12-01):
 *  - stand-ins at most 3 levels coarser while a tile loads ("only a slight blur"), never deeper;
 *  - one shared height datum for every tile (no steps between tiles), re-picked after the target moves DATUM_RELATCH_M;
 *  - a new tile fades in over FADE_MS on top of the level it replaces (clipped to its square);
 *  - stale queued loads are cancelled when the camera moves on; a download whose tile left the view is not decoded;
 *  - GPU uploads limited to UPLOAD_BUDGET_MS per frame, splat re-sorts to SORT_BUDGET_MS, GPU memory to GPU_BUDGET_MB
 *    (farthest tiles evicted first, never the view or its stand-ins).
 *
 * Threads: plan() is called on the UI thread for every published camera and hands off to the "flyover-plan" thread
 * (tile selection, loader priorities); LOADER_THREADS workers download + decode; glFrame()/glContextLost()/glReleaseAll()
 * run only on the GL thread (context loss also after it joined). The short stateLock owns plan/token transitions and
 * primitive-payload accounting, including GL claims. It never encloses IO, decode, GL calls or logging.
 *
 * Logs (auto-uploaded by DiagLog to imelog/iosmaps-renderer-perf, prefix "flyover"): per tile ok/empty/FAILED/skipped with
 * queue/fetch/decode/heic timings and per-slice fetch info; per-slice FAILED/SLICE-RECOVERED/GAP/empty-recheck lines from
 * AppleFlyoverSource; a frame summary every 2 s (wanted/ready/uploaded/drawn/stand-ins/empty/queue/GPU MB/uploads/sorts).
 *
 * Status of heap policies: source/concurrency review and syntax parsing only; no Android build or runtime test in this edit.
 *
 * TYPE 75 (iOS Flyover map data type 75; Claude, 2026-12-03, user: "put it in iosmaps-native-test gated by the switch from
 * our version to iOS"): when the bottom loader switch reads "iOS-style queue (experimental)" (resourceLoading = true), the
 * draw list and the fade follow what iOS 26 VectorKit (24B156) does for type 75, read from its code via REA/Ghidra:
 *  - stand-ins = md::FlyoverCompleteTileDataLogic::addFallbackData (0x1b744b330): for a missing tile, step k = 1..3 tries
 *    its children k levels down first (k <= 2; empty children skipped, every other child must be loaded), then its
 *    ancestor k levels up; last resort = a previously drawn related tile. "Current" keeps ancestors-only.
 *  - fade = FlyoverCompleteTileDataLogic::runBeforeLayoutAtVariableRate (0x1b7450f54, pseudocode L1605-1613):
 *    t = elapsed x 10 (whole fade 0.1 time units), new alpha = clamp(2t), replaced tile alpha = clamp(2 - 2t).
 *    UNVERIFIED: that iOS time unit is seconds; TESTAPP_IOS_FADE_MS (default 100) is live-tunable.
 *  - empty areas = RasterTileResourceDecoder::decode (0x1b723fb88: 4-byte answer -> empty marker) + createLayerData
 *    (0x1b7544958: caches tile->parent in an LRU) + FlyoverTileDataLogic (0x1b6fc0384: every frame drops pending requests
 *    at or below a cached tile). Here: a tile that comes back empty with no height-index cell under it
 *    (AppleFlyoverSource.subtreeEmpty) marks its subtree; queued/future requests inside it are dropped (TESTAPP_IOS_EMPTY_CACHE).
 *  - checked, no code needed: iOS enables type 75 only in hybrid engine modes built with the flyover flag
 *    (MapEngineConfiguration::createMode cases 8/9 -> BaseHybridMapEngineMode +0x288) = this app's "Flyover" button;
 *    World::World (0x1b6891edc) creates the type-75 requester with second-request flag +0x14 = 0 (one request type).
 * Evidence + journal: /mnt/HC_Volume_105518598/agent-work/projects/flyover-75-standalone/TYPE75_FINISH_JOURNAL.md.
 * Status: source edit only; built by GitHub Actions; on-device look/behaviour UNVERIFIED.
 */
class LiveFlyover(context: Context, private val requestRender: () -> Unit) {
    data class Key(val z: Int, val x: Int, val y: Int)

    /** GL-thread calls implemented by NativeGpuRenderer with its JNI natives. */
    interface Gl {
        /** Uploads one decoded tile; returns its id (throws on failure). */
        fun add(d: Decoded): Long
        fun remove(id: Long)
        fun bytes(id: Long): Long
        /** Draws; returns (tiles still waiting for a splat re-sort shl 32) or re-sorts done this frame. */
        fun draw(ids: LongArray, params: FloatArray, count: Int): Long
    }

    /** Purpose: own full-resolution decoded atlas planes until the existing GL claim releases them.
     * Invocation: loader publication -> NativeGpuRenderer.add. Contract: each part has either RGBA bytes or tight
     * hardware Y/UV buffers, never both. Color defaults reuse the approved BT.601-limited overlay path; native GLES
     * generates complete mip chains for both planes. No texture downsampling or geometry/LOD changes.
     * Verification: real-atlas GL regression and bridge parsing; phone hardware speed pending. */
    class Decoded(val key: Key, val centreLat: Double, val centreLon: Double, val ground: Double,
                  val meshes: Array<ByteArray>, val counts: IntArray, val atlases: Array<ByteArray>, val wh: IntArray,
                  val splats: ByteArray, val splatVerts: Int, val groups: FloatArray,
                  val yuv: Array<HwAtlasDecoder.Yuv?>) {
        val planesY = Array(yuv.size) { yuv[it]?.y }
        val planesUv = Array(yuv.size) { yuv[it]?.uv }
        val color = FloatArray(yuv.size * 11).also { out ->
            val mode = HW_COLOR_RANGE
            for (i in yuv.indices) yuv[i]?.let { image ->
                val (m, range) = HwAtlasDecoder.matrix(if (mode == 2) image.fullRange else mode == 1,
                    if (mode == 2) image.standard else 0)
                System.arraycopy(m, 0, out, i * 11, 9); System.arraycopy(range, 0, out, i * 11 + 9, 2)
            }
        }
        /** Exact primitive payload, not object/native heap size; computed once before publication. */
        val payloadBytes = meshes.sumOf { it.size.toLong() } + atlases.sumOf { it.size.toLong() } + splats.size.toLong() +
            yuv.sumOf { if (it == null) 0L else it.y.capacity().toLong() + it.uv.capacity() } +
            4L * (counts.size.toLong() + wh.size.toLong() + groups.size.toLong() + color.size.toLong())
    }

    /** The renderer camera (same values as NativeGpuRenderer.Scene): world units (4096 = whole world, y down), px/unit. */
    class Cam(val x: Double, val y: Double, val unit: Double, val pitch: Float, val bearing: Float, val w: Int, val h: Int)

    private val source = AppleFlyoverSource(context.cacheDir, 0.0) { DiagLog.log("flyover $it") }
    private val planThread = HandlerThread("flyover-plan").apply { start() }
    private val planner = Handler(planThread.looper)
    /** One immutable publication prevents workers/GL from mixing lists, priorities and lifecycle generations. */
    private class PlanSnapshot(val wanted: List<Key>, val standIns: List<Key>, val prefetch: List<Key>,
                               val tiers: Map<Key, Int>, val ranks: Map<Key, Int>, val cam: Cam?, val id: Long,
                               val epoch: Long, val active: Boolean)
    /** A UI camera's lifecycle receipt; pending and already-planning cameras both survive a valid context reset. */
    private class CameraRequest(val cam: Cam, val epoch: Long)
    private val stateLock = Object()
    private val pendingCam = AtomicReference<CameraRequest?>(null)
    private var latestCam: CameraRequest? = null   // stateLock; includes a camera already being planned during context loss
    @Volatile private var snapshot = PlanSnapshot(emptyList(), emptyList(), emptyList(), emptyMap(), emptyMap(), null, 0, 0, false)
    @Volatile private var closed = false
    @Volatile private var resourceLoading = false
    @Volatile private var hardwareUploadBroken = false
    private var resourcePlan: PlanSnapshot? = null // stateLock; avoids rebuilding demand on steady GL frames
    private var resourcePressure = false
    private var resourceClosed = false

    /** Purpose: choose Current FIFO or the recovered resource-queue subset for the A/B trial.
     * Invocation: NativeMapView from the bottom loader switch. Contract: preserve camera/GPU/
     * decoded tiles/epochs; already running jobs finish in their captured mode. Planner updates
     * waiting demand; active HTTP reprioritization is not implemented. Verification: host queue
     * tests/source parsing; Android switch path unbuilt. */
    fun setResourceLoading(enabled: Boolean) {
        resourceLoading = enabled
        planner.post {
            synchronized(stateLock) { if (!closed) updateResourcePrioritiesLocked() }
            DiagLog.log("flyover loader selected=${if (enabled) "ios-style-queue" else "current"} activeJobsFinish=1")
            requestRender()
        }
    }

    /** Purpose: carry identical tile-selection demand down into individual height requests.
     * Invocation: state-locked publication/maintenance. Contract: positive descending priorities
     * encode our current tier/rank, not unrecovered native fallback precedence; optional pressure
     * work has no demand. Unchanged snapshot/pressure/lifecycle reuses prior demand, including
     * steady GL frames. No IO/GL or tile arrays in queue metadata. Verification: host tests,
     * source review/parsing; Android pending. */
    private fun updateResourcePrioritiesLocked() {
        val p = snapshot
        if (resourcePlan === p && resourcePressure == memoryPressure && resourceClosed == closed) return
        resourcePlan = p; resourcePressure = memoryPressure; resourceClosed = closed
        val band = p.tiers.size.toLong() + 1L
        val priorities = HashMap<String, Int>()
        if (p.active && !closed) for ((k, tier) in p.tiers) {
            if (memoryPressure && retentionTier(k, p) >= 2) continue
            priorities["${k.z}/${k.x}/${k.y}"] = (Int.MAX_VALUE.toLong() - tier * band - (p.ranks[k] ?: 0))
                .coerceIn(1L, Int.MAX_VALUE.toLong()).toInt()
        }
        source.updateResourcePriorities(priorities)
    }

    private val memoryManager = context.applicationContext.getSystemService(ActivityManager::class.java)
    @Volatile private var memoryPressure = false
    private var recoverySince = -1L // stateLock; continuous healthy samples, reset on every low sample
    private var pressureWatchScheduled = false // planner thread only
    @Volatile private var lastCameraChangeAt = 0L
    private data class RenderTrace(val planId: Long, val at: Long, val drawn: List<Key>)
    @Volatile private var renderTrace: RenderTrace? = null // keys only; never holds GPU/decoded payloads
    private var lastTileTraceAt = 0L // planner thread only

    /** Purpose: apply extra reclamation only during measured Java/system memory pressure.
     *  Invocation: planner while Flyover is active, including when its camera is stationary.
     *  Contract: system query runs outside stateLock and never on UI/GL. Low samples enter immediately;
     *  recovery requires continuous healthy samples with headroom hysteresis. Off/shutdown stop polling.
     *  Existing limits remain normal defaults; no texture, geometry, selection or fade quality changes.
     *  Verification: PSI syntax check and source ownership review; physical-phone behavior untested. */
    private val pressureWatch = object : Runnable {
        override fun run() {
            pressureWatchScheduled = false
            if (closed || !snapshot.active) return
            val info = ActivityManager.MemoryInfo()
            val sampled = try {
                memoryManager?.getMemoryInfo(info)
                memoryManager != null
            } catch (e: RuntimeException) {
                DiagLog.log("flyover pressure sample FAILED ${e.javaClass.simpleName}")
                false
            }
            val headroom = javaHeadroom(); val reserve = HEAP_RESERVE_BYTES
            val low = (reserve > 0 && headroom < reserve) ||
                (sampled && (info.lowMemory || info.availMem <= info.threshold))
            val healthy = (reserve == 0L || headroom >= reserve + reserve / 4) && sampled &&
                !info.lowMemory && info.availMem > info.threshold + info.threshold / 4
            var changed = false
            synchronized(stateLock) {
                if (closed || !snapshot.active) return
                if (low) {
                    changed = !memoryPressure
                    memoryPressure = true; recoverySince = -1L
                } else if (memoryPressure && healthy) {
                    val now = SystemClock.uptimeMillis()
                    if (recoverySince < 0) recoverySince = now
                    if (now - recoverySince >= PRESSURE_RECOVERY_MS) {
                        memoryPressure = false; recoverySince = -1L; changed = true
                    }
                } else recoverySince = -1L
                if (changed) capacityVersion++
                if (memoryPressure || changed) {
                    maintainLocked(); requestMissingLocked(); stateLock.notifyAll()
                }
            }
            if (changed) {
                DiagLog.log("flyover pressure active=$memoryPressure javaHeadroomBytes=$headroom systemSampled=$sampled systemAvailableBytes=${info.availMem} systemThresholdBytes=${info.threshold}")
            }
            logTileTrace()
            // A loader can enter pressure between samples; wake GL for that entry too, even on a still camera.
            if (changed || memoryPressure) requestRender()
            if (!closed && snapshot.active) {
                pressureWatchScheduled = true
                planner.postDelayed(this, PRESSURE_SAMPLE_MS)
            }
        }
    }

    init { FlyoverRules.refreshOnce(context.filesDir) { DiagLog.log("flyover rules: $it") } }

    // ---------------- planning (UI thread -> flyover-plan thread) ----------------
    /** Latest camera wins. UI activation captures the epoch; an old planner callback cannot reactivate after off. */
    fun plan(cam: Cam) {
        if (cam.w <= 0 || cam.h <= 0) return
        synchronized(stateLock) {
            if (closed) return
            val prior = latestCam?.cam
            if (prior == null || prior.x != cam.x || prior.y != cam.y || prior.unit != cam.unit ||
                prior.pitch != cam.pitch || prior.bearing != cam.bearing || prior.w != cam.w || prior.h != cam.h)
                lastCameraChangeAt = SystemClock.uptimeMillis()
            submitCameraLocked(cam, snapshot.epoch)
        }
    }

    /** Enqueue camera-only work under stateLock; callbacks verify their captured epoch again at publication. */
    private fun submitCameraLocked(cam: Cam, epoch: Long) {
        latestCam = CameraRequest(cam, epoch)
        if (pendingCam.getAndSet(CameraRequest(cam, epoch)) == null) planner.post {
            val c = pendingCam.getAndSet(null) ?: return@post
            runCatching { doPlan(c.cam, c.epoch) }.onFailure { DiagLog.log("flyover plan FAILED ${it.javaClass.simpleName}: ${it.message}") }
        }
    }

    private var lastPlanLog = 0L
    /** Purpose: publish selection and start one pressure observer for an active Flyover scene.
     *  Invocation: coalesced camera callback. Contract: planner owns observer scheduling; selection performs no IO/GL.
     *  Verification: source parsing/ownership review; device operation remains untested. */
    private fun doPlan(cam: Cam, epoch: Long) {
        if (closed || snapshot.epoch != epoch) return
        val keys = selectTiles(cam)
        val anc = LinkedHashSet<Key>()
        for (k in keys) { var a = k; repeat(STANDIN_LEVELS) { if (a.z > 13) { a = parentOf(a); anc.add(a) } } }
        anc.removeAll(keys.toSet())
        // OFF-SCREEN PREFETCH (user 2026-12-02: "load WAY more out into the distance off screen, too many blank spaces when
        // I scroll"). The same screen-size quadtree run on a widened view (frustum x TESTAPP_PREFETCH_EXPAND, live) picks the
        // tiles just past every screen edge and further into the distance, at the level the view will want once they scroll
        // in. They load after the view and its stand-ins (tier 2, nearest the centre first), at most TESTAPP_PREFETCH_TILES.
        // Fallback: EXPAND <= 1 or TILES = 0 switches it off (the old view-only behaviour).
        val expand = PREFETCH_EXPAND; val preMax = PREFETCH_TILES
        val pre: List<Key> = if (expand > 1.0 && preMax > 0) {
            val skip = HashSet<Key>(keys); skip.addAll(anc)
            // COARSE RING (phone log 2026-12-02 ~20:5x: 96 same-detail ring tiles never loaded, prefetchReady 1-12, because the
            // view itself saturated the 6 loaders; GPU full at ~397/400 MB). Splitting stops at REFINE_PX x PREFETCH_COARSE, so
            // the ring is ~2 levels coarser: few tiles covering far more ground, and they act as stand-ins when scrolled to.
            selectTiles(cam, expand, MAX_TILES + preMax, (START_RADIUS * expand).toInt().coerceAtLeast(START_RADIUS), REFINE_PX * PREFETCH_COARSE)
                .filter { it !in skip }
                .sortedBy { k -> val s = 4096.0 / (1 shl k.z); hypot((k.x + 0.5) * s - cam.x, (k.y + 0.5) * s - cam.y) / s }
                .take(preMax)
        } else emptyList()
        // Priorities: the STANDIN_FIRST coarsest stand-ins first, then the view (nearest the screen centre first), then the
        // remaining stand-ins (coarsest first). Why (phone log 2026-12-03, session 08f1fba): stand-ins waited a median 6.5 s
        // behind every view tile, leaving 14-30 holes on a fresh area; a few coarse tiles cover most of the screen at once.
        // Both loader switch positions read this order. Live key TESTAPP_STANDIN_FIRST (8; 0 = the old view-first order).
        val tiers = HashMap<Key, Int>(); val ranks = HashMap<Key, Int>()
        val cx = cam.x; val cy = cam.y
        val ancOrder = anc.sortedBy { it.z }
        val lead = STANDIN_FIRST.coerceAtMost(ancOrder.size)
        ancOrder.take(lead).forEachIndexed { i, k -> tiers[k] = 0; ranks[k] = i }
        keys.sortedBy { k -> val s = 4096.0 / (1 shl k.z); hypot((k.x + 0.5) * s - cx, (k.y + 0.5) * s - cy) / s }
            .forEachIndexed { i, k -> tiers[k] = 0; ranks[k] = lead + i }
        ancOrder.drop(lead).forEachIndexed { i, k -> tiers[k] = 1; ranks[k] = i }
        // Ring loads right after the stand-ins (tier 1, ranked after them), so it no longer waits behind the whole view.
        pre.forEachIndexed { i, k -> tiers[k] = 1; ranks[k] = anc.size + i }
        synchronized(stateLock) {
            if (closed || snapshot.epoch != epoch) return
            val old = snapshot
            snapshot = PlanSnapshot(keys.toList(), anc.toList(), pre.toList(), tiers.toMap(), ranks.toMap(), cam, old.id + 1, epoch, true)
            // Policy-off retention can reuse a previously staged tile after off/on, but never a late worker result.
            if (!PRUNE_DECODED) for (k in tiers.keys) {
                val r = state[k] as? Ready ?: continue
                if (r.job.epoch != epoch) state[k] = Ready(Job(k, seq++, epoch, SystemClock.uptimeMillis()), r.data)
            }
            if (old.cam?.x != cam.x || old.cam?.y != cam.y || old.tiers != tiers) capacityVersion++
            val pending = ArrayList<Job>(); queue.drainTo(pending)
            for (job in pending) {
                if (job.k in tiers && job.epoch == epoch && state[job.k] === job) queue.offer(job)
                else { forgetJobLocked(job); droppedSinceLog.incrementAndGet() }
            }
            maintainLocked()
            requestMissingLocked()
            stateLock.notifyAll()
        }
        val now = SystemClock.uptimeMillis()
        if (now - lastPlanLog > 2000) {
            lastPlanLog = now
            val byZ = keys.groupingBy { it.z }.eachCount().toSortedMap().entries.joinToString(",") { "z${it.key}:${it.value}" }
            DiagLog.log("flyover plan tiles=${keys.size} [$byZ] standIns=${anc.size} standInFirst=$lead prefetch=${pre.size} expand=$expand pitchDeg=${Math.round(Math.toDegrees(cam.pitch.toDouble()))} " +
                "unit=${"%.1f".format(cam.unit)} view=${cam.w}x${cam.h}")
        }
        if (!pressureWatchScheduled) {
            pressureWatchScheduled = true
            planner.post(pressureWatch)
        }
        requestRender()
    }

    /** Camera matrix = TileGpuRenderer::buildCamera (perspective 30 deg * translate(0,0,-D) * rotateX(-pitch)), column-major,
     *  flat px (origin screen centre, x right, y up, z to the viewer) -> clip. Keep in sync with tile_gpu_renderer.hpp. */
    private fun camera(cam: Cam): DoubleArray {
        val half = Math.toRadians(FOV_DEG / 2); val tf = 1.0 / tan(half)
        val d = cam.h * 0.5 / tan(half); val aspect = cam.w.toDouble() / cam.h; val n = d * 0.02; val f = d * 12.0
        val p = doubleArrayOf(tf / aspect, 0.0, 0.0, 0.0, 0.0, tf, 0.0, 0.0, 0.0, 0.0, (f + n) / (n - f), -1.0, 0.0, 0.0, 2 * f * n / (n - f), 0.0)
        val c = cos(cam.pitch.toDouble()); val s = sin(cam.pitch.toDouble())
        val t = doubleArrayOf(1.0, 0.0, 0.0, 0.0, 0.0, c, -s, 0.0, 0.0, s, c, 0.0, 0.0, 0.0, -d, 1.0)
        val cb = cos(cam.bearing.toDouble()); val sb = sin(cam.bearing.toDouble())
        val rz = doubleArrayOf(cb, sb, 0.0, 0.0, -sb, cb, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0)   // rotateZ(bearing)
        fun mul(a: DoubleArray, b: DoubleArray): DoubleArray {
            val o = DoubleArray(16)
            for (col in 0 until 4) for (row in 0 until 4) { var sum = 0.0; for (k in 0 until 4) sum += a[k * 4 + row] * b[col * 4 + k]; o[col * 4 + row] = sum }
            return o
        }
        return mul(p, mul(t, rz))
    }

    /**
     * Screen-size quadtree over z13..MAX_Z (same rule as FlyoverTileOverlay.selectTiles on the Google-map branch): start from
     * the z13 tiles around the camera target, drop tiles fully outside the view (ground AND a ROOF_M box against the clip
     * planes), split a tile while it reaches the near plane or spans more than REFINE_PX on screen, biggest first, up to
     * MAX_TILES.
     */
    private fun selectTiles(cam: Cam, expand: Double = 1.0, maxTiles: Int = MAX_TILES, radius: Int = START_RADIUS, refinePx: Double = REFINE_PX): List<Key> {
        val m = camera(cam)
        val near = cam.h * 0.5 / tan(Math.toRadians(FOV_DEG / 2)) * 0.02
        val pts = Array(8) { DoubleArray(4) }
        fun measure(k: Key): Double {
            val s = 4096.0 / (1 shl k.z)
            val wx0 = k.x * s; val wy0 = k.y * s
            var dx0 = wx0 - cam.x; dx0 -= 4096.0 * Math.rint(dx0 / 4096.0)
            val lat = latOfWorldY(wy0 + s / 2)
            val ppm = cam.unit / metresPerUnit(lat)
            var j = 0
            for (hh in doubleArrayOf(0.0, ROOF_M * ppm)) for (ex in doubleArrayOf(dx0, dx0 + s)) for (wy in doubleArrayOf(wy0, wy0 + s)) {
                val x = ex * cam.unit; val y = -(wy - cam.y) * cam.unit
                for (r in 0 until 4) pts[j][r] = m[r] * x + m[4 + r] * y + m[8 + r] * hh + m[12 + r]
                j++
            }
            if (pts.all { it[0] < -it[3] * expand } || pts.all { it[0] > it[3] * expand } || pts.all { it[1] < -it[3] * expand } ||
                pts.all { it[1] > it[3] * expand } || pts.all { it[3] < near }) return -1.0
            if (pts.any { it[3] < near }) return Double.POSITIVE_INFINITY
            var span = 0.0
            for (p in 0 until 4) for (q in p + 1 until 4) {
                val ddx = (pts[p][0] / pts[p][3] - pts[q][0] / pts[q][3]) * cam.w / 2
                val ddy = (pts[p][1] / pts[p][3] - pts[q][1] / pts[q][3]) * cam.h / 2
                span = max(span, hypot(ddx, ddy))
            }
            return span
        }
        val n13 = 1 shl 13
        val cx = floor(cam.x * 2).toInt(); val cy = floor(cam.y * 2).toInt().coerceIn(0, n13 - 1)
        val todo = PriorityQueue<Pair<Double, Key>>(compareByDescending { it.first })
        for (x in cx - radius..cx + radius) for (y in cy - radius..cy + radius) {
            if (y < 0 || y >= n13) continue
            val k = Key(13, ((x % n13) + n13) % n13, y); val sp = measure(k); if (sp >= 0) todo.add(sp to k)
        }
        val out = ArrayList<Key>()
        var count = todo.size
        while (todo.isNotEmpty()) {
            val (sp, k) = todo.poll()!!
            if (k.z >= MAX_Z || sp <= refinePx || count + 3 > maxTiles) { out.add(k); continue }
            count--
            for (dx in 0..1) for (dy in 0..1) {
                val ch = Key(k.z + 1, k.x * 2 + dx, k.y * 2 + dy); val cs = measure(ch)
                if (cs >= 0) { todo.add(cs to ch); count++ }
            }
        }
        return out
    }

    // ---------------- loading (worker threads) ----------------
    /** Purpose: retain a coherent timestamped pipeline stage for automatic tile diagnosis.
     * Invocation: loader/GL stage boundaries. Contract: immutable metadata only, no payload ownership or scheduling.
     * Verification: syntax and host stage/snapshot checks; real-device trace delivery pending. */
    private data class Progress(val phase: String, val at: Long)
    /** Unique request identity survives camera changes while interested; retry/progress fields never retain arrays. */
    private class Job(val k: Key, val seq: Long, val epoch: Long, val requested: Long) {
        @Volatile var progress = Progress("queued", requested)
        var retryVersion = -1L
        var requiredBytes = 0L
        var heapNeeded = 0L
        var heapRetry = false
    }
    /** Staged token/payload pair; a GL claim transfers the same charged payload without a second array copy. */
    private class Ready(val job: Job, val data: Decoded)
    /** A GL claim owns no arrays itself. Its bytes stay charged until gl.add's local owner leaves its finally. */
    private class Uploading(val job: Job, val bytes: Long)
    private var seq = 0L
    private val queue = PriorityBlockingQueue<Job>(64) { a, b ->
        val p = snapshot
        val ta = p.tiers[a.k] ?: 3; val tb = p.tiers[b.k] ?: 3
        if (ta != tb) ta - tb else {
            val ra = p.ranks[a.k] ?: Int.MAX_VALUE; val rb = p.ranks[b.k] ?: Int.MAX_VALUE
            if (ra != rb) ra.compareTo(rb) else b.seq.compareTo(a.seq)
        }
    }
    /** Per tile: exact Job | Ready | Uploading | EMPTY | UPLOADED. All mutations hold stateLock. */
    private val state = ConcurrentHashMap<Key, Any>()
    private val requestedAt = ConcurrentHashMap<Key, Long>()
    private val droppedSinceLog = AtomicLong()
    private var heldBytes = 0L; private var heldPeak = 0L; private var capacityVersion = 0L
    private var loadsActive = 0; private var loadsPeak = 0; private var admissionWaiters = 0
    private val activeJobs = HashMap<Long, Job>() // stateLock; at most LOADER_THREADS metadata owners, including finalization
    private var observedBudget = -1L
    @Volatile private var gpuHasCapacity = true   // GL publishes; loaders never inspect glTiles
    private val sourceActive = AtomicLong(); private val rgbaActive = AtomicLong()
    private val sourceHeld = AtomicLong(); private val rgbaBuilding = AtomicLong()
    private val dropStale = AtomicLong(); private val dropStaleBytes = AtomicLong()
    private val dropBudget = AtomicLong(); private val dropBudgetBytes = AtomicLong()
    private val rejectLate = AtomicLong(); private val rejectLateBytes = AtomicLong()
    private val rejectOversize = AtomicLong(); private val rejectOversizeBytes = AtomicLong()
    private val heapGateBlocks = AtomicLong()

    /** Type 75 (switch = iOS-style queue): tiles with no Flyover data anywhere below them -> last-use time (LRU), like iOS
     *  FlyoverLayerDataSource's Cache<QuadTile,QuadTile,LRUPolicy> at +0x250. Written under stateLock; GL reads only. */
    private val emptySubtree = ConcurrentHashMap<Key, Long>()
    private val prunedEmpty = AtomicLong()

    /** True when k or an ancestor (down to z13) is a known-empty subtree; touch refreshes its LRU time like iOS's hit. */
    private fun underEmptySubtree(k: Key, touch: Boolean): Boolean {
        var a = k
        while (true) {
            if (emptySubtree.containsKey(a)) { if (touch) emptySubtree[a] = SystemClock.uptimeMillis(); return true }
            if (a.z <= 13) return false
            a = parentOf(a)
        }
    }

    /** iOS FlyoverTileDataLogic 0x1b6fc0384: drop waiting (never running) requests inside a known-empty subtree. */
    private fun pruneEmptyPendingLocked() {
        if (!resourceLoading || emptySubtree.isEmpty()) return
        for (job in queue.toList()) if (underEmptySubtree(job.k, true)) {
            queue.remove(job); forgetJobLocked(job); prunedEmpty.incrementAndGet()
        }
    }

    /** Record an empty subtree (bounded LRU, cap 0 = off) and prune at once. */
    private fun markEmptySubtreeLocked(k: Key) {
        val cap = IOS_EMPTY_CACHE
        if (cap <= 0) return
        emptySubtree[k] = SystemClock.uptimeMillis()
        while (emptySubtree.size > cap) {
            val oldest = emptySubtree.entries.minByOrNull { it.value } ?: break
            emptySubtree.remove(oldest.key, oldest.value)
        }
        pruneEmptyPendingLocked()
    }

    /** Cancel only this token, including its timestamp; stale completions cannot remove a replacement request. */
    private fun forgetJobLocked(job: Job) {
        if (state.remove(job.k, job)) requestedAt.remove(job.k)
    }

    /** Queue only missing members of the complete latest plan; Uploading/Ready also count as owned. */
    private fun requestMissingLocked() {
        if (!snapshot.active || closed) return
        for (k in snapshot.tiers.keys) if (!state.containsKey(k)) requestLocked(k)
    }

    /** New token + timestamp are installed atomically with the queue entry; optional retries own no payload. */
    private fun requestLocked(k: Key, bytes: Long = 0L, retry: Boolean = false, heapNeeded: Long = 0L) {
        if (closed || !snapshot.active || k !in snapshot.tiers || state.containsKey(k)) return
        if (resourceLoading && underEmptySubtree(k, true)) return   // type 75: nothing can exist inside a known-empty subtree
        val job = Job(k, seq++, snapshot.epoch, SystemClock.uptimeMillis())
        job.requiredBytes = bytes; job.heapNeeded = heapNeeded; if (retry) job.retryVersion = capacityVersion
        state[k] = job; requestedAt[k] = job.requested; queue.offer(job)
    }

    /** Wrapped world distance compares all zooms in the same units; ring then stand-ins then wanted lose first. */
    private fun distance(k: Key, p: PlanSnapshot): Double {
        val cam = p.cam ?: return 0.0
        val s = 4096.0 / (1 shl k.z)
        var dx = (k.x + 0.5) * s - cam.x; dx -= 4096.0 * Math.rint(dx / 4096.0)
        return hypot(dx, (k.y + 0.5) * s - cam.y)
    }

    /** Reclamation order is independent of loader tiers (the coarse ring shares a loader tier with stand-ins). */
    private fun retentionTier(k: Key, p: PlanSnapshot): Int = when {
        k !in p.tiers -> 3
        k in p.wanted -> 0
        k in p.standIns -> 1
        else -> 2
    }

    /** True when a is less useful; far wanted tiles are eligible too, so no class can bypass the hard cap. */
    private fun worse(a: Key, b: Key): Boolean {
        val p = snapshot; val ta = retentionTier(a, p); val tb = retentionTier(b, p)
        return if (ta != tb) ta > tb else distance(a, p) > distance(b, p)
    }

    /** Release staged ownership only (never a GL claim); retries wait for capacity change instead of decode/drop loops. */
    private fun dropReadyLocked(k: Key, r: Ready, stale: Boolean) {
        if (!state.remove(k, r)) return
        heldBytes -= r.data.payloadBytes
        if (stale) { dropStale.incrementAndGet(); dropStaleBytes.addAndGet(r.data.payloadBytes) }
        else { dropBudget.incrementAndGet(); dropBudgetBytes.addAndGet(r.data.payloadBytes); requestLocked(k, r.data.payloadBytes, true) }
    }

    /** Purpose: reclaim staged optional data under pressure without removing wanted tiles or stand-ins.
     *  Invocation: plan, pressure sample, frame and publication under stateLock.
     *  Contract: uploading arrays remain charged/untouched; existing normal accounting limits are preserved.
     *  Verification: source ownership review and parsing; phone pressure test pending. */
    private fun maintainLocked() {
        updateResourcePrioritiesLocked()
        pruneEmptyPendingLocked()
        for ((k, v) in state) {
            if (memoryPressure && v is Ready && retentionTier(k, snapshot) >= 2) dropReadyLocked(k, v, true)
            if (PRUNE_DECODED && v is Ready && (k !in snapshot.tiers || v.job.epoch != snapshot.epoch)) dropReadyLocked(k, v, true)
            if (PRUNE_METADATA && k !in snapshot.tiers && v === EMPTY) state.remove(k, v)
        }
        if (PRUNE_METADATA) for (k in requestedAt.keys) if (state[k] !is Job) requestedAt.remove(k)
        val cap = DECODED_BUDGET_BYTES
        while (cap > 0 && heldBytes > cap) {
            var victim: Map.Entry<Key, Any>? = null
            for (e in state.entries) if (e.value is Ready && (victim == null || worse(e.key, victim.key))) victim = e
            val e = victim ?: break   // only GL locals left: stop admissions until they finalize
            dropReadyLocked(e.key, e.value as Ready, false)
        }
    }

    /** Exact token + lifecycle gate; optional stale-interest policy never disables lifecycle correctness. */
    private fun ownsLocked(job: Job): Boolean = !closed && snapshot.active && snapshot.epoch == job.epoch && state[job.k] === job

    /** Purpose: stop optional in-flight expansion under pressure, retaining visible/stand-in work.
     *  Invocation: source cancellation checks and before bitmap expansion. Contract: exact lifecycle token still required.
     *  Verification: call-chain/source review; runtime cancellation not exercised. */
    private fun interested(job: Job): Boolean = synchronized(stateLock) {
        ownsLocked(job) && (!PRUNE_DECODED || job.k in snapshot.tiers) &&
            (!memoryPressure || retentionTier(job.k, snapshot) < 2)
    }

    /** Purpose: publish full-quality tiles without retaining optional results during pressure.
     *  Invocation: loader completion under stateLock. Contract: no waits with decoded arrays; normal cap unchanged.
     *  Verification: source review/parse; real-device memory behavior pending. */
    private fun publishLocked(job: Job, d: Decoded): Boolean {
        maintainLocked()
        if (!ownsLocked(job) || (PRUNE_DECODED && job.k !in snapshot.tiers) ||
            (memoryPressure && retentionTier(job.k, snapshot) >= 2)) {
            rejectLate.incrementAndGet(); rejectLateBytes.addAndGet(d.payloadBytes); forgetJobLocked(job); return false
        }
        val cap = DECODED_BUDGET_BYTES
        if (cap > 0 && d.payloadBytes > cap) {
            rejectOversize.incrementAndGet(); rejectOversizeBytes.addAndGet(d.payloadBytes)
            forgetJobLocked(job); requestLocked(job.k, d.payloadBytes, true); return false
        }
        while (cap > 0 && heldBytes + d.payloadBytes > cap) {
            var victim: Map.Entry<Key, Any>? = null
            for (e in state.entries) if (e.value is Ready && worse(e.key, job.k) && (victim == null || worse(e.key, victim.key))) victim = e
            val e = victim ?: break
            dropReadyLocked(e.key, e.value as Ready, false)
        }
        if (cap > 0 && heldBytes + d.payloadBytes > cap) {
            dropBudget.incrementAndGet(); dropBudgetBytes.addAndGet(d.payloadBytes)
            forgetJobLocked(job); requestLocked(job.k, d.payloadBytes, true); return false
        }
        job.progress = Progress("ready", SystemClock.uptimeMillis())
        state[job.k] = Ready(job, d); requestedAt.remove(job.k)
        heldBytes += d.payloadBytes; heldPeak = maxOf(heldPeak, heldBytes)
        return true
    }

    /** Purpose: pause optional preloading and serialize remaining loads only while pressure is active.
     *  Invocation: each loader asks for its next job. Contract: normal ACTIVE_LOADS restored automatically;
     *  timed condition waits observe recovery without camera movement; UI/GL never wait here.
     *  Verification: admission/cancellation source review and parsing; runtime pressure test pending. */
    private fun nextJob(): Job? = synchronized(stateLock) {
        while (!closed) {
            val cap = DECODED_BUDGET_BYTES; val headroom = javaHeadroom(); val reserve = HEAP_RESERVE_BYTES
            if (observedBudget != cap) { observedBudget = cap; capacityVersion++ }
            var best: Job? = null
            if (loadsActive < (if (memoryPressure) 1 else ACTIVE_LOADS)) for (job in queue) {
                if (!ownsLocked(job) || job.k !in snapshot.tiers) continue
                if (memoryPressure && retentionTier(job.k, snapshot) >= 2) continue
                // Wanted/stand-in work may displace a less useful Ready at publication, even when staging is full.
                if (cap > 0 && job.requiredBytes > cap) continue
                if (job.retryVersion == capacityVersion && job.requiredBytes > 0) continue
                if (PREFETCH_BACKPRESSURE && retentionTier(job.k, snapshot) == 2 && (!gpuHasCapacity || (cap > 0 && heldBytes + job.requiredBytes >= cap))) continue
                if (reserve > 0 && headroom < reserve + job.heapNeeded) { heapGateBlocks.incrementAndGet(); continue }
                if (best == null || queue.comparator().compare(job, best) < 0) best = job
            }
            val job = best
            if (job != null) {
                queue.remove(job); requestedAt.remove(job.k)
                job.progress = Progress("source", SystemClock.uptimeMillis())
                activeJobs[job.seq] = job
                loadsActive++; loadsPeak = maxOf(loadsPeak, loadsActive)
                return@synchronized job
            }
            admissionWaiters++
            try { stateLock.wait(ADMISSION_RECHECK_MS) } finally { admissionWaiters-- }
        }
        null
    }

    private val workers = List(LOADER_THREADS) { i ->
        thread(name = "flyover-load-$i", isDaemon = true) {
            // Download + decode below the GL/UI threads (same live switch as the Google app, LOADER_BG_PRIORITY, 0 = normal).
            if (com.iosmaps.rea.flyover.FlyoverRules.int("LOADER_BG_PRIORITY", 1) == 1)
                android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_BACKGROUND)
            try {
                while (!closed) {
                    val job = nextJob() ?: break
                    try { load(job) } finally {
                        // load's stack (source tile/bitmap/converted arrays) is gone before a slot can be reused.
                        synchronized(stateLock) {
                            activeJobs.remove(job.seq)
                            loadsActive--
                            if (job.heapRetry) {
                                forgetJobLocked(job)
                                if (snapshot.epoch == job.epoch) requestLocked(job.k, heapNeeded = job.heapNeeded)
                            }
                            stateLock.notifyAll()
                        }
                    }
                }
            } catch (_: InterruptedException) {}
        }
    }

    /** Purpose: retain one active slot across fetching/decoding while labeling A/B ownership.
     * Invocation: loader workers. Contract: capture policy once; existing exact job/epoch governs
     * every exit/publication. Reuse buffer-only hardware decode, copying full-resolution Y/UV to GLES;
     * unavailable/failed hardware keeps the existing full-quality RGBA fallback. Surface mode is never called.
     * Priority changes only resource admission; pressure remains retryable.
     * Verification: host queue tests/source parse; Android unbuilt. */
    private fun load(job: Job) {
        val k = job.k
        val resourceMode = resourceLoading
        val p = snapshot
        val priority = if (resourceMode) (Int.MAX_VALUE.toLong() - (p.tiers[k] ?: 3) * (p.tiers.size.toLong() + 1L) -
            (p.ranks[k] ?: 0)).coerceIn(1L, Int.MAX_VALUE.toLong()).toInt() else null
        val t0 = SystemClock.uptimeMillis()
        val queueMs = t0 - job.requested
        var phase = "source-fetch-mesh"; var tileBytes = 0L; var building = 0L
        try {
            sourceActive.incrementAndGet()
            val t = try { source.loadTile(k.z, k.x, k.y, priority,
                onStage = { job.progress = Progress(it, SystemClock.uptimeMillis()) }) { interested(job) }
            } finally { sourceActive.decrementAndGet() }
            if (t == null) {
                val accepted = synchronized(stateLock) {
                    if (ownsLocked(job) && k in snapshot.tiers) { state[k] = EMPTY; requestedAt.remove(k); true }
                    else { forgetJobLocked(job); false }
                }
                if (accepted && resourceMode && runCatching { source.subtreeEmpty(k.z, k.x, k.y) }.getOrDefault(false))
                    synchronized(stateLock) { if (!closed) markEmptySubtreeLocked(k) }
                if (accepted) DiagLog.log("flyover tile ${k.z}/${k.x}/${k.y} empty loader=${if (resourceMode) "ios-style-queue" else "current"} (no layer has data)")
                requestRender(); return
            }
            tileBytes = t.parts.sumOf { 4L * it.verts.size + it.heic.size } + t.splats.size.toLong() + 4L * t.splatGroups.size
            sourceHeld.addAndGet(tileBytes)
            if (!interested(job)) { rejectLate.incrementAndGet(); return }
            phase = "rgba"; rgbaActive.incrementAndGet()
            job.progress = Progress("rgba", SystemClock.uptimeMillis())
            val th = SystemClock.uptimeMillis()
            val meshes = ArrayList<ByteArray>(); val counts = ArrayList<Int>(); val atlases = ArrayList<ByteArray>(); val wh = ArrayList<Int>()
            val yuv = ArrayList<HwAtlasDecoder.Yuv?>()
            var hwCount = 0; var swCount = 0; var hwMs = 0.0; var hwWaitMs = 0.0; var hwOpenMs = 0.0; var hwCopyMs = 0.0
            var atlasInfo = ""
            for (p in t.parts) {
                if (!interested(job)) { rejectLate.incrementAndGet(); rejectLateBytes.addAndGet(building); return }
                job.progress = Progress("atlas-hw", SystemClock.uptimeMillis())
                val hw = if (HW_ATLAS && !hardwareUploadBroken) try {
                    HwAtlasDecoder.decode(p.heic, HW_DECODERS, 1, HW_POOL_MAX, surface = false)
                } catch (e: RuntimeException) {
                    DiagLog.log("flyover atlas hardware parse FAILED ${e.javaClass.simpleName}; using RGBA")
                    null
                } else null
                if (hw != null) {
                    require(hw.w > 0 && hw.h > 0 && hw.w.toLong() * hw.h <= Int.MAX_VALUE / 4L) { "invalid hardware atlas bounds" }
                    val bytes = hw.y.capacity().toLong() + hw.uv.capacity()
                    if (!interested(job)) { rejectLate.incrementAndGet(); return }
                    if (!heapAllows(job, bytes)) return
                    building += bytes; rgbaBuilding.addAndGet(bytes)
                    atlases.add(ByteArray(0)); wh.add(hw.w); wh.add(hw.h)
                    hwCount++; hwMs += hw.ms; hwWaitMs += hw.waitMs; hwOpenMs += hw.openMs; hwCopyMs += hw.copyMs
                    atlasInfo += "${hw.w}x${hw.h}:hw(${hw.codec}) "
                } else {
                job.progress = Progress("atlas-sw", SystemClock.uptimeMillis())
                // Bounds-only decode preserves full resolution while checking Long products before Java array allocation.
                val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
                BitmapFactory.decodeByteArray(p.heic, 0, p.heic.size, bounds)
                val pixels = bounds.outWidth.toLong() * bounds.outHeight.toLong()
                require(bounds.outWidth > 0 && bounds.outHeight > 0 && pixels in 1..(Int.MAX_VALUE / 4L)) { "invalid atlas bounds" }
                val expected = pixels * 4L
                if (!heapAllows(job, expected)) return
                val opts = BitmapFactory.Options().apply { inPreferredConfig = Bitmap.Config.ARGB_8888 }
                val bmp = BitmapFactory.decodeByteArray(p.heic, 0, p.heic.size, opts) ?: error("HEIC atlas decode failed (${p.heic.size} B)")
                val finallyOn = BITMAP_FINALLY
                val rgba: ByteArray
                try {
                    val actualPixels = bmp.width.toLong() * bmp.height.toLong()
                    require(bmp.width > 0 && bmp.height > 0 && actualPixels in 1..(Int.MAX_VALUE / 4L)) { "invalid RGBA size" }
                    val bytes = actualPixels * 4L
                    if (!interested(job)) { rejectLate.incrementAndGet(); return }
                    if (!heapAllows(job, bytes)) return
                    building += bytes; rgbaBuilding.addAndGet(bytes)
                    rgba = ByteArray(bytes.toInt())
                    bmp.copyPixelsToBuffer(ByteBuffer.wrap(rgba))   // full-quality RGBA; no atlas downsampling
                    wh.add(bmp.width); wh.add(bmp.height); atlasInfo += "${bmp.width}x${bmp.height} "
                    if (!finallyOn) bmp.recycle()
                } finally { if (finallyOn) bmp.recycle() }
                atlases.add(rgba); swCount++
                if (HW_ATLAS && !hardwareUploadBroken) atlasInfo += "sw(${HwAtlasDecoder.lastFailure?.take(64)}) "
                }
                yuv.add(hw)
                val meshBytes = p.count.toLong() * 20L
                require(p.count >= 0 && meshBytes <= Int.MAX_VALUE && p.count.toLong() * 5L <= p.verts.size.toLong()) { "invalid mesh size" }
                building += meshBytes; rgbaBuilding.addAndGet(meshBytes)
                val vb = ByteBuffer.allocate(meshBytes.toInt()).order(ByteOrder.LITTLE_ENDIAN)
                vb.asFloatBuffer().put(p.verts, 0, p.count * 5)
                meshes.add(vb.array()); counts.add(p.count)
            }
            val heicMs = SystemClock.uptimeMillis() - th
            val d = Decoded(k, t.centreLat, t.centreLon, t.ground, meshes.toTypedArray(), counts.toIntArray(), atlases.toTypedArray(),
                wh.toIntArray(), t.splats, t.splatVerts, t.splatGroups, yuv.toTypedArray())
            job.progress = Progress("publish", SystemClock.uptimeMillis())
            if (!synchronized(stateLock) { publishLocked(job, d) }) { requestRender(); return }
            DiagLog.log("flyover tile ${k.z}/${k.x}/${k.y} ok loader=${if (resourceMode) "ios-style-queue" else "current"} tier=${snapshot.tiers[k]} hw=$hwCount sw=$swCount hwMs=${hwMs.toInt()} hwWaitMs=${hwWaitMs.toInt()} hwOpenMs=${hwOpenMs.toInt()} hwCopyMs=${hwCopyMs.toInt()} heights=${t.heights.size} layers=${t.layers} parts=${t.parts.size} " +
                "verts=${t.parts.sumOf { it.count }} splatTris=${t.splatVerts / 3} ground=${"%.1f".format(t.ground)} ${SystemClock.uptimeMillis() - t0}ms " +
                "id=${job.epoch}:${job.seq} queueMs=$queueMs fetchMs=${t.fetchMs} decodeMs=${t.decodeMs} heicMs=$heicMs atlas=[${atlasInfo.trim()}] gaps=${t.gaps} fetch=[${t.fetchInfo}]")
            requestRender()
        } catch (e: AppleFlyoverSource.NoLongerWanted) {
            synchronized(stateLock) { forgetJobLocked(job) }
            DiagLog.log("flyover tile ${k.z}/${k.x}/${k.y} interest ended, decode skipped loader=${if (resourceMode) "ios-style-queue" else "current"} id=${job.epoch}:${job.seq} stage=${job.progress.phase} queueMs=$queueMs fetchMs=${e.fetchMs} fetch=[${e.fetchInfo}]")
        } catch (e: Throwable) {
            synchronized(stateLock) { forgetJobLocked(job) }
            DiagLog.log("flyover tile ${k.z}/${k.x}/${k.y} FAILED loader=${if (resourceMode) "ios-style-queue" else "current"} id=${job.epoch}:${job.seq} phase=$phase stage=${job.progress.phase} ${e.javaClass.simpleName}: ${e.message?.take(160)}")
        } finally {
            if (phase == "rgba") rgbaActive.decrementAndGet()
            sourceHeld.addAndGet(-tileBytes); rgbaBuilding.addAndGet(-building)
            synchronized(stateLock) { if (!job.heapRetry) forgetJobLocked(job) }
        }
    }

    /** Purpose: enter pressure protection immediately when a full-quality allocation lacks headroom.
     *  Invocation: loader before atlas expansion. Contract: sampled guard, not a reservation; retry owns no arrays.
     *  Verification: source parsing/ownership review; allocation-pressure reproduction pending. */
    private fun heapAllows(job: Job, bytes: Long): Boolean {
        val reserve = HEAP_RESERVE_BYTES
        if (reserve == 0L || javaHeadroom() >= reserve + bytes) return true
        heapGateBlocks.incrementAndGet()
        synchronized(stateLock) {
            if (!memoryPressure) capacityVersion++
            memoryPressure = true; recoverySince = -1L
            if (ownsLocked(job)) {
                job.heapNeeded = maxOf(job.heapNeeded, bytes)
                job.heapRetry = true   // the worker requeues only AFTER load's array-owning stack unwinds
            }
        }
        return false
    }

    // ---------------- GPU (GL thread only) ----------------
    private class GlTile(val id: Long, val bytes: Long, val lat: Double, val lon: Double, val ground: Double, var lastUsed: Long)
    private val glTiles = HashMap<Key, GlTile>()
    private val shownAt = HashMap<Key, Long>()
    private val underOf = HashMap<Key, List<Key>>()
    private var prevOut: List<Key> = emptyList()
    private var datum = Double.NaN; private var datumX = 0.0; private var datumY = 0.0
    private var ids = LongArray(64); private var params = FloatArray(64 * 9)
    // Telemetry for the 2 s frame summary (GL thread).
    private var lastSummary = 0L; private var glFrames = 0; private var glMsSum = 0.0; private var glMsMax = 0.0
    private var uploads = 0; private var uploadMsMax = 0.0; private var deferredMax = 0; private var sorts = 0; private var sortPendingMax = 0
    private var evicted = 0; private var uploadFails = 0
    private var fbChildren = 0; private var fbAncestor = 0; private var fbLast = 0; private var fbNone = 0   // type-75 stand-in kinds per summary

    /** Purpose: type-75 stand-in choice for one wanted tile that is not on the GPU yet (switch = iOS-style queue).
     *  Invocation: glFrame step 2, GL thread only. Contract: mirrors iOS md::FlyoverCompleteTileDataLogic::addFallbackData
     *  0x1b744b330 — step k = 1..STANDIN_LEVELS: children k levels down first (k <= IOS_CHILD_LEVELS, z <= MAX_Z; children
     *  known EMPTY are skipped, every other child must be uploaded, a child of unknown state counts as not ready), then the
     *  ancestor k levels up (z >= 13); else any tile drawn last frame related to it. Adds the chosen keys to [pick].
     *  Returns 1 children, 2 ancestor, 3 last frame, 0 none. Reads glTiles/state/prevOut only; no IO/GL/locks.
     *  Verification: pseudocode read (f3 L1085-1660); Actions build; on-device UNVERIFIED. */
    private fun iosFallback(k: Key, pick: MutableSet<Key>): Int {
        var level = listOf(k); var a = k
        for (step in 1..STANDIN_LEVELS) {
            if (step <= IOS_CHILD_LEVELS && k.z + step <= MAX_Z) {
                level = level.flatMap { q -> List(4) { Key(q.z + 1, q.x * 2 + (it and 1), q.y * 2 + (it shr 1)) } }
                val needed = level.filter { state[it] !== EMPTY }
                if (needed.isNotEmpty() && needed.all { glTiles.containsKey(it) }) { pick.addAll(needed); return 1 }
            }
            if (a.z > 13) { a = parentOf(a); if (glTiles.containsKey(a)) { pick.add(a); return 2 } }
        }
        for (q in prevOut) if (glTiles.containsKey(q) && related(q, k)) { pick.add(q); return 3 }
        return 0
    }

    fun hasGpuTiles(): Boolean = glTiles.isNotEmpty()

    /** GL-only upload transaction: claim under stateLock, upload without it, then finalize only the exact epoch/token.
     *  Pruning skips the claim; even failure/off releases its charge in finally and removes any unaccepted GL name. */
    private fun uploadOne(k: Key, gl: Gl, now: Long): Boolean {
        val ready: Ready
        val claim: Uploading
        synchronized(stateLock) {
            val r = state[k] as? Ready ?: return false
            if (closed || !snapshot.active || r.job.epoch != snapshot.epoch || (PRUNE_DECODED && k !in snapshot.tiers)) return false
            ready = r; claim = Uploading(r.job, r.data.payloadBytes); state[k] = claim
            r.job.progress = Progress("upload", now)
        }
        var id = 0L; var kept = false
        try {
            val d = ready.data
            id = gl.add(d)
            val tile = GlTile(id, gl.bytes(id), d.centreLat, d.centreLon, d.ground, now)
            glTiles[k] = tile
            kept = synchronized(stateLock) {
                if (state[k] === claim && !closed && snapshot.active && snapshot.epoch == claim.job.epoch &&
                    (!PRUNE_DECODED || k in snapshot.tiers)) { state[k] = UPLOADED; true } else false
            }
            return kept
        } catch (e: RuntimeException) {
            uploadFails++
            if (ready.data.yuv.any { it != null }) {
                hardwareUploadBroken = true
                DiagLog.log("flyover hardware atlas upload FAILED; subsequent loads use full-quality RGBA")
            }
            DiagLog.log("flyover tile ${k.z}/${k.x}/${k.y} upload FAILED ${e.javaClass.simpleName}: ${e.message?.take(160)}")
            return false
        } finally {
            try { if (!kept && id != 0L) { glTiles.remove(k); gl.remove(id) } }
            finally {
                synchronized(stateLock) {
                    state.remove(k, claim); heldBytes -= claim.bytes
                    capacityVersion++; requestMissingLocked(); stateLock.notifyAll()
                }
            }
        }
    }

    /** Purpose: render unchanged full-quality tiles, reclaiming only unused GPU tiles during pressure.
     *  Invocation: NativeGpuRenderer on its GL thread. Contract: wanted/drawn/stand-in/fade dependencies protected;
     *  normal GPU budget and visuals unchanged. Returns whether another frame is needed.
     *  Verification: source protection-set review and parsing; device pixels/timing remain untested. */
    fun glFrame(cam: Cam, gl: Gl): Boolean {
        val tStart = SystemClock.elapsedRealtimeNanos()
        val now = SystemClock.uptimeMillis()
        val p = synchronized(stateLock) { maintainLocked(); stateLock.notifyAll(); snapshot }
        if (!p.active || closed) return false
        val keys = p.wanted; val anc = p.standIns; val pre = p.prefetch
        val ios = resourceLoading   // captured once per frame: bottom switch "iOS-style queue (experimental)" = type-75 rules
        // 1. Uploads: stand-ins coarsest first, then the view; all under UPLOAD_BUDGET_MS (at least one per frame).
        var deferred = 0; var uploadedNow = 0
        // Ring tiles upload last and only while the GPU is under GPU_BUDGET_MB (never upload-then-evict churn). Fine-first
        // eviction frees room from finer off-view tiles as the camera moves; a ring tile that becomes a stand-in of the new
        // view uploads through the stand-in list straight away (it is already decoded).
        val preUp = if (!memoryPressure && pre.isNotEmpty() && glTiles.values.sumOf { it.bytes } < GPU_BUDGET_MB * 1_000_000L) pre else emptyList()
        for (k in anc.sortedBy { it.z } + keys + preUp) {
            if (glTiles.containsKey(k)) continue
            if (state[k] !is Ready) continue
            if (uploadedNow > 0 && (SystemClock.elapsedRealtimeNanos() - tStart) / 1e6 >= UPLOAD_BUDGET_MS) { deferred++; continue }
            val tu = SystemClock.elapsedRealtimeNanos()
            if (uploadOne(k, gl, now)) {
                uploadedNow++; uploads++
                val ms = (SystemClock.elapsedRealtimeNanos() - tu) / 1e6; if (ms > uploadMsMax) uploadMsMax = ms
            }
        }
        if (deferred > deferredMax) deferredMax = deferred
        // 2. Draw list: each wanted tile once uploaded, else its nearest uploaded ancestor up to STANDIN_LEVELS levels;
        //    a tile already covered by an ancestor in the list is dropped (never the same buildings twice).
        val pick = LinkedHashSet<Key>()
        for (k in keys) {
            if (glTiles.containsKey(k)) { pick.add(k); continue }
            if (state[k] === EMPTY || (ios && underEmptySubtree(k, false))) continue
            if (ios) { when (iosFallback(k, pick)) { 1 -> fbChildren++; 2 -> fbAncestor++; 3 -> fbLast++; else -> fbNone++ }; continue }
            var a = k
            for (j in 0 until STANDIN_LEVELS) { if (a.z <= 13) break; a = parentOf(a); if (glTiles.containsKey(a)) { pick.add(a); break } }
        }
        val drawn = pick.filter { k ->
            var a = k; var covered = false
            for (j in 0 until STANDIN_LEVELS) { if (a.z <= 13) break; a = parentOf(a); if (a in pick) { covered = true; break } }
            !covered
        }
        // 3. Shared height datum: the finest drawn tile under the camera target; re-picked after DATUM_RELATCH_M.
        val mpuHere = metresPerUnit(latOfWorldY(cam.y))
        if (datum.isNaN() || hypot(cam.x - datumX, cam.y - datumY) * mpuHere > DATUM_RELATCH_M) {
            var best: Key? = null
            for (k in drawn) {
                val s = 4096.0 / (1 shl k.z)
                if (cam.x >= k.x * s && cam.x < (k.x + 1) * s && cam.y >= k.y * s && cam.y < (k.y + 1) * s && (best == null || k.z > best.z)) best = k
            }
            if (best != null) {
                val old = datum
                datum = glTiles[best]!!.ground; datumX = cam.x; datumY = cam.y
                DiagLog.log("flyover height datum ${"%.1f".format(datum)} m from tile ${best.z}/${best.x}/${best.y} (was ${"%.1f".format(old)})")
            }
        }
        // 4. Fades: a newly shown tile fades in over FADE_MS on top of the previously drawn tiles it replaces.
        for (k in drawn) if (k !in shownAt) {
            shownAt[k] = now
            underOf[k] = prevOut.filter { it != k && related(it, k) && glTiles.containsKey(it) }
        }
        val keep = drawn.toHashSet(); shownAt.keys.retainAll(keep); underOf.keys.retainAll(keep); prevOut = drawn
        val fadeMs = if (ios) IOS_FADE_MS else FADE_MS
        fun fadeOf(k: Key) = ((now - (shownAt[k] ?: 0L)).toFloat() / fadeMs).coerceIn(0f, 1f)
        // Type 75 (iOS 0x1b7450f54 L1605-1613): new = clamp(2t), replaced = clamp(2 - 2t); Current: new = t, replaced = 1.
        fun newAlpha(k: Key) = if (ios) (2f * fadeOf(k)).coerceAtMost(1f) else fadeOf(k)
        fun oldAlpha(k: Key) = if (ios) (2f - 2f * fadeOf(k)).coerceIn(0f, 1f) else 1f
        val fading = drawn.filter { fadeOf(it) < 1f }.toHashSet()
        // 5. Entries: settled tiles, then what each fading tile replaces (clipped to its square), then the fading tiles.
        val entries = ArrayList<Triple<Key, Key?, Float>>()
        for (k in drawn) if (k !in fading) entries.add(Triple(k, null, 1f))
        for (k in drawn) if (k in fading) for (u in underOf[k].orEmpty()) entries.add(Triple(u, k, oldAlpha(k)))
        for (k in drawn) if (k in fading) entries.add(Triple(k, null, newAlpha(k)))
        if (ids.size < entries.size) { ids = LongArray(entries.size * 2); params = FloatArray(entries.size * 2 * 9) }
        var n = 0
        val dz0 = if (datum.isNaN()) Double.NaN else datum
        for ((k, clip, alpha) in entries) {
            val t = glTiles[k] ?: continue
            t.lastUsed = now
            var dx = (t.lon + 180.0) / 360.0 * 4096.0 - cam.x; dx -= 4096.0 * Math.rint(dx / 4096.0)
            val wy = worldYOfLat(t.lat)
            val o = 9 * n
            params[o] = (dx * cam.unit).toFloat()
            params[o + 1] = (-(wy - cam.y) * cam.unit).toFloat()
            params[o + 2] = (cam.unit / metresPerUnit(t.lat)).toFloat()
            params[o + 3] = if (dz0.isNaN()) 0f else (t.ground - dz0).toFloat()
            params[o + 4] = alpha
            if (clip == null) { params[o + 5] = 0f; params[o + 6] = 0f; params[o + 7] = 0f; params[o + 8] = 0f }
            else {
                val s = 4096.0 / (1 shl clip.z)
                var cx0 = clip.x * s - cam.x; cx0 -= 4096.0 * Math.rint(cx0 / 4096.0)
                params[o + 5] = (cx0 * cam.unit).toFloat(); params[o + 7] = ((cx0 + s) * cam.unit).toFloat()
                params[o + 6] = (-((clip.y + 1) * s - cam.y) * cam.unit).toFloat(); params[o + 8] = (-(clip.y * s - cam.y) * cam.unit).toFloat()
            }
            ids[n] = t.id; n++
        }
        var pending = 0
        if (!snapshot.active || snapshot.epoch != p.epoch) return false   // an off event outranks this frame's old scene
        if (n > 0) {
            val r = gl.draw(ids, params, n)
            pending = (r ushr 32).toInt(); sorts += (r and 0xffffffffL).toInt()
            if (pending > sortPendingMax) sortPendingMax = pending
        }
        // 6. GPU budget: evict farthest first, never the view, the drawn tiles, their stand-ins or what is being replaced.
        var total = glTiles.values.sumOf { it.bytes }
        val reclaimUnused = memoryPressure
        if (reclaimUnused || total > GPU_BUDGET_MB * 1_000_000L) {
            val protect = HashSet<Key>(keys); protect.addAll(drawn); protect.addAll(anc); underOf.values.forEach { protect.addAll(it) }
            fun dist(t: GlTile) = hypot((t.lon + 180.0) / 360.0 * 4096.0 - cam.x, worldYOfLat(t.lat) - cam.y)
            // Finest tiles go first (then farthest, then least recently used): the coarse ring / stand-ins stay on the GPU, so
            // scrolling back shows a coarser version at once instead of blank (user 2026-12-02 "scroll back and previous tiles gone").
            for ((k, t) in glTiles.entries.filter { it.key !in protect }.sortedWith(compareByDescending<Map.Entry<Key, GlTile>> { if (EVICT_FINE_FIRST) it.key.z else 0 }.thenByDescending { dist(it.value) }.thenBy { it.value.lastUsed })) {
                if (!reclaimUnused && total <= GPU_BUDGET_MB * 1_000_000L) break
                gl.remove(t.id); glTiles.remove(k)
                synchronized(stateLock) { state.remove(k, UPLOADED) }
                total -= t.bytes; evicted++
            }
        }
        synchronized(stateLock) {
            val capacity = total < GPU_BUDGET_MB * 1_000_000L
            if (capacity && !gpuHasCapacity) capacityVersion++
            gpuHasCapacity = capacity
            requestMissingLocked(); stateLock.notifyAll()
        }
        renderTrace = RenderTrace(p.id, now, drawn)
        // 7. Telemetry.
        val ms = (SystemClock.elapsedRealtimeNanos() - tStart) / 1e6
        glFrames++; glMsSum += ms; if (ms > glMsMax) glMsMax = ms
        if (now - lastSummary > 2000) {
            lastSummary = now
            val standInsDrawn = drawn.count { it !in keys }
            val byZ = drawn.groupingBy { it.z }.eachCount().toSortedMap().entries.joinToString(",") { "z${it.key}:${it.value}" }
            DiagLog.log("flyover frame loader=${if (resourceLoading) "ios-style-queue" else "current"} wanted=${keys.size} ready=${keys.count { glTiles.containsKey(it) }} " +
                "prefetch=${pre.size} prefetchReady=${pre.count { glTiles.containsKey(it) }} prefetchDecoded=${pre.count { state[it] is Ready }} " +
                "loading=${keys.count { state[it] is Job }} empty=${keys.count { state[it] === EMPTY }} drawn=${drawn.size} [$byZ] " +
                "standInsDrawn=$standInsDrawn holes=${keys.count { k -> state[k] !== EMPTY && drawn.none { related(it, k) } }} " +
                "fading=${fading.size} queued=${queue.size} droppedStale=${droppedSinceLog.getAndSet(0)} gpuTiles=${glTiles.size} gpuMB=${total / 1_000_000} " +
                "uploads=$uploads uploadMsMax=${"%.1f".format(uploadMsMax)} deferredMax=$deferredMax uploadFails=$uploadFails evicted=$evicted " +
                "sorts=$sorts sortPendingMax=$sortPendingMax glFrames=$glFrames flyoverMsAvg=${"%.1f".format(glMsSum / glFrames)} " +
                "flyoverMsMax=${"%.1f".format(glMsMax)} datum=${"%.1f".format(datum)} pitchDeg=${Math.round(Math.toDegrees(cam.pitch.toDouble()))} " +
                "dl[${source.statsLine()}]" + (if (ios) " type75Fallback=children:$fbChildren,ancestor:$fbAncestor,last:$fbLast,none:$fbNone fadeMs=$fadeMs emptySubtrees=${emptySubtree.size} prunedPending=${prunedEmpty.getAndSet(0)}" else "") +
                if (HEAP_STATS) heapStatsLine() else "")
            glFrames = 0; glMsSum = 0.0; glMsMax = 0.0; uploads = 0; uploadMsMax = 0.0; deferredMax = 0; sorts = 0
            sortPendingMax = 0; evicted = 0; uploadFails = 0
            fbChildren = 0; fbAncestor = 0; fbLast = 0; fbNone = 0
        }
        return fading.isNotEmpty() || pending > 0 || deferred > 0
    }

    /** Purpose: identify every visible demand's state even when camera/GL work stops producing frame summaries.
     * Invocation: existing planner pressure timer while Flyover is active; TESTAPP_TILE_TRACE controls sampling.
     * Contract: read-only metadata, no new timer/render/request/wakeup; stable epoch:sequence IDs, monotonic ages,
     * all wanted keys in numbered batches of 16, plus every running request including stale-interest workers.
     * Coverage is reported only against a matching rendered plan; -1 means no matching render receipt. Existing
     * DiagLog frame-prefix allowance and aggregate queue bound apply. Logging occurs after releasing stateLock.
     * Verification: syntax, host batch reconciliation and unchanged-policy checks; phone receipt pending. */
    private fun logTileTrace() {
        if (!TILE_TRACE) return
        val now = SystemClock.uptimeMillis()
        if (now - lastTileTraceAt < TILE_TRACE_MS) return
        lastTileTraceAt = now
        val lines = synchronized(stateLock) {
            val p = snapshot
            if (closed || !p.active) return
            val rendered = renderTrace
            fun record(k: Key, value: Any?): String {
                val job = when (value) { is Job -> value; is Ready -> value.job; is Uploading -> value.job; else -> null }
                val progress = job?.progress
                val status = when (value) {
                    is Job -> progress!!.phase
                    is Ready -> "ready"
                    is Uploading -> "upload"
                    UPLOADED -> "gpu"
                    EMPTY -> "empty"
                    else -> "missing"
                }
                val covered = if (rendered?.planId != p.id) -1 else if (rendered.drawn.any { related(it, k) }) 1 else 0
                return "${k.z}/${k.x}/${k.y}:${job?.epoch ?: -1}:${job?.seq ?: -1}:$status:" +
                    "${if (job == null) -1 else now - job.requested}:${if (progress == null) -1 else now - progress.at}:" +
                    "${job?.requiredBytes ?: 0}:${job?.heapNeeded ?: 0}:${job?.retryVersion ?: -1}:$covered"
            }
            val records = p.wanted.map { record(it, state[it]) }
            val running = activeJobs.values.toList()
            val cam = p.cam
            val result = ArrayList<String>()
            result.add("flyover frame trace plan=${p.id} epoch=${p.epoch} wanted=${records.size} queued=${queue.size} " +
                "active=$loadsActive limit=${if (memoryPressure) 1 else ACTIVE_LOADS} capacity=$capacityVersion " +
                "held=$heldBytes cap=$DECODED_BUDGET_BYTES reserve=$HEAP_RESERVE_BYTES headroom=${javaHeadroom()} pressure=$memoryPressure " +
                "cameraAgeMs=${now - lastCameraChangeAt} renderedPlan=${rendered?.planId ?: -1} glAgeMs=${if (rendered == null) -1 else now - rendered.at} " +
                "camera=${cam?.x},${cam?.y},${cam?.unit},${cam?.pitch},${cam?.bearing},${cam?.w},${cam?.h} " +
                "workers=${running.size}[${running.joinToString(";") { record(it.k, it) }}] end=1")
            val batches = records.chunked(16)
            for ((i, batch) in batches.withIndex()) result.add("flyover frame trace-tiles plan=${p.id} epoch=${p.epoch} " +
                "batch=${i + 1}/${batches.size} count=${batch.size}/${records.size} " +
                "fields=z/x/y:epoch:id:state:requestAgeMs:phaseAgeMs:requiredBytes:heapNeeded:retryVersion:covered " +
                "tiles=[${batch.joinToString(";")}] end=1")
            result
        }
        lines.forEach { DiagLog.log(it) }
    }

    /** Copy numeric gauges only under stateLock, then format/log outside. Held includes upload locals; -1 means
     *  unmeasured, not zero: the unchanged source API combines fetch/mesh and hides raw/mesh-IO scratch ownership. */
    private fun heapStatsLine(): String {
        val g = LongArray(22)
        synchronized(stateLock) {
            g[0] = heldBytes; g[1] = heldPeak
            for ((k, v) in state) {
                val bytes = when (v) { is Ready -> v.data.payloadBytes; is Uploading -> v.bytes; else -> -1L }
                if (bytes >= 0) {
                    g[2]++; val tier = retentionTier(k, snapshot); g[3 + tier * 2]++; g[4 + tier * 2] += bytes
                }
                if (v is Uploading) { g[11]++; g[12] += v.bytes }
                if (v === EMPTY) g[13]++
            }
            g[14] = loadsActive.toLong(); g[15] = loadsPeak.toLong(); g[16] = admissionWaiters.toLong()
            g[17] = state.size.toLong(); g[18] = requestedAt.size.toLong()
            g[19] = queue.count { retentionTier(it.k, snapshot) == 2 && (memoryPressure || (PREFETCH_BACKPRESSURE &&
                (!gpuHasCapacity || (DECODED_BUDGET_BYTES > 0 && heldBytes + it.requiredBytes >= DECODED_BUDGET_BYTES)))) }.toLong()
            g[20] = snapshot.id; g[21] = snapshot.epoch
        }
        fun mib(b: Long) = "%.2f".format(java.util.Locale.US, b.toDouble() / MIB)
        val rt = Runtime.getRuntime(); val used = rt.totalMemory() - rt.freeMemory()
        return " javaUsedMiB=${mib(used)} javaCommittedMiB=${mib(rt.totalMemory())} javaMaxMiB=${mib(rt.maxMemory())} javaHeadroomMiB=${mib(rt.maxMemory() - used)}" +
            " decodedHeld=${g[2]} decodedHeldMiB=${mib(g[0])} decodedPeakMiB=${mib(g[1])} decodedBudgetMiB=${mib(DECODED_BUDGET_BYTES)} decodedBudgetBytes=$DECODED_BUDGET_BYTES decodedIncludesUpload=1" +
            " decodedWanted=${g[3]} decodedWantedMiB=${mib(g[4])} decodedStandIn=${g[5]} decodedStandInMiB=${mib(g[6])}" +
            " decodedRing=${g[7]} decodedRingMiB=${mib(g[8])} decodedStale=${g[9]} decodedStaleMiB=${mib(g[10])} uploadHeld=${g[11]} uploadHeldMiB=${mib(g[12])}" +
            " dropStale=${dropStale.getAndSet(0)} dropStaleBytes=${dropStaleBytes.getAndSet(0)} dropBudget=${dropBudget.getAndSet(0)} dropBudgetBytes=${dropBudgetBytes.getAndSet(0)}" +
            " rejectLate=${rejectLate.getAndSet(0)} rejectLateBytes=${rejectLateBytes.getAndSet(0)} rejectOversize=${rejectOversize.getAndSet(0)} rejectOversizeBytes=${rejectOversizeBytes.getAndSet(0)}" +
            " prefetchPaused=${g[19]} admissionWaiters=${g[16]} heapGateBlocks=${heapGateBlocks.getAndSet(0)} loadsActive=${g[14]} loadsPeak=${g[15]} loadsLimit=${if (memoryPressure) 1 else ACTIVE_LOADS}" +
            " loadsFetchMesh=${sourceActive.get()} loadsFetch=-1 loadsMesh=-1 loadsRGBA=${rgbaActive.get()} rawHeldMiB=-1 sourceTileHeldMiB=${mib(sourceHeld.get())} rgbaBuildingMiB=${mib(rgbaBuilding.get())} meshIoScratchMiB=-1 payloadEstimates=1" +
            " stateEntries=${g[17]} emptyEntries=${g[13]} requestedAtEntries=${g[18]} planId=${g[20]} lifecycleEpoch=${g[21]} rulesVersion=${FlyoverRules.current.rulesVersion} memoryPressure=$memoryPressure" +
            " pruneDecoded=$PRUNE_DECODED prefetchBackpressure=$PREFETCH_BACKPRESSURE heapReserveMiB=${mib(HEAP_RESERVE_BYTES)} heapReserveBytes=$HEAP_RESERVE_BYTES clearCpuOnOff=$CLEAR_CPU_ON_OFF bitmapFinally=$BITMAP_FINALLY heapStats=$HEAP_STATS pruneMetadata=$PRUNE_METADATA" +
            source.metadataStatsLine()
    }

    /** Shared CPU deactivation for off/shutdown/context reset. Invalidates queued cameras/tokens even if disk clearing
     *  is off. GL claims retain their charges until their own finally; no GL operation or IO occurs here. */
    private fun deactivateLocked(clearCpu: Boolean) {
        val p = snapshot
        snapshot = PlanSnapshot(emptyList(), emptyList(), emptyList(), emptyMap(), emptyMap(), null, p.id + 1, p.epoch + 1, false)
        updateResourcePrioritiesLocked()
        pendingCam.set(null); latestCam = null; queue.clear(); requestedAt.clear(); capacityVersion++
        for ((k, v) in state) when {
            v is Job -> state.remove(k, v)
            v is Ready && clearCpu -> dropReadyLocked(k, v, true)
            v === EMPTY && (clearCpu || PRUNE_METADATA) -> state.remove(k, v)
        }
        if (clearCpu) emptySubtree.clear()
        stateLock.notifyAll()
    }

    /** GL names already gone: invalidate CPU/upload generations and resubmit only the still-active camera.
     *  Invocation: GL thread or after it joined; no GL calls. The epoch prevents a pending pre-off callback reviving it. */
    fun glContextLost() {
        synchronized(stateLock) {
            val p = snapshot
            val cam = latestCam?.takeIf { it.epoch == p.epoch }?.cam ?: p.cam?.takeIf { p.active }
            deactivateLocked(true)
            for (k in glTiles.keys) state.remove(k, UPLOADED)
            if (!closed && cam != null) submitCameraLocked(cam, snapshot.epoch)
        }
        glTiles.clear(); shownAt.clear(); underOf.clear(); prevOut = emptyList()
        gpuHasCapacity = true
    }

    /** GL-only release after mode exit. UI clearDiskCache already deactivated CPU even when this caller is skipped.
     *  A delayed old-mode frame may release GPU names but must not deactivate a newer UI activation. */
    fun glReleaseAll(gl: Gl) {
        for ((k, t) in glTiles) {
            gl.remove(t.id)
            synchronized(stateLock) { state.remove(k, UPLOADED) }
        }
        glTiles.clear(); shownAt.clear(); underOf.clear(); prevOut = emptyList()
        synchronized(stateLock) { gpuHasCapacity = true; capacityVersion++; requestMissingLocked(); stateLock.notifyAll() }
        DiagLog.log("flyover off: GPU tiles released")
    }

    /** NativeMapView's off path: deactivate memory first, independently of disk deletion's switch. Disk IO remains
     *  on the planner; old load completions cannot publish into the new epoch, regardless of clear-on-off settings. */
    fun clearDiskCache() {
        synchronized(stateLock) { if (!closed) deactivateLocked(CLEAR_CPU_ON_OFF) }
        if (closed || FlyoverRules.int("FLYOVER_CLEAR_ON_OFF", 1) != 1) return
        planner.post { runCatching { source.clearDiskCache() }.onFailure { DiagLog.log("flyover disk clear FAILED ${it.javaClass.simpleName}: ${it.message}") } }
    }

    /** Detach shutdown rejects late cameras/loaders before interrupting workers; it never joins on UI/GL. */
    fun shutdown() {
        synchronized(stateLock) { closed = true; deactivateLocked(true) }
        planner.removeCallbacksAndMessages(null); planThread.quitSafely()
        workers.forEach { it.interrupt() }
        source.shutdown()
        // Purpose: release idle codec resources after this owner's workers unwind. Invocation: detach/shutdown.
        // Contract: background-only joins, then trimIdle touches only unleased instances, including after recreation.
        // Verification: lifecycle/source review; no UI-thread codec stop or worker join.
        if (HwAtlasDecoder.poolSize > 0) thread(name = "flyover-codec-close", isDaemon = true) {
            workers.forEach { it.join() }; HwAtlasDecoder.trimIdle()
        }
    }

    companion object {
        private val EMPTY = Any(); private val UPLOADED = Any()
        private const val MIB = 1_048_576L
        private const val ADMISSION_RECHECK_MS = 250L   // worker-only condition timeout to observe GC / once-per-process rule replacement
        // Planner polling stays low-frequency; recovery spans multiple samples to prevent reclaim/refill oscillation.
        private val PRESSURE_SAMPLE_MS get() = FlyoverRules.long("TESTAPP_PRESSURE_SAMPLE_MS", 1000L).coerceIn(250L, 5000L)
        private val PRESSURE_RECOVERY_MS get() = FlyoverRules.long("TESTAPP_PRESSURE_RECOVERY_MS", 2000L).coerceAtLeast(PRESSURE_SAMPLE_MS)
        /** Computed remote policies: safe missing-key trials; explicit zero disables each optional policy. */
        private val PRUNE_DECODED get() = FlyoverRules.int("TESTAPP_PRUNE_DECODED", 1) != 0
        private val DECODED_BUDGET_BYTES get() = ruleMiB("TESTAPP_DECODED_BUDGET_MB", 32L).coerceAtMost(Runtime.getRuntime().maxMemory() / 8)
        private val ACTIVE_LOADS get() = FlyoverRules.int("TESTAPP_ACTIVE_LOADS", 2).coerceIn(1, LOADER_THREADS)
        private val PREFETCH_BACKPRESSURE get() = FlyoverRules.int("TESTAPP_PREFETCH_BACKPRESSURE", 1) != 0
        private val HEAP_RESERVE_BYTES get() = ruleMiB("TESTAPP_HEAP_RESERVE_MB", 64L).coerceAtMost(Runtime.getRuntime().maxMemory())
        private val CLEAR_CPU_ON_OFF get() = FlyoverRules.int("TESTAPP_CLEAR_CPU_ON_OFF", 1) != 0
        private val BITMAP_FINALLY get() = FlyoverRules.int("TESTAPP_BITMAP_FINALLY", 1) != 0
        private val HEAP_STATS get() = FlyoverRules.int("TESTAPP_HEAP_STATS", 1) != 0
        private val PRUNE_METADATA get() = FlyoverRules.int("TESTAPP_PRUNE_METADATA", 1) != 0
        private val TILE_TRACE get() = FlyoverRules.int("TESTAPP_TILE_TRACE", 1) != 0
        private val TILE_TRACE_MS get() = FlyoverRules.long("TESTAPP_TILE_TRACE_MS", 2000L).coerceIn(1000L, 10000L)
        private val HW_ATLAS get() = FlyoverRules.int("TESTAPP_HW_ATLAS", 1) != 0
        private val HW_DECODERS get() = FlyoverRules.int("TESTAPP_HW_DECODERS", 3).coerceIn(1, LOADER_THREADS)
        private val HW_POOL_MAX get() = FlyoverRules.int("TESTAPP_HW_POOL_MAX", 3).coerceIn(1, LOADER_THREADS)
        private val HW_COLOR_RANGE get() = FlyoverRules.int("TESTAPP_HW_COLOR_RANGE", 0).coerceIn(0, 2)
        /** Reject negative policies to the safe fallback; saturate before multiplying remote MiB values. */
        private fun ruleMiB(key: String, fallback: Long): Long {
            val mb = FlyoverRules.long(key, fallback).takeIf { it >= 0 } ?: fallback
            return mb.coerceAtMost(Long.MAX_VALUE / MIB) * MIB
        }
        /** Java heap headroom only, not a native/GPU census or an allocation reservation. */
        private fun javaHeadroom(): Long { val rt = Runtime.getRuntime(); return rt.maxMemory() - (rt.totalMemory() - rt.freeMemory()) }
        const val FOV_DEG = 30.0               // = TileGpuRenderer::kFovDeg / NativeGpuRenderer.BUILDING_FOV_DEG
        const val MAX_TILES = 64               // view tiles per camera (stand-ins come on top)
        const val MAX_Z = 20                   // deepest level iOS serves style 98 at (z21 empty, probed 2026-12-01)
        const val REFINE_PX = 1000.0           // split a tile while its ground diagonal spans more than this on screen
        const val ROOF_M = 450.0               // culling box height (tallest NYC roofs)
        const val START_RADIUS = 4             // z13 tiles around the target the quadtree starts from
        const val STANDIN_LEVELS = 3           // approved 2026-12-01: at most 3 levels coarser while loading
        const val LOADER_THREADS = 6
        const val GPU_BUDGET_MB = 400L
        val PREFETCH_EXPAND get() = com.iosmaps.rea.flyover.FlyoverRules.dbl("TESTAPP_PREFETCH_EXPAND", 4.0)   // off-screen ring: view widened this many times (<= 1 = off)
        val PREFETCH_COARSE get() = com.iosmaps.rea.flyover.FlyoverRules.dbl("TESTAPP_PREFETCH_COARSE", 4.0).coerceAtLeast(1.0)   // ring stops splitting at REFINE_PX x this (4 = ~2 levels coarser, 1 = view detail)
        val EVICT_FINE_FIRST get() = com.iosmaps.rea.flyover.FlyoverRules.int("TESTAPP_EVICT_FINE_FIRST", 1) == 1          // GPU full: drop finest tiles first (0 = old farthest-first)
        /** Coarsest stand-ins loaded ahead of the view (both loader switch positions); 0 = old view-first order. */
        val STANDIN_FIRST get() = com.iosmaps.rea.flyover.FlyoverRules.int("TESTAPP_STANDIN_FIRST", 8).coerceAtLeast(0)
        val PREFETCH_TILES get() = com.iosmaps.rea.flyover.FlyoverRules.int("TESTAPP_PREFETCH_TILES", 32)       // max extra tiles loaded beyond the view (0 = off)
        const val UPLOAD_BUDGET_MS = 4.0
        const val FADE_MS = 250L
        /** Type 75 (switch = iOS-style queue): iOS fade length (0.1 time units, assumed seconds) and child stand-in depth (0 = off). */
        val IOS_FADE_MS get() = FlyoverRules.long("TESTAPP_IOS_FADE_MS", 100L).coerceIn(1L, 2000L)
        val IOS_CHILD_LEVELS get() = FlyoverRules.int("TESTAPP_IOS_CHILD_LEVELS", 2).coerceIn(0, 2)
        /** Type 75: known-empty subtrees remembered (LRU); 0 = off. iOS's own capacity is not known. */
        val IOS_EMPTY_CACHE get() = FlyoverRules.int("TESTAPP_IOS_EMPTY_CACHE", 1024).coerceIn(0, 65536)
        const val DATUM_RELATCH_M = 5000.0
        const val SORT_REL = 0.02f             // re-sort a tile's splats after the eye moved 2% of its distance
        const val SORT_BUDGET_MS = 3.0f

        fun parentOf(k: Key) = Key(k.z - 1, k.x shr 1, k.y shr 1)
        fun related(a: Key, b: Key): Boolean {
            val hi = if (a.z >= b.z) a else b; val lo = if (a.z >= b.z) b else a; val d = hi.z - lo.z
            return (hi.x shr d) == lo.x && (hi.y shr d) == lo.y
        }
        fun latOfWorldY(wy: Double) = Math.toDegrees(atan(sinh(PI * (1 - 2 * wy / 4096.0))))
        fun worldYOfLat(lat: Double): Double { val r = Math.toRadians(lat); return (1 - ln(tan(r) + 1 / cos(r)) / PI) / 2 * 4096.0 }
        /** Ground metres per world unit at this latitude (Mercator, 4096 units around the equator). */
        fun metresPerUnit(lat: Double) = 40075016.686 * cos(Math.toRadians(lat)) / 4096.0
    }
}
