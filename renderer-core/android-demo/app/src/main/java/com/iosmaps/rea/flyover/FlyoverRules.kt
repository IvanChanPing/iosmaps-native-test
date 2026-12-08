package com.iosmaps.rea.flyover

import java.io.File
import java.net.HttpURLConnection
import java.net.URL
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Purpose: refresh Flyover format rules from this public repository without a private server dependency.
 * Invocation: refreshOnce at app startup; existing rule and tuning lookups are unchanged.
 * Contract: one background fetch with 4 s timeouts, validated cache and built-in fallback.
 * GitHub serves renderer-core/flyover-rules.json; map tiles are fetched directly from Apple.
 * The JSON supplies georeference markers, version pins/fallbacks and numeric tuning values.
 * Verification: public JSON parsed before publication; GitHub compilation checks the app integration.
 */
object FlyoverRules {
    class Rules(
        val rulesVersion: Int,
        val georefMarkers: List<ByteArray>,
        val pinVersion: Map<Int, Long>,
        val fallbackVersion: Map<Int, Long>,
        val source: String,
        /** Live tunables (user 2026-12-02 "live toggles"): name -> number, read by FlyoverTileOverlay's settings. */
        val tune: Map<String, Double> = emptyMap(),
    )

    val DEFAULT = Rules(
        rulesVersion = 0,
        georefMarkers = listOf(byteArrayOf(1, 1, 0, 1, 0x6a)),
        pinVersion = emptyMap(),
        fallbackVersion = mapOf(98 to 1237L, 100 to 1237L),
        source = "built-in",
        // Purpose: native daytime 3D lighting defaults before remote/cache rules.
        // Invocation: renderer tune lookup. Contract: MAP never samples these keys;
        // negative AO U/Q/C selects reported port equivalents until native calibration.
        // Verification: source/default parity with flyover-rules.json and host shaders.
        tune = mapOf(
            "TESTAPP_GPU_UPLOAD_METHOD" to 0.0,
            "TESTAPP_SURFACE_STEEPNESS_FACTOR" to 0.0,
            "TESTAPP_LIGHTING" to 1.0,
            "TESTAPP_LIGHT_AZIMUTH" to 270.0, "TESTAPP_LIGHT_ALTITUDE" to 70.0,
            "TESTAPP_LIGHT_AZIMUTH_LOW" to 240.0, "TESTAPP_LIGHT_ALTITUDE_LOW" to 65.0,
            "TESTAPP_LIGHT_COLOUR" to 14606046.0, "TESTAPP_AMBIENT_COLOUR" to 11842740.0,
            "TESTAPP_AO" to 1.0, "TESTAPP_AO_RADIUS" to 0.07, "TESTAPP_AO_INTENSITY" to 0.5,
            "TESTAPP_AO_U" to -1.0, "TESTAPP_AO_Q" to -1.0, "TESTAPP_AO_C" to -1.0,
        ),
    )

    const val URL_RULES = "https://raw.githubusercontent.com/IvanChanPing/iosmaps-native-test/main/renderer-core/flyover-rules.json"

    @Volatile var current: Rules = DEFAULT
        private set

    /** Human-readable status identifies repository, cache or built-in rules and any refresh error. */
    @Volatile var status: String = "rules v0 built-in"
        private set

    private val started = AtomicBoolean(false)

    /** Purpose: publish the one upload preference atomically at a frame boundary.
     * Invocation: Map's GPU upload chooser, saved startup choice and rule application.
     * Contract: integral 0..4 only; an explicit session choice outranks late cache/network
     * responses. Other tuning keys retain their existing once/process behavior. Listeners
     * only schedule work; they never perform GL calls on the publishing thread.
     * Verification: host selection tests and Java/Kotlin source checks; phone taps deferred.
     */
    class UploadSelection(val method: Int, val revision: Long, val origin: String)
    @Volatile var uploadSelection = UploadSelection(0, 0, "startup")
        private set
    private var uploadOverride: Int? = null
    private val uploadListeners = java.util.concurrent.CopyOnWriteArrayList<Runnable>()

    fun addUploadListener(listener: Runnable) { uploadListeners.addIfAbsent(listener) }
    fun removeUploadListener(listener: Runnable) { uploadListeners.remove(listener) }

    @Synchronized fun setUploadMethod(value: Double, origin: String): Boolean {
        if (!value.isFinite() || value !in 0.0..4.0 || value != value.toInt().toDouble()) return false
        uploadOverride = value.toInt()
        publishUpload(value.toInt(), origin)
        return true
    }

