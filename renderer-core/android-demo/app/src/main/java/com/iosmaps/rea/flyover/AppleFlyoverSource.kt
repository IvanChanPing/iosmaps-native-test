package com.iosmaps.rea.flyover

import android.util.LruCache
import java.io.ByteArrayInputStream
import java.io.File
import java.io.IOException
import java.net.URI
import java.security.MessageDigest
import java.security.SecureRandom
import java.util.Base64
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import okhttp3.OkHttpClient
import okhttp3.Request
import java.util.zip.GZIPInputStream
import javax.crypto.Cipher
import javax.crypto.spec.IvParameterSpec
import javax.crypto.spec.SecretKeySpec
import kotlin.math.atan
import kotlin.math.cos
import kotlin.math.max
import kotlin.math.min
import kotlin.math.pow
import kotlin.math.sinh
import kotlin.math.sqrt

/**
 * AppleFlyoverSource — the phone talks to Apple directly for Flyover tiles (no box relay; user 2026-12-01).
 *
 * WHAT: for one Web-Mercator tile (z13..z20) returns everything Apple has there, ready for GL: the textured mesh of
     * EVERY height layer (east/north/height-above-ground + u/v per corner, plus the layer's HEIC atlas bytes) and the
 * vegetation "triangle splats" (3 corners, RGBA). Decode math uses java.net + javax.crypto + R3dCodec; metadata now
 * also uses Android LruCache, so a box JVM harness needs that Android API in addition to the existing Process shim.
 *
 * HOW (ported from the verified box tools; each step cites its source):
 *  1. Manifest: GET gspe35 geo_manifest (fetch_tile.py MAN); protobuf key 242 = access token, key 18 = tilesets
 *     (key 24 style, key 10 base URL, key 42 -> key 8 version; last key-42 wins like the Python dict). Refreshed /20 min.
 *  2. Signing (fetch_tile_cdn.sign_url): key = SHA-256("4cjLaD4jGRwlQ9U" + token + nonce16); plaintext = rawPath?query +
 *     expiry + nonce; AES-256-CBC, zero IV, PKCS7; accessKey = expiry_nonce_base64, percent-encoded (safe: A-Za-z0-9_.-~).
 *  3. Height layers (nmt3325 web_streaming.expand_heights): style-100 z13 C3MM index -> z17 cells (lx, ly, h17);
 *     z >= 17: h = f*h17 + c (f = 2^(z-17)); z < 17: {0} + h17 >> (17-z) of covered cells. Probed 2026-12-01: Empire
 *     State z20 = h0..h14, z13..z16 = h0 only. All candidates fetched in parallel; 200-empty/204/404 = nothing there.
 *  4. Decode each layer (R3dCodec), local -> ECEF (t + R p) -> WGS84, +3.1 m north Apple->Google correction, metres
 *     from the tile centre, heights above ONE tile ground (2nd percentile of the lowest layer's mesh, numpy-linear).
 *  5. Splat colour = pack_material20: R,G,B,A = attr1,attr2,attr3,attr0 * 255 truncated (non-finite -> 0); A = 0 dropped.
 * Raw Apple bodies are cached on disk (cacheDir/flyover-r3d) so a tile seen once never re-downloads.
 * Status: JVM-tested on the box vs the Python decoder (see journal); on-device UNVERIFIED until the user tests.
 */
// Test-app copy (Claude 5zer 2026-12-02): northCorrM added. The Google-map app keeps NORTH_CORR_M (Apple mesh vs GOOGLE's
// map); the test app draws iOS's own map tiles, so it passes 0 (no shift). Synced 2026-12-02 20:1x from the Google app
// (claude/5zer-splat-shading): decoded-mesh disk cache (MESH_DISK_CACHE), fetch threads at background priority
// (LOADER_BG_PRIORITY), and claude-plan's approved R3dCodec unpacker; everything else unchanged.
class AppleFlyoverSource(private val cacheDir: File, private val northCorrM: Double = NORTH_CORR_M, private val log: (String) -> Unit) {

    class Part(val verts: FloatArray, val count: Int, val heic: ByteArray)
    /**
     * splats: count*3 corners x SPLAT_STRIDE (20) bytes, little-endian: 3 f32 east/north/h | RGBA u8 (albedo, sRGB-encoded
     * as Apple stores it) | u8 group (index into splatGroups) | 3 pad bytes.
     * splatGroups: GROUP_FLOATS (6) floats per group = per height layer that has splats: [alphaConcentration,
     * alphaPreFactor (both rounded to half like Apple's splat_vertex), firstVert, vertCount (the layer's contiguous corner
     * range in splats), zMin, zMax (the layer's height range above the tile ground, mesh + splats)]. The overlay sorts
     * layers as separate items like Apple's per-SplatsInstance sort (see FlyoverTileOverlay.sortBucket).
     */
    class Tile(val centreLat: Double, val centreLon: Double, val parts: List<Part>, val splats: ByteArray, val splatVerts: Int,
               val splatGroups: FloatArray,
               val heights: List<Int>, val layers: List<Int>,
               /** Ellipsoid height (m) the heights are relative to (2nd percentile of the lowest layer); the overlay draws
                *  every tile against one shared datum with it. */
               val ground: Double = 0.0,
               /** Per height candidate: "h<n>:<code|disk|memo>/<protocol> <KB>K <ms>ms" (diagnostics, user 2026-12-01). */
               val fetchInfo: String = "",
               val fetchMs: Long = 0L, val decodeMs: Long = 0L,
               /** Heights that answered empty BELOW a height that has data (contradiction = maybe not really empty). */
               val gaps: List<Int> = emptyList())

    /** Interest ended before tile decoding: either waiting resource demand was cancelled or downloads finished stale.
     * fetchInfo names that boundary; this exception alone does not assert that every height was downloaded. */
    class NoLongerWanted(val fetchMs: Long, val fetchInfo: String) : Exception("no longer wanted")
    /** One Apple answer: body (empty = nothing), HTTP code (-1 disk cache, -2 RAM empty-memo, 0 = 200 with empty body). */
    private class Fetched(val h: Int, val body: ByteArray, val code: Int, val proto: String, val ms: Long)

