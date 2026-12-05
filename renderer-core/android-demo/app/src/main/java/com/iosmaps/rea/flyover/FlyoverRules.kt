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
        // negative AO radius/intensity selects scene; negative U/Q/C selects the
        // camera-derived values. Negative sky colours select the generated day STYL.
        // Verification: source/default parity with flyover-rules.json and host shaders.
        tune = mapOf(
            "TESTAPP_SURFACE_STEEPNESS_FACTOR" to 0.0,
            "TESTAPP_LIGHTING" to 1.0,
            "TESTAPP_LIGHT_AZIMUTH" to 270.0, "TESTAPP_LIGHT_ALTITUDE" to 70.0,
            "TESTAPP_LIGHT_AZIMUTH_LOW" to 240.0, "TESTAPP_LIGHT_ALTITUDE_LOW" to 65.0,
            "TESTAPP_LIGHT_COLOUR" to 14606046.0, "TESTAPP_AMBIENT_COLOUR" to 11842740.0,
            "TESTAPP_AO" to 1.0, "TESTAPP_AO_RADIUS" to -1.0, "TESTAPP_AO_INTENSITY" to -1.0,
            "TESTAPP_AO_MIN_RADIUS" to 0.01, "TESTAPP_AO_MIN_INTENSITY" to 0.01,
            "TESTAPP_SHADOW_INTENSITY" to -1.0,
            "TESTAPP_SHADOW_SCALE" to 0.25, "TESTAPP_SHADOW_MODE_SCALE" to 2.0/3.0,
            "TESTAPP_SHADOW_EXPONENT" to -50.0,
            "TESTAPP_SHADOW_FADE_START" to 1.5, "TESTAPP_SHADOW_FADE_SPAN" to 0.5,
            "TESTAPP_TREE_SHADOW_CAST" to 0.0,
            "TESTAPP_GROUND_UPLOAD_MS" to 4.0,
            // Native RibbonStyle: negative width/metric select material/tile values.
            "TESTAPP_RIBBON_WIDTH_M" to -1.0, "TESTAPP_RIBBON_DEFAULT_WIDTH_M" to 0.2,
            "TESTAPP_RIBBON_UNITS_PER_METRE" to -1.0, "TESTAPP_RIBBON_V_SCALE" to 1.0,
            "TESTAPP_RIBBON_ELEVATION_M" to 0.0, "TESTAPP_RIBBON_EPSILON_SQ" to 1e-10,
            "TESTAPP_RIBBON_TEXTURES" to 1.0,
            "TESTAPP_LIGHT_ATTENUATION_START" to 0.1, "TESTAPP_LIGHT_ATTENUATION_SPAN" to 0.1,
            "TESTAPP_LIGHT_ATTENUATION_SCALE" to 10.0,
            "TESTAPP_AO_U" to -1.0, "TESTAPP_AO_Q" to -1.0, "TESTAPP_AO_C" to -1.0,
            "TESTAPP_STYLE_RENDER_SCALE" to 1.0, "TESTAPP_STYLE_REFERENCE_WIDTH" to 512.0,
            "TESTAPP_GROUND_FOG" to 1.0, "TESTAPP_FOG_RANGE_K" to 1.0309277772903442,
            "TESTAPP_SKY_TOP" to -1.0, "TESTAPP_SKY_BOTTOM" to -1.0,
            // Native SSAO defaults; negative style values use the generated STYL asset.
            "TESTAPP_SSAO" to 1.0, "TESTAPP_SSAO_INTENSITY" to -1.0,
            "TESTAPP_SSAO_TOP_DOWN" to -1.0, "TESTAPP_SSAO_RADIUS" to -1.0, "TESTAPP_SSAO_TINT" to -1.0,
            "TESTAPP_SSAO_PITCH_SCALE" to 12.73239517211914, "TESTAPP_SSAO_RADIUS_SCALE" to 20.0,
            "TESTAPP_SSAO_SCALE" to 0.4, "TESTAPP_DEPTH_SCALE" to 0.8,
            "TESTAPP_SSAO_BIAS" to 0.02, "TESTAPP_SSAO_DEPTH_THRESHOLD" to 5.0,
            "TESTAPP_SSAO_FALLOFF" to 40.0, "TESTAPP_SSAO_MAX_DISTANCE" to 0.04,
            "TESTAPP_SSAO_MAX_INTENSITY" to 1.0, "TESTAPP_SSAO_BLURRINESS" to 4.0,
            "TESTAPP_SSAO_DEPTH_BLURRINESS" to 0.1, "TESTAPP_SSAO_BLUR" to 1.0,
            "TESTAPP_SSAO_HIGH_COUNT" to 1.0, "TESTAPP_SSAO_DEPTH_AWARE_BLUR" to 0.0,
            "TESTAPP_SSAO_BLUR_SIZE" to 1.0, "TESTAPP_SSAO_MIN_INTENSITY" to 0.01,
            "TESTAPP_SSAO_METRES_PER_PIXEL" to -1.0,
            "TESTAPP_SSAO_RECONSTRUCTION_SCALE" to 1000.0, "TESTAPP_SSAO_DISTANCE_SCALE" to 0.0010000000474974513,
            "TESTAPP_SSAO_GAIN" to 1.75, "TESTAPP_SSAO_DIAGONAL_SCALE" to 0.7070000171661377,
            "TESTAPP_SSAO_NOISE_EPSILON" to 0.000010013580322265625,
        ),
    )

    const val URL_RULES = "https://raw.githubusercontent.com/IvanChanPing/iosmaps-native-test/main/renderer-core/flyover-rules.json"

    @Volatile var current: Rules = DEFAULT
        private set

    /** Human-readable status identifies repository, cache or built-in rules and any refresh error. */
    @Volatile var status: String = "rules v0 built-in"
        private set

    private val started = AtomicBoolean(false)

    /** Live setting lookups (rules "tune" object, else the caller's built-in default). */
    fun int(key: String, def: Int): Int = current.tune[key]?.toInt() ?: def
    fun long(key: String, def: Long): Long = current.tune[key]?.toLong() ?: def
    fun dbl(key: String, def: Double): Double = current.tune[key] ?: def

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
    private fun apply(r: Rules) { current = r }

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
        return Rules(ver, markers, versions("pinVersion"), versions("fallbackVersion"), source, tune)
    }

    private fun hex(s: String): ByteArray {
        val t = s.replace(" ", ""); require(t.length % 2 == 0 && t.all { it.isDigit() || it.lowercaseChar() in 'a'..'f' }) { "bad hex" }
        return ByteArray(t.length / 2) { t.substring(2 * it, 2 * it + 2).toInt(16).toByte() }
    }

    private fun ByteArray.toHex() = joinToString("") { "%02x".format(it) }
}