    private fun publishUpload(value: Int, origin: String) {
        val previous = uploadSelection
        uploadSelection = UploadSelection(value, previous.revision + 1, origin)
        uploadListeners.forEach { it.run() }
    }

    /** Live setting lookups (rules "tune" object, else the caller's built-in default). */
    fun int(key: String, def: Int): Int = if (key == "TESTAPP_GPU_UPLOAD_METHOD") uploadSelection.method else current.tune[key]?.toInt() ?: def
    fun long(key: String, def: Long): Long = if (key == "TESTAPP_GPU_UPLOAD_METHOD") uploadSelection.method.toLong() else current.tune[key]?.toLong() ?: def
    fun dbl(key: String, def: Double): Double = if (key == "TESTAPP_GPU_UPLOAD_METHOD") uploadSelection.method.toDouble() else current.tune[key] ?: def

    /** Once per process (= per app open). Never blocks the caller. */
    fun refreshOnce(filesDir: File, log: (String) -> Unit = {}) {
        if (!started.compareAndSet(false, true)) return
        Thread({
            val cache = File(filesDir, "flyover-rules.json")
            runCatching { if (cache.exists()) apply(parse(cache.readText(), "cache")) }
                .onFailure { log("flyover rules cache unreadable: ${it.message}") }
            val remoteNote = runCatching {
                val c = URL(URL_RULES).openConnection() as HttpURLConnection
                c.connectTimeout = 4000; c.readTimeout = 4000
                try {
                    if (c.responseCode != 200) error("HTTP ${c.responseCode}")
                    val text = c.inputStream.bufferedReader().use { it.readText() }
                    val r = parse(text, "repository")            // validate before saving
                    apply(r)
                    val tmp = File(filesDir, "flyover-rules.json.tmp"); tmp.writeText(text); tmp.renameTo(cache)
                    "ok"
                } finally { c.disconnect() }
            }.getOrElse { "${it.javaClass.simpleName}: ${it.message}" }
            val r = current
            status = "rules v${r.rulesVersion} from ${r.source}" + (if (remoteNote == "ok") "" else " (repository: $remoteNote)") +
                " markers=${r.georefMarkers.joinToString("|") { it.toHex() }} pin=${r.pinVersion} fallback=${r.fallbackVersion} tune=${r.tune}"
            log("flyover $status")
        }, "flyover-rules").apply { isDaemon = true }.start()
    }

    /** Cache is applied first, then the validated repository copy, including intentional rule rollbacks. */
    @Synchronized private fun apply(r: Rules) {
        current = r
        if (uploadOverride == null) publishUpload((r.tune["TESTAPP_GPU_UPLOAD_METHOD"] ?: 0.0).toInt(), "startup")
    }

    /** Strict parse; throws on anything malformed so a bad file never replaces good rules. */
    fun parse(text: String, source: String): Rules {
        val o = org.json.JSONObject(text)
        val ver = o.getInt("rulesVersion")
        val ma = o.getJSONArray("georefMarkers")
        val markers = (0 until ma.length()).map { hex(ma.getString(it)) }
        require(markers.isNotEmpty() && markers.all { it.size in 3..16 }) { "bad georefMarkers" }
        fun versions(key: String): Map<Int, Long> {
            val m = HashMap<Int, Long>()
            val j = o.optJSONObject(key) ?: return m
            for (k in j.keys()) { if (j.isNull(k)) continue; val v = j.getLong(k); require(v > 0) { "bad $key" }; m[k.toInt()] = v }
            return m
        }
        val tune = HashMap<String, Double>()
        o.optJSONObject("tune")?.let { j -> for (k in j.keys()) { val v = j.getDouble(k); require(v.isFinite()) { "bad tune.$k" }; tune[k] = v } }
        tune["TESTAPP_GPU_UPLOAD_METHOD"]?.let { v ->
            require(v in 0.0..4.0 && v == v.toInt().toDouble()) { "bad tune.TESTAPP_GPU_UPLOAD_METHOD" }
        }
        return Rules(ver, markers, versions("pinVersion"), versions("fallbackVersion"), source, tune)
    }

    private fun hex(s: String): ByteArray {
        val t = s.replace(" ", ""); require(t.length % 2 == 0 && t.all { it.isDigit() || it.lowercaseChar() in 'a'..'f' }) { "bad hex" }
        return ByteArray(t.length / 2) { t.substring(2 * it, 2 * it + 2).toInt(16).toByte() }
    }

    private fun ByteArray.toHex() = joinToString("") { "%02x".format(it) }
}