    private val rng = SecureRandom()
    // 16 parallel requests (was 8, shared by 6 loaders while a z20 tile needs ~9 -> tiles queued behind each other,
    // phone 20:56-20:59: ~2.2 tiles/s). OkHttp reuses connections and uses HTTP/2 when the host offers it.
    // Purpose: share the same 16 fetch slots between Current FIFO and experimental resource scheduling.
    // Invocation: loadTile; Contract: default FIFO preserved, no extra pool after an A/B tap.
    // Verification: host queue concurrency tests; Android integration remains unbuilt.
    private val fetchPool = ResourceRequestQueue<Fetched>(16) { r ->
        // Download threads below the GL/UI threads (test-app build-2 port; live switch LOADER_BG_PRIORITY, 0 = normal).
        Thread({ if (FlyoverRules.int("LOADER_BG_PRIORITY", 1) == 1) android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_BACKGROUND); r.run() }, "flyover-apple").apply { isDaemon = true }
    }
    private val client = OkHttpClient.Builder().connectTimeout(15, TimeUnit.SECONDS).readTimeout(30, TimeUnit.SECONDS).build()
    private val recheckPool = Executors.newSingleThreadScheduledExecutor { r -> Thread(r, "flyover-recheck").apply { isDaemon = true } }
    // Diagnostics counters for the frame summary (reset by [statsLine]).
    private val nNet = AtomicInteger(); private val nDisk = AtomicInteger(); private val nMemo = AtomicInteger()
    private val nH2 = AtomicInteger(); private val nH1 = AtomicInteger(); private val netMsSum = java.util.concurrent.atomic.AtomicLong()
    private val nEmpty = ConcurrentHashMap<Int, AtomicInteger>()   // by HTTP code (0 = 200 with empty body)
    private val nRecheckSame = AtomicInteger(); private val nRecheckFlip = AtomicInteger(); private val nEmptyCount = AtomicInteger()
    /** Per-slice history (user 2026-12-01: "label each slice so it can tell if one slice didn't load and then did load").
     *  Key = slice label "z/x/y h<n>"; value = the last bad outcome (empty with HTTP code, or failed with the error), when it
     *  first went bad and how many bad answers since. When that slice later arrives with data (network, disk, recheck) a
     *  "SLICE-RECOVERED" line is logged and the entry removed. Bounded to SLICE_HISTORY_MAX entries. */
    private class Bad(val state: String, val firstAt: Long, var tries: Int)
    private val sliceBad = ConcurrentHashMap<String, Bad>()
    private val nRecovered = AtomicInteger(); private val nFailed = AtomicInteger()

    private fun sliceLabel(z: Int, x: Int, y: Int, h: Int) = "$z/$x/$y h$h"

    private fun noteBad(label: String, state: String) {
        val b = sliceBad[label]
        if (b != null) { b.tries++; return }
        if (sliceBad.size < SLICE_HISTORY_MAX) sliceBad[label] = Bad(state, System.currentTimeMillis(), 1)
    }

    private fun noteGood(label: String, bytes: Int, via: String) {
        val b = sliceBad.remove(label) ?: return
        nRecovered.incrementAndGet()
        log("SLICE-RECOVERED $label: was ${b.state} (first ${(System.currentTimeMillis() - b.firstAt) / 1000}s ago, ${b.tries} bad answer(s)), now $bytes B via $via")
    }
    /** Secondary metadata uses Android's LRU (already used by TileStore), sized in IntArray cells to avoid Int byte
     *  overflow. Compound trim/get/put is protected by metadataLock; all fetching/parsing stays outside that lock. */
    private val metadataLock = Any()
    private val indexCache = object : LruCache<Long, IntArray>(Int.MAX_VALUE) {
        override fun sizeOf(key: Long, value: IntArray): Int = value.size
    }
    private var pendingRechecks = 0
    private var sourceClosed = false
    private val recheckDropped = AtomicInteger()
    private val EMPTY_MEMO_MAX get() = FlyoverRules.int("FLYOVER_EMPTY_MEMO_MAX", 4096).let { if (it < 0) 4096 else it }
    private val INDEX_RAM_BYTES get() = (FlyoverRules.long("FLYOVER_INDEX_RAM_MB", 4L).let { if (it < 0) 4L else it })
        .coerceAtMost(Int.MAX_VALUE.toLong() * 4L / 1_048_576L) * 1_048_576L
    private val RECHECK_MAX get() = FlyoverRules.int("FLYOVER_RECHECK_MAX", 64).let { if (it < 0) 64 else it }
    /** "Nothing here" answers, remembered in RAM only for EMPTY_TTL_MS (user 2026-12-01: not trusted, never saved to
     *  disk). Every EMPTY_RECHECK_EVERY-th one is asked again EMPTY_RECHECK_DELAY_MS later and the outcome is logged. */
    private val emptyMemo = ConcurrentHashMap<String, Long>()
    @Volatile private var manifestAt = 0L
    @Volatile private var styles: Map<Int, Pair<String, Long>> = emptyMap()
    @Volatile private var token = ""
    private val rawDir = File(cacheDir, "flyover-r3d").apply { mkdirs() }
    /** Decoded-mesh disk cache (test-app port, user 2026-12-02): finished Tile per (z,x,y[,pinned version]) stamped with a
     *  CRC of the raw layer bodies it came from, so a reopen skips R3D decoding (avg 164 ms CPU/tile measured 14:28-14:39).
     *  Live switch MESH_DISK_CACHE (1 default, 0 = off); size cap MESH_CACHE_MB (default 500: user 2026-12-02 "hold on disk" while Flyover is on; cleared when Flyover is off), oldest-used deleted first. */
    private val meshDir = File(cacheDir, "flyover-mesh").apply { mkdirs() }
    private val nMeshHit = AtomicInteger(); private val nMeshMiss = AtomicInteger(); private val nMeshWrite = AtomicInteger()
    private val meshReadMsSum = java.util.concurrent.atomic.AtomicLong()

    /** Purpose: stop metadata/fetch producers and release waiting resource futures during view teardown.
     * Invocation: LiveFlyover.shutdown. Contract: queue cancels futures without joining;
     * delayed metadata keeps existing accounting. Verification: host tests; Android unbuilt. */
    fun shutdown() {
        synchronized(metadataLock) { sourceClosed = true; pendingRechecks -= recheckPool.shutdownNow().size }
        fetchPool.shutdown()
    }

    /** Expire unused negative answers as well as revisited ones; insertion and sweeping share a hard count cap.
     *  Zero keeps the former TTL-on-read retention policy; no IO/logging runs under metadataLock. */
    private fun pruneEmptyLocked(now: Long) {
        val cap = EMPTY_MEMO_MAX
        if (cap == 0) return
        for ((k, at) in emptyMemo) if (now - at >= EMPTY_TTL_MS) emptyMemo.remove(k, at)
        while (emptyMemo.size > cap) {
            val oldest = emptyMemo.entries.minByOrNull { it.value } ?: break
            emptyMemo.remove(oldest.key, oldest.value)
        }
    }

    /** Preserve exact IntArray payload accounting; a single oversize index is used locally without being cached. */
    private fun trimIndexesLocked() {
        val bytes = INDEX_RAM_BYTES
        if (bytes > 0) indexCache.trimToSize((bytes / 4L).toInt())
    }

    /** Numeric metadata gauges appended to LiveFlyover's existing summary; formatting is outside the lock. */
    fun metadataStatsLine(): String {
        val g = synchronized(metadataLock) {
            pruneEmptyLocked(System.currentTimeMillis()); trimIndexesLocked()
            longArrayOf(emptyMemo.size.toLong(), indexCache.size().toLong() * 4L, pendingRechecks.toLong())
        }
        return " emptyMemoEntries=${g[0]} indexPayloadBytes=${g[1]} pendingRechecks=${g[2]} recheckDropped=${recheckDropped.getAndSet(0)}" +
            " emptyMemoMax=$EMPTY_MEMO_MAX indexRamBytes=$INDEX_RAM_BYTES recheckMax=$RECHECK_MAX " + fetchPool.statsLine()
    }

    /** Purpose: forward latest camera/pressure demand to the experimental resource queue.
     * Invocation: LiveFlyover plan publication. Contract: numeric immutable input, no IO/GL;
     * current-mode FIFO futures are unaffected. Verification: host tests; Android unbuilt. */
    fun updateResourcePriorities(priorities: Map<String, Int>) = fetchPool.updateClients(priorities)

    /** Purpose: share only identical style/version/coordinate fetches.
     * Invocation: initial heights and version fallback. Contract: lease owns demand, not shared
     * cancellation; release in finally. The explicit request version freezes in-flight identity,
     * while raw-cache naming stays identical to Current. Verification: host tests/source review; Android unbuilt. */
    private fun acquireLayer(z: Int, x: Int, y: Int, h: Int, ver: Long?, priority: Int): ResourceRequestQueue<Fetched>.Lease {
        manifest()
        val configuredVersion = ver ?: FlyoverRules.current.pinVersion[98]
        val version = configuredVersion ?: styles[98]?.second
        return fetchPool.acquire("98/$version/$z/$x/$y/$h", "$z/$x/$y", priority) {
            appleTileInfo(98, z, x, y, h, version, configuredVersion != null)
        }
    }

    /** One line of download stats since the last call (requests by source, protocols, empties by code, rechecks). */
    fun statsLine(): String {
        val n = nNet.getAndSet(0)
        val empties = nEmpty.entries.sortedBy { it.key }.joinToString(",") { "${if (it.key == 0) "200empty" else it.key}:${it.value.getAndSet(0)}" }
        return "net=$n disk=${nDisk.getAndSet(0)} memo=${nMemo.getAndSet(0)} h2=${nH2.getAndSet(0)} h1=${nH1.getAndSet(0)} " +
            "netMsAvg=${if (n > 0) netMsSum.getAndSet(0) / n else 0} empty=[$empties] recheckStillEmpty=${nRecheckSame.getAndSet(0)} " +
            "recheckNowHasData=${nRecheckFlip.getAndSet(0)} slicesFailed=${nFailed.getAndSet(0)} slicesRecovered=${nRecovered.getAndSet(0)} " +
            "slicesStillBad=${sliceBad.size} " + run {
                val h = nMeshHit.getAndSet(0)
                "meshDisk=hit:$h,miss:${nMeshMiss.getAndSet(0)},written:${nMeshWrite.get()},readMsAvg:${if (h > 0) meshReadMsSum.getAndSet(0) / h else 0}"
            }
    }

    // ---------------- manifest + signing ----------------
    private fun pbFields(b: ByteArray): List<Pair<Int, Any>> {
        val out = ArrayList<Pair<Int, Any>>(); var i = 0
        fun varint(): Long { var v = 0L; var s = 0; while (true) { val c = b[i++].toInt() and 0xff; v = v or ((c and 127).toLong() shl s); s += 7; if (c < 128) return v } }
        while (i < b.size) {
            val tag = varint().toInt()
            when (tag and 7) {
                0 -> out.add(tag to varint())
                2 -> { val n = varint().toInt(); out.add(tag to b.copyOfRange(i, i + n)); i += n }
                1 -> i += 8
                5 -> i += 4
                else -> throw IOException("protobuf wire ${tag and 7}")
            }
        }
        return out
    }

    @Synchronized private fun manifest() {
        if (System.currentTimeMillis() - manifestAt < 20 * 60_000L && styles.isNotEmpty()) return
        val body = http(MANIFEST_URL) ?: throw IOException("empty manifest")
        val entries = pbFields(body)
        token = String(entries.first { it.first == 242 }.second as ByteArray, Charsets.US_ASCII)
        val m = HashMap<Int, Pair<String, Long>>()
        for ((t, v) in entries) {
            if (t != 18) continue
            val d = HashMap<Int, Any>(); for ((k, x) in pbFields(v as ByteArray)) d[k] = x
            val style = (d[24] as? Long)?.toInt() ?: continue
            if (style != 98 && style != 100) continue
            val ver = pbFields(d[42] as ByteArray).associate { it.first to it.second }[8] as Long
            m[style] = String(d[10] as ByteArray, Charsets.US_ASCII) to ver
        }
        if (98 !in m || 100 !in m) throw IOException("manifest lacks style 98/100")
        styles = m; manifestAt = System.currentTimeMillis()
        log("manifest ok style98 v=${m[98]!!.second} style100 v=${m[100]!!.second} | ${FlyoverRules.status}")
    }

    /** Purpose: preserve Flyover signing while sharing it with raster style 7.
     * Invocation: existing download workers. Contract: same token and random source.
     * Verification: signing body preserved; device requests not executed. */
    private fun sign(url: String): String = Cdn.sign(url, token, rng)

    /** Purpose: canonical CDN signer, callable without creating a Flyover loader.
     * Invocation: Flyover and satellite workers. Contract: no IO, token/URL never logged;
     * iOS evidence: existing fetch_tile_cdn algorithm. Verification: source comparison. */
    object Cdn {
    /** Purpose/Invocation: sign one URL on a worker. Contract: exact path/query AES signature. */
    @JvmStatic fun sign(url: String, token: String, rng: SecureRandom): String {
        val alphabet = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
        val nonce = String(CharArray(16) { alphabet[rng.nextInt(alphabet.length)] })
        val expiry = System.currentTimeMillis() / 1000 + 4200
        val u = URI(url)
        val signed = u.rawPath + (if (u.rawQuery != null) "?" + u.rawQuery else "")
        val key = MessageDigest.getInstance("SHA-256").digest((SALT + token + nonce).toByteArray(Charsets.US_ASCII))
        val c = Cipher.getInstance("AES/CBC/PKCS5Padding")
        c.init(Cipher.ENCRYPT_MODE, SecretKeySpec(key, "AES"), IvParameterSpec(ByteArray(16)))
        val enc = c.doFinal((signed + expiry + nonce).toByteArray(Charsets.US_ASCII))
        val access = "${expiry}_${nonce}_" + Base64.getEncoder().encodeToString(enc)
        val sb = StringBuilder()
        for (ch in access) if (ch.isLetterOrDigit() && ch.code < 128 || ch in "_.-~") sb.append(ch) else sb.append('%').append(String.format("%02X", ch.code))
        return url + (if (u.rawQuery != null) "&" else "?") + "accessKey=" + sb
    }
    }

    /** ver = explicit Apple data version (FlyoverRules pin/fallback); null = the manifest's current version. */
    private fun tileUrl(style: Int, z: Int, x: Int, y: Int, h: Int, ver: Long? = null): String {
        val (base, manifestVer) = styles[style]!!
        val v = ver ?: manifestVer
        return base + (if ('?' in base) "&" else "?") + "style=$style&v=$v&region=0&z=$z&x=$x&y=$y&h=$h"
    }

    private class HttpResult(val body: ByteArray?, val code: Int, val proto: String)

    /** GET with 3 tries for network errors / 429 / 5xx (OkHttp, shared client). body null for 204/404, else gunzipped. */
    private fun httpR(url: String): HttpResult {
        var last: Exception? = null
        for (attempt in 0 until 3) {
            try {
                val r = client.newCall(Request.Builder().url(url).build()).execute()
                try {
                    val code = r.code; val proto = r.protocol.toString()
                    if (proto.startsWith("h2")) nH2.incrementAndGet() else nH1.incrementAndGet()
                    if (code == 204 || code == 404) return HttpResult(null, code, proto)
                    if (code != 200) {
                        if (code == 429 || code >= 500) { last = IOException("HTTP $code"); Thread.sleep(500L * (attempt + 1)); continue }
                        throw IOException("HTTP $code")
                    }
                    val body = r.body?.bytes() ?: ByteArray(0)
                    val b = if (body.size >= 2 && body[0] == 0x1f.toByte() && body[1] == 0x8b.toByte()) GZIPInputStream(ByteArrayInputStream(body)).use { it.readBytes() } else body
                    return HttpResult(b, code, proto)
                } finally { r.close() }
            } catch (e: IOException) { last = e; if (attempt < 2) Thread.sleep(500L * (attempt + 1)) }
        }
        throw last ?: IOException("request failed")
    }

    private fun http(url: String): ByteArray? = httpR(url).body

    /** One Apple tile body (disk cached); empty array = Apple answered nothing at this (z,x,y,h). */
    fun appleTile(style: Int, z: Int, x: Int, y: Int, h: Int): ByteArray = appleTileInfo(style, z, x, y, h).body

    /** Purpose: share the existing raw/negative cache and URL path between both A/B modes.
     * Invocation: initial fetches, index, rechecks and decoder fallback. Contract: ver freezes an
     * explicit request version; versionedCache=false only for the queue's implicit manifest version,
     * preserving Current's unversioned cache name. User-pinned/fallback versions keep their suffix.
     * Verification: source identity review and parsing; phone cache behavior untested. */
    private fun appleTileInfo(style: Int, z: Int, x: Int, y: Int, h: Int, ver: Long? = null, versionedCache: Boolean = true): Fetched {
        val over = ver ?: FlyoverRules.current.pinVersion[style]
        val name = "s${style}_${z}_${x}_${y}_$h" + (if (over != null && versionedCache) "_v$over" else "")
        val label = if (style == 98) sliceLabel(z, x, y, h) else "s$style ${sliceLabel(z, x, y, h)}"
        val memoAt = synchronized(metadataLock) { pruneEmptyLocked(System.currentTimeMillis()); emptyMemo[name] }
        if (memoAt != null && System.currentTimeMillis() - memoAt < EMPTY_TTL_MS) { nMemo.incrementAndGet(); return Fetched(h, ByteArray(0), -2, "", 0) }
        val f = File(rawDir, "$name.bin")
        if (f.exists()) { nDisk.incrementAndGet(); val b = f.readBytes(); f.setLastModified(System.currentTimeMillis()); noteGood(label, b.size, "disk cache"); return Fetched(h, b, -1, "", 0) }
        manifest()
        val t0 = System.nanoTime()
        val r = try { httpR(sign(tileUrl(style, z, x, y, h, over))) } catch (e: IOException) {
            nFailed.incrementAndGet(); noteBad(label, "failed ${e.javaClass.simpleName}: ${e.message}")
            log("slice $label FAILED ${e.javaClass.simpleName}: ${e.message}")
            throw e
        }
        val ms = (System.nanoTime() - t0) / 1_000_000
        nNet.incrementAndGet(); netMsSum.addAndGet(ms)
        val body = r.body
        if (body == null || body.isEmpty()) {
            val code = if (body == null) r.code else 0
            nEmpty.getOrPut(code) { AtomicInteger() }.incrementAndGet()
            noteBad(label, "empty (${if (code == 0) "200 with no body" else "HTTP $code"})")
            if (memoAt != null) log("empty again after ${EMPTY_TTL_MS / 60000} min: $name code=$code")
            synchronized(metadataLock) { emptyMemo[name] = System.currentTimeMillis(); pruneEmptyLocked(System.currentTimeMillis()) }
            if (nEmptyCount.incrementAndGet() % EMPTY_RECHECK_EVERY == 0) recheckLater(style, z, x, y, h, name, code)
            return Fetched(h, ByteArray(0), code, r.proto, ms)
        }
        if (memoAt != null) log("EMPTY-FLIP $name was empty, now ${body.size} B (${r.proto})")
        noteGood(label, body.size, "network ${r.proto} ${ms}ms")
        emptyMemo.remove(name)
        val tmp = File(rawDir, "$name.tmp"); tmp.writeBytes(body); tmp.renameTo(f)
        if (nRawWrite.incrementAndGet() % 64 == 0) trimRawCache()
        return Fetched(h, body, r.code, r.proto, ms)
    }

    /** Reserve a bounded delayed/running recheck slot before scheduling; release it on completion, rejection or shutdown.
     *  The cap covers queued tasks, not just running HTTP calls, and zero restores the former scheduling policy. */
    private fun recheckLater(style: Int, z: Int, x: Int, y: Int, h: Int, name: String, code: Int) {
        val task = Runnable {
            try {
                runCatching {
                    manifest()
                    val r = httpR(sign(tileUrl(style, z, x, y, h)))
                    val b = r.body
                    if (b == null || b.isEmpty()) { nRecheckSame.incrementAndGet(); log("empty recheck $name: still empty (first code=$code, now ${if (b == null) r.code else 0}, ${r.proto})") }
                    else {
                        nRecheckFlip.incrementAndGet(); emptyMemo.remove(name); noteGood(sliceLabel(z, x, y, h), b.size, "60 s recheck")
                        val f = File(rawDir, "$name.bin"); val tmp = File(rawDir, "$name.tmp"); tmp.writeBytes(b); tmp.renameTo(f)
                        log("EMPTY-RECHECK-HAS-DATA $name: first code=$code, now ${b.size} B r3d=${R3dCodec.isR3d(b)} (${r.proto})")
                    }
                }.onFailure { log("empty recheck $name failed: ${it.javaClass.simpleName} ${it.message}") }
            } finally { synchronized(metadataLock) { pendingRechecks-- } }
        }
        synchronized(metadataLock) {
            if (sourceClosed || (RECHECK_MAX > 0 && pendingRechecks >= RECHECK_MAX)) { recheckDropped.incrementAndGet(); return }
            pendingRechecks++
            try { recheckPool.schedule(task, EMPTY_RECHECK_DELAY_MS, TimeUnit.MILLISECONDS) }
            catch (_: java.util.concurrent.RejectedExecutionException) { pendingRechecks--; recheckDropped.incrementAndGet() }
        }
    }

    // ---------------- height layers ----------------
    fun heightCandidates(z: Int, x: Int, y: Int): List<Int> {
        val ix = x shr (z - 13); val iy = y shr (z - 13)
        val cells = indexCells(ix, iy)
        val out = sortedSetOf<Int>()
        if (z >= 17) {
            val f = 1 shl (z - 17)
            val lx = (x / f) % 16; val ly = 15 - (y / f) % 16
            for (c in cells) if ((c ushr 16) == lx && ((c ushr 8) and 255) == ly) for (k in 0 until f) out.add(f * (c and 255) + k)
        } else {
            val span = 1 shl (17 - z)
            val x0 = (x * span) % 16; val y0 = (y * span) % 16
            out.add(0)
            for (c in cells) {
                val cx = c ushr 16; val cy = (c ushr 8) and 255
                if (cx >= x0 && cx < x0 + span && 15 - cy >= y0 && 15 - cy < y0 + span) out.add((c and 255) shr (17 - z))
            }
        }
        return out.toList()
    }

    /** Style-100 z13 height-index cells (cached in RAM, fetched once otherwise); throws if Apple has no index there. */
    private fun indexCells(ix: Int, iy: Int): IntArray {
        val key = (ix.toLong() shl 32) or iy.toLong()
        return synchronized(metadataLock) { trimIndexesLocked(); indexCache.get(key) } ?: run {
            val body = appleTile(100, 13, ix, iy, 0)
            if (body.isEmpty()) throw IOException("no height index for 13/$ix/$iy")
            R3dCodec.heightCells(body, ix, iy).also {
                synchronized(metadataLock) {
                    val cap = INDEX_RAM_BYTES
                    // Zero-cell indexes need no retained payload; do not let zero-sized LRU entries bypass the bound.
                    if (it.isNotEmpty() && (cap == 0L || it.size.toLong() * 4L <= cap)) indexCache.put(key, it)
                    trimIndexesLocked()
                }
            }
        }
    }

    /** Purpose: type-75 "nothing below here" test for the iOS-style loader switch. iOS: a 4-byte answer is decoded as an
     *  empty marker (RasterTileResourceDecoder::decode 0x1b723fb88 L62-76, byte +0xA0 = 1); createLayerData 0x1b7544958
     *  L325-373 then caches tile->parent, and FlyoverTileDataLogic 0x1b6fc0384 drops pending requests at or below it.
     *  Our data's equivalent signal: no style-100 height-index cell covers this tile, so neither it nor any finer tile can
     *  have Flyover layers. Invocation: LiveFlyover loader worker after an empty tile (index normally already cached by
     *  loadTile). Contract: false when unsure (no index / IO error). Verification: source review; device UNVERIFIED. */
    fun subtreeEmpty(z: Int, x: Int, y: Int): Boolean {
        val cells = try { indexCells(x shr (z - 13), y shr (z - 13)) } catch (_: IOException) { return false }
        if (z >= 17) {
            val f = 1 shl (z - 17)
            val lx = (x / f) % 16; val ly = 15 - (y / f) % 16
            return cells.none { (it ushr 16) == lx && ((it ushr 8) and 255) == ly }
        }
        val span = 1 shl (17 - z)
        val x0 = (x * span) % 16; val y0 = (y * span) % 16
        return cells.none { val cx = it ushr 16; val cy = (it ushr 8) and 255; cx >= x0 && cx < x0 + span && 15 - cy >= y0 && 15 - cy < y0 + span }
    }

    // ---------------- whole tile ----------------
    /** Purpose: compare resource admission with identical full-quality tile decoding.
     * Invocation: LiveFlyover workers; resourcePriority null is Current. Contract: non-null
     * uses versioned leases/latest-plan priority; all heights still finish before decode and
     * publication. No progressive-rendering/active-HTTP parity claim. Verification: host tests
     * and parsing; Android/UI unbuilt. */
    /** Purpose: expose metadata-only phase boundaries to the test app's automatic tile trace.
     * Invocation: LiveFlyover loader, optional onStage observer. Contract: same fetch/cache/decode order and payloads;
     * observer runs synchronously on the existing worker, retains no payloads and changes no admission/cancellation.
     * Verification: caller/source parsing and instrumentation parity checks; real-device phase trace pending. */
    fun loadTile(z: Int, x: Int, y: Int, resourcePriority: Int? = null, onStage: ((String) -> Unit)? = null,
                 stillWanted: () -> Boolean = { true }): Tile? {
        val tf = System.nanoTime()
        onStage?.invoke("height-index")
        val hs = heightCandidates(z, x, y)
        onStage?.invoke("fetch")
        val got = if (resourcePriority == null) {
            hs.map { h -> fetchPool.submit { appleTileInfo(98, z, x, y, h) } }.map { it.get() }
        } else {
            val leases = ArrayList<ResourceRequestQueue<Fetched>.Lease>()
            try {
                for (h in hs) leases.add(acquireLayer(z, x, y, h, null, resourcePriority))
                leases.map { it.get() }
            } catch (_: java.util.concurrent.CancellationException) {
                throw NoLongerWanted((System.nanoTime() - tf) / 1_000_000, "resource queue stale")
            } finally { leases.forEach { it.close() } }
        }
        val fetchMs = (System.nanoTime() - tf) / 1_000_000
        val fetchInfo = got.joinToString(" ") { g ->
            "h${g.h}:${when (g.code) { -1 -> "disk"; -2 -> "memo"; 0 -> "200empty"; else -> g.code.toString() }}" +
                (if (g.code == -1 || g.code == -2) "" else "/${g.proto}") + " ${g.body.size / 1024}K ${g.ms}ms"
        }
        val bodies = got.map { it.h to it.body }
        val withData = got.filter { R3dCodec.isR3d(it.body) }.map { it.h }
        // Empty heights below the highest height with data contradict "nothing there" (logged per tile as gaps=).
        val gaps = if (withData.isEmpty()) emptyList() else got.filter { !R3dCodec.isR3d(it.body) && it.h < withData.max() }.map { it.h }
        if (gaps.isNotEmpty()) log("GAP tile $z/$x/$y: empty h=$gaps below data h=$withData [$fetchInfo]")
        if (!stillWanted()) throw NoLongerWanted(fetchMs, fetchInfo)
        val td = System.nanoTime()
        val layers = bodies.filter { R3dCodec.isR3d(it.second) }.sortedBy { it.first }
        if (layers.isEmpty()) { log("tile $z/$x/$y: no data in any of ${hs.size} heights [$fetchInfo]"); return null }
        val meshOn = FlyoverRules.int("MESH_DISK_CACHE", 1) == 1
        val meshFile = File(meshDir, "m_${z}_${x}_${y}" + (FlyoverRules.current.pinVersion[98]?.let { "_v$it" } ?: "") + ".bin")
        val meshSig = layers.joinToString(";") { (h, b) -> "$h:${b.size}:${java.util.zip.CRC32().apply { update(b) }.value}" }
        onStage?.invoke("mesh-read")
        if (meshOn) readMesh(meshFile, meshSig, hs, gaps, fetchInfo, fetchMs, td)?.let { onStage?.invoke("source-ready"); return it }
        onStage?.invoke("mesh-decode")
        val built = decodeLayers(z, x, y, hs, layers, gaps, fetchInfo, fetchMs, td, resourcePriority) ?: return null
        onStage?.invoke("mesh-write")
        if (meshOn) writeMesh(meshFile, meshSig, built)
        onStage?.invoke("source-ready")
        return built
    }

    /** Purpose: retain full-quality decode and forward A/B demand to fallback-version requests.
     * Invocation: loadTile after all heights finish. Contract: no partial publication; null
     * priority keeps baseline fallback. Verification: caller review/parsing; Android unbuilt. */
    private fun decodeLayers(z: Int, x: Int, y: Int, hs: List<Int>, layers: List<Pair<Int, ByteArray>>, gaps: List<Int>,
                             fetchInfo: String, fetchMs: Long, td: Long, resourcePriority: Int?): Tile? {
        val n = 1 shl z
        val clon = (x + 0.5) / n * 360.0 - 180.0
        val clat = Math.toDegrees(atan(sinh(Math.PI * (1 - 2 * (y + 0.5) / n))))
        val mLon = 111320.0 * cos(Math.toRadians(clat))
        val parts = ArrayList<Part>()
        val splatChunks = ArrayList<FloatArray>(); val splatColours = ArrayList<ByteArray>(); val splatGroup = ArrayList<Int>()
        var ground = Double.NaN
        fun decodeLayer(raw: ByteArray): Layer {
            val s = R3dCodec.dissect(raw)
            val heic = R3dCodec.findHeicPayloads(raw)
            return Layer(R3dCodec.georeference(raw), R3dCodec.decodeMesh(raw, s, heic.firstOrNull()), heic, R3dCodec.decodeSoup(raw, s),
                R3dCodec.splatShading(raw))
        }
        // Self-heal (2026-12-02): if a layer fails to decode at the requested Apple version, fetch that height again at
        // FlyoverRules.fallbackVersion (Apple keeps serving older versions; v1237 verified 2026-12-02) and decode that.
        val decoded = layers.map { (h, raw) ->
            try { decodeLayer(raw) } catch (e: R3dCodec.R3dError) {
                val rules = FlyoverRules.current
                val fb = rules.fallbackVersion[98]
                val usedV = rules.pinVersion[98] ?: styles[98]?.second
                if (fb == null || fb == usedV) throw e
                val again = if (resourcePriority == null) appleTileInfo(98, z, x, y, h, fb).body else {
                    val lease = try { acquireLayer(z, x, y, h, fb, resourcePriority) }
                    catch (_: java.util.concurrent.CancellationException) { throw NoLongerWanted(fetchMs, fetchInfo) }
                    try { lease.get().body }
                    catch (_: java.util.concurrent.CancellationException) { throw NoLongerWanted(fetchMs, fetchInfo) }
                    finally { lease.close() }
                }
                if (!R3dCodec.isR3d(again)) throw e
                log("FALLBACK tile $z/$x/$y h$h: '${e.message}' at v$usedV -> refetched v$fb (${again.size / 1024}K)")
                decodeLayer(again)
            }
        }
        fun enu(g: DoubleArray, p: FloatArray): DoubleArray {      // xyz local (count*3) -> east,north,h (count*3)
            val out = DoubleArray(p.size)
            for (i in 0 until p.size / 3) {
                val lx = p[3 * i].toDouble(); val ly = p[3 * i + 1].toDouble(); val lz = p[3 * i + 2].toDouble()
                val ex = g[9] + g[0] * lx + g[1] * ly + g[2] * lz
                val ey = g[10] + g[3] * lx + g[4] * ly + g[5] * lz
                val ez = g[11] + g[6] * lx + g[7] * ly + g[8] * lz
                val pp = Math.hypot(ex, ey); val th = Math.atan2(ez * A, pp * B)
                val lat = Math.atan2(ez + EP2 * B * Math.pow(Math.sin(th), 3.0), pp - E2 * A * Math.pow(Math.cos(th), 3.0))
                val lon = Math.atan2(ey, ex)
                val h = pp / Math.cos(lat) - A / sqrt(1 - E2 * Math.sin(lat) * Math.sin(lat))
                out[3 * i] = (Math.toDegrees(lon) - clon) * mLon
                out[3 * i + 1] = (Math.toDegrees(lat) + northCorrM / 111320.0 - clat) * 111320.0
                out[3 * i + 2] = h
            }
            return out
        }
        val groups = ArrayList<FloatArray>()
        for (layer in decoded) {
            val g = layer.g; val mesh = layer.mesh; val heic = layer.heic; val soup = layer.soup
            var layerHMin = Double.POSITIVE_INFINITY; var layerHMax = Double.NEGATIVE_INFINITY   // raw h, mesh + splats
            if (mesh != null && heic.isNotEmpty()) {
                val e = enu(g, mesh.positions)
                for (i in 0 until e.size / 3) { layerHMin = min(layerHMin, e[3 * i + 2]); layerHMax = max(layerHMax, e[3 * i + 2]) }
                if (ground.isNaN()) ground = percentile2(DoubleArray(e.size / 3) { e[3 * it + 2] })
                val v = FloatArray(mesh.faces.size * 5)
                for (c in mesh.faces.indices) {
                    val p = mesh.faces[c]; val t = mesh.uvIndices[c]
                    v[5 * c] = e[3 * p].toFloat(); v[5 * c + 1] = e[3 * p + 1].toFloat(); v[5 * c + 2] = (e[3 * p + 2] - ground).toFloat()
                    v[5 * c + 3] = frac(mesh.uv[2 * t]); v[5 * c + 4] = frac(mesh.uv[2 * t + 1])
                }
                parts.add(Part(v, mesh.faces.size, heic[0]))
            }
            if (soup.count > 0 && groups.size >= MAX_SPLAT_GROUPS) log("splat layer dropped: tile $z/$x/$y has more than $MAX_SPLAT_GROUPS splat layers")
            else if (soup.count > 0) {
                val e = enu(g, soup.xyz)
                val keep = ArrayList<Int>()
                val rgba = ByteArray(soup.count * 4)
                for (i in 0 until soup.count) {
                    for ((slot, ch) in intArrayOf(1, 2, 3, 0).withIndex()) {
                        val sc = soup.attrs[8 * i + ch] * 255f
                        rgba[4 * i + slot] = (if (sc.isFinite()) sc.toLong() and 255 else 0).toByte()
                    }
                    if (rgba[4 * i + 3] != 0.toByte()) keep.add(i)
                }
                val pos = FloatArray(keep.size * 9); val col = ByteArray(keep.size * 4)
                for ((k, i) in keep.withIndex()) {
                    for (j in 0 until 9) pos[9 * k + j] = e[9 * i + j].toFloat()
                    System.arraycopy(rgba, 4 * i, col, 4 * k, 4)
                }
                // This layer's alpha constants (Apple SplatConstants): alphaConcentration = c, alphaPreFactor =
                // powf(base, c), handed to the fragment stage as half floats (splat_vertex AIR: fptrunc to half).
                val sh = layer.shading?.takeIf { it[0].isFinite() && it[1].isFinite() && it[0] > 0f && it[0] <= 16f && it[1] > 0f }
                if (sh == null) log("splat shading constants not found in a layer of $z/$x/$y; using Apple's observed c=1.5 base=28")
                val c = sh?.get(0) ?: 1.5f; val base = sh?.get(1) ?: 28f
                for (i in 0 until pos.size / 3) { layerHMin = min(layerHMin, pos[3 * i + 2].toDouble()); layerHMax = max(layerHMax, pos[3 * i + 2].toDouble()) }
                // firstVert/vertCount/zMin/zMax are filled in below (needs all chunks and the tile ground).
                groups.add(floatArrayOf(toHalf(c), toHalf(base.toDouble().pow(c.toDouble()).toFloat()), 0f, 0f,
                    layerHMin.toFloat(), layerHMax.toFloat()))
                splatChunks.add(pos); splatColours.add(col); splatGroup.add(groups.size - 1)
            }
        }
        if (ground.isNaN()) {
            val hs2 = splatChunks.flatMap { c -> (0 until c.size / 3).map { c[3 * it + 2].toDouble() } }
            if (hs2.isEmpty()) return null
            ground = percentile2(hs2.toDoubleArray())
        }
        val verts = splatChunks.sumOf { it.size / 3 }
        var first = 0
        for ((ci, pos) in splatChunks.withIndex()) {
            val gr = groups[splatGroup[ci]]
            gr[2] = first.toFloat(); gr[3] = (pos.size / 3).toFloat(); first += pos.size / 3
            gr[4] = (gr[4] - ground).toFloat(); gr[5] = (gr[5] - ground).toFloat()
        }
        val sb = java.nio.ByteBuffer.allocate(verts * SPLAT_STRIDE).order(java.nio.ByteOrder.LITTLE_ENDIAN)
        for ((ci, pos) in splatChunks.withIndex()) {
            val col = splatColours[ci]; val grp = splatGroup[ci].toByte()
            for (v in 0 until pos.size / 3) {
                sb.putFloat(pos[3 * v]); sb.putFloat(pos[3 * v + 1]); sb.putFloat((pos[3 * v + 2] - ground).toFloat())
                val t = v / 3; sb.put(col, 4 * t, 4)
                sb.put(grp); sb.put(0); sb.put(0); sb.put(0)
            }
        }
        if (parts.isEmpty() && verts == 0) return null
        return Tile(clat, clon, parts, sb.array(), verts, groups.fold(FloatArray(0)) { acc, gr -> acc + gr }, hs, layers.map { it.first }, ground,
            fetchInfo, fetchMs, (System.nanoTime() - td) / 1_000_000, gaps)
    }

    /**
     * Saved Tile -> Tile, or null (missing, other decoder version, raw bodies changed = sig differs, or unreadable; a bad
     * file is deleted). Layout (little-endian): magic, MESH_CACHE_VER, sig, centre, ground, parts (count, verts, heic),
     * splats, splatVerts, splatGroups, layer heights. heights/gaps/fetchInfo come from this load, not the file.
     */
    private fun readMesh(f: File, sig: String, hs: List<Int>, gaps: List<Int>, fetchInfo: String, fetchMs: Long, td: Long): Tile? {
        if (!f.exists()) { nMeshMiss.incrementAndGet(); return null }
        return try {
            val bb = java.nio.ByteBuffer.wrap(f.readBytes()).order(java.nio.ByteOrder.LITTLE_ENDIAN)
            if (bb.int != MESH_MAGIC || bb.int != MESH_CACHE_VER) { f.delete(); nMeshMiss.incrementAndGet(); return null }
            val sb = ByteArray(bb.int); bb.get(sb)
            if (String(sb, Charsets.UTF_8) != sig) { nMeshMiss.incrementAndGet(); return null }   // raw bodies changed: rebuild
            val clat = bb.double; val clon = bb.double; val ground = bb.double
            val parts = ArrayList<Part>()
            repeat(bb.int) {
                val count = bb.int
                val v = FloatArray(bb.int); bb.asFloatBuffer().get(v); bb.position(bb.position() + v.size * 4)
                val heic = ByteArray(bb.int); bb.get(heic)
                parts.add(Part(v, count, heic))
            }
            val splats = ByteArray(bb.int); bb.get(splats)
            val splatVerts = bb.int
            val groups = FloatArray(bb.int); bb.asFloatBuffer().get(groups); bb.position(bb.position() + groups.size * 4)
            val layerHs = List(bb.int) { bb.int }
            f.setLastModified(System.currentTimeMillis())   // LRU stamp for the size cap
            val ms = (System.nanoTime() - td) / 1_000_000
            nMeshHit.incrementAndGet(); meshReadMsSum.addAndGet(ms)
            Tile(clat, clon, parts, splats, splatVerts, groups, hs, layerHs, ground, "$fetchInfo mesh:disk", fetchMs, ms, gaps)
        } catch (e: Exception) {
            f.delete(); nMeshMiss.incrementAndGet()
            log("mesh cache read failed ${f.name}: ${e.javaClass.simpleName} ${e.message} (deleted, decoding instead)")
            null
        }
    }

    /** Tile -> file (tmp + rename, so a crash never leaves a half file); every 32 writes trims the folder to MESH_CACHE_MB. */
    private fun writeMesh(f: File, sig: String, t: Tile) {
        try {
            val sigB = sig.toByteArray(Charsets.UTF_8)
            var size = 4 + 4 + 4 + sigB.size + 24 + 4 + 4 + t.splats.size + 4 + 4 + t.splatGroups.size * 4 + 4 + t.layers.size * 4
            for (p in t.parts) size += 4 + 4 + p.verts.size * 4 + 4 + p.heic.size
            val bb = java.nio.ByteBuffer.allocate(size).order(java.nio.ByteOrder.LITTLE_ENDIAN)
            bb.putInt(MESH_MAGIC); bb.putInt(MESH_CACHE_VER); bb.putInt(sigB.size); bb.put(sigB)
            bb.putDouble(t.centreLat); bb.putDouble(t.centreLon); bb.putDouble(t.ground)
            bb.putInt(t.parts.size)
            for (p in t.parts) {
                bb.putInt(p.count); bb.putInt(p.verts.size); bb.asFloatBuffer().put(p.verts); bb.position(bb.position() + p.verts.size * 4)
                bb.putInt(p.heic.size); bb.put(p.heic)
            }
            bb.putInt(t.splats.size); bb.put(t.splats); bb.putInt(t.splatVerts)
            bb.putInt(t.splatGroups.size); bb.asFloatBuffer().put(t.splatGroups); bb.position(bb.position() + t.splatGroups.size * 4)
            bb.putInt(t.layers.size); for (h in t.layers) bb.putInt(h)
            check(bb.position() == size) { "mesh cache size mismatch ${bb.position()} != $size" }
            val tmp = File(meshDir, f.name + "." + Thread.currentThread().id + ".tmp")
            tmp.writeBytes(bb.array()); if (!tmp.renameTo(f)) tmp.delete()
            if (nMeshWrite.incrementAndGet() % 32 == 0) trimMeshCache()
        } catch (e: Exception) { log("mesh cache write failed ${f.name}: ${e.javaClass.simpleName} ${e.message}") }
    }

    // STORAGE (user 2026-12-02: phone showed 979 MB cache; "use less storage", "clear when Flyover is off").
    // Raw downloads (rawDir) were never trimmed. Now: capped at live FLYOVER_RAW_CACHE_MB (default 300), least recently
    // used first (a disk hit refreshes the file's time), checked every 64 writes; and clearDiskCache() empties both
    // Flyover folders when Flyover is switched off (LiveFlyover.clearDiskCache, live FLYOVER_CLEAR_ON_OFF).
    private val nRawWrite = AtomicInteger()
    private fun trimRawCache() {
        val cap = FlyoverRules.int("FLYOVER_RAW_CACHE_MB", 300) * 1_000_000L
        val files = rawDir.listFiles()?.filter { it.name.endsWith(".bin") } ?: return
        var total = files.sumOf { it.length() }
        if (total <= cap) return
        var deleted = 0
        for (f in files.sortedBy { it.lastModified() }) { if (total <= cap * 8 / 10) break; total -= f.length(); if (f.delete()) deleted++ }
        log("raw cache trimmed: deleted $deleted least-recently-used files, now ${total / 1_000_000} MB (cap ${cap / 1_000_000} MB)")
    }
    /** Deletes every cached Flyover file (raw downloads + decoded meshes); returns the bytes freed. */
    fun clearDiskCache(): Long {
        var freed = 0L; var n = 0
        for (dir in listOf(rawDir, meshDir)) dir.listFiles()?.forEach { val len = it.length(); if (it.delete()) { freed += len; n++ } }
        log("disk cache cleared: $n files, ${freed / 1_000_000} MB")
        return freed
    }

    private fun trimMeshCache() {
        val cap = FlyoverRules.int("MESH_CACHE_MB", 500) * 1_000_000L
        val files = meshDir.listFiles()?.filter { it.name.endsWith(".bin") } ?: return
        var total = files.sumOf { it.length() }
        if (total <= cap) return
        var deleted = 0
        for (f in files.sortedBy { it.lastModified() }) { if (total <= cap * 8 / 10) break; total -= f.length(); if (f.delete()) deleted++ }
        log("mesh cache trimmed: deleted $deleted oldest files, now ${total / 1_000_000} MB (cap ${cap / 1_000_000} MB)")
    }

    /** One decoded height layer of a tile. shading = R3dCodec.splatShading (null if the layout differs). */
    private class Layer(val g: DoubleArray, val mesh: R3dCodec.Mesh?, val heic: List<ByteArray>, val soup: R3dCodec.Soup,
                        val shading: FloatArray?)

    /**
     * Round to IEEE half precision, ties to even (Apple's splat_vertex fptruncs alphaPreFactor/alphaConcentration to half).
     * Pure JVM on purpose (this file runs in the box JVM test). Normal half range only; values outside it are returned
     * unchanged (c and alphaPreFactor are ~1.5 and ~148).
     */
    internal fun toHalf(v: Float): Float {
        val b = v.toRawBits(); val abs = b and 0x7fffffff
        if (abs < 0x38800000 || abs > 0x477fefff) return v
        val r = abs + 0xfff + ((abs ushr 13) and 1)
        return Float.fromBits((b and Int.MIN_VALUE) or (r and 0x7fffe000))
    }

    private fun frac(v: Float): Float { val f = v - Math.floor(v.toDouble()).toFloat(); return if (f >= 1f) 0f else f }
    private fun percentile2(a: DoubleArray): Double {
        a.sort(); val pos = 0.02 * (a.size - 1); val lo = pos.toInt(); val hi = minOf(lo + 1, a.size - 1)
        return a[lo] + (a[hi] - a[lo]) * (pos - lo)
    }

    companion object {
        const val MANIFEST_URL = "https://gspe35-ssl.ls.apple.com/geo_manifest/dynamic/config?application=geod&application_version=1&country_code=US&hardware=iPhone17,1&os=ios&os_build=24B156&os_version=27.2.1"
        const val SALT = "4cjLaD4jGRwlQ9U"
        const val EMPTY_TTL_MS = 10 * 60_000L        // a "nothing here" answer is asked again after this long
        const val EMPTY_RECHECK_EVERY = 10           // every 10th empty answer is re-asked once ...
        const val EMPTY_RECHECK_DELAY_MS = 60_000L   // ... a minute later, and the result is logged
        const val SLICE_HISTORY_MAX = 20_000         // bad-slice history entries kept for SLICE-RECOVERED lines
        const val SPLAT_STRIDE = 20         // bytes per splat corner in Tile.splats
        const val GROUP_FLOATS = 6          // floats per entry of Tile.splatGroups
        const val MAX_SPLAT_GROUPS = 24     // splat layers per tile (shader uniform array size); Apple serves <= 16 heights
        const val MESH_MAGIC = 0x3148534D         // "MSH1" little-endian, decoded-mesh cache file
        const val MESH_CACHE_VER = 1              // bump whenever decoding/Tile layout changes (old files then rebuild)
        const val NORTH_CORR_M = 3.1        // measured Apple->Google offset (4 methods agree): mesh 3.1 m north
        private const val A = 6378137.0
        private const val F = 1 / 298.257223563
        private const val E2 = F * (2 - F)
        private const val B = A * (1 - F)
        private const val EP2 = (A * A - B * B) / (B * B)
    }
}
