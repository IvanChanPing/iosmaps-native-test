package com.iosmaps.core

import android.content.res.AssetManager
import android.graphics.BitmapRegionDecoder
import android.graphics.Typeface
import java.nio.ByteBuffer
import java.nio.ByteOrder
import org.json.JSONArray
import org.json.JSONObject

/** Purpose: bind original tag31 kind/caption to Apple's map/override/region/config artwork and declared fonts.
 * Invocation: MapTextPlatform tile/raster workers. Contract:2673 kinds,18 text overrides,890 available light-size backgrounds;
 * two bounded PNG pages and immutable metadata/fonts load once. No asset network, Activity or render-thread IO.
 * Visual: original regional shield pixels with source caption/font/ink. Caption centering/fit in the new native pass and Android antialiasing
 * are application layout policy, not native pixel parity. Unavailable native variants never receive substitute art.
 * Verification: Actions original shield refs, asset/hash/bounds checks, cache roundtrip and actual tour submissions. */
internal object CoreShields {
    private data class Caption(val font: Int, val size: Float, val ink: Int,
        val stroke: Float, val outline: Int, val x: Float, val baseline: Float)
    private data class Style(val id: Int, val background: IntArray, val captions: List<Caption>)
    // Pages stay compressed in region decoders (~1.5 MB of PNG bytes instead of ~7.6 MB decoded); a background is decoded
    // on its first use and kept by the native artwork cache, like CoreArtwork's icons.
    private data class Source(val index: JSONObject, val pages: List<BitmapRegionDecoder>, val styles: Map<Long, Style>, val faces: List<Typeface>)
    private data class Layout(val source: Source, val style: Style, val text: String, val width: Int, val height: Int)
    @Volatile private var source: Source? = null
    private val unavailable = HashSet<String>()

    @Synchronized fun initialize(assets: AssetManager) {
        if (source != null) return
        // Packaged identities are checked in CI; boot only decodes the data needed by rendering.
        val index = JSONObject(CoreArtwork.readAsset(assets, "shield-index.json").toString(Charsets.UTF_8))
        require(index.getInt("version") == 1 && index.getInt("raster_scale") == 2 &&
            index.getJSONObject("kinds").length() == 2673 && index.getJSONObject("overrides").length() == 18)
        val fonts = HashMap<String, Typeface>()
        val loaded = HashMap<String, Typeface>()
        val names = index.getJSONObject("fonts")
        for (name in names.keys()) {
            val path = names.getString(name)
            fonts[name] = loaded.getOrPut(path) {
                Typeface.createFromAsset(assets, path)
            }
        }
        val pages = ArrayList<BitmapRegionDecoder>()
        try {
            val backgrounds = index.getJSONArray("backgrounds")
            for (i in 0 until backgrounds.length()) {
                val row = backgrounds.getJSONObject(i)
                val bytes = CoreArtwork.readAsset(assets, row.getString("file"))
                val bitmap = BitmapRegionDecoder.newInstance(bytes, 0, bytes.size)
                pages.add(bitmap)
                require(bitmap.width == row.getInt("width") && bitmap.height == row.getInt("height"))
            }
            val faces = ArrayList<Typeface>()
            val faceIds = HashMap<String, Int>()
            val styles = HashMap<Long, Style>()
            val parts = index.getJSONArray("styles")
            for (i in 0 until parts.length()) {
                val part = parts.getJSONObject(i)
                val records = JSONArray(CoreArtwork.readAsset(assets, part.getString("file")).toString(Charsets.UTF_8))
                require(records.length() == part.getInt("count"))
                for (j in 0 until records.length()) {
                    val row = records.getJSONObject(j)
                    val background = row.getJSONArray("background")
                    require(background.length() == 5)
                    val rect = IntArray(5) { background.getInt(it) }
                    require(rect[0] in pages.indices && rect[1] >= 0 && rect[2] >= 0 && rect[3] > 0 && rect[4] > 0 &&
                        rect[1] + rect[3] <= pages[rect[0]].width && rect[2] + rect[4] <= pages[rect[0]].height)
                    val captions = ArrayList<Caption>()
                    val layers = row.getJSONArray("layers")
                    for (k in 0 until layers.length()) {
                        val layer = layers.getJSONArray(k)
                        if (layer.getInt(0) != 3) continue // source image/path layers are already baked, info does not draw
                        val p = layer.getJSONObject(2)
                        val size = number(p, 22)
                        if (size <= 0) continue
                        val name = p.optString("24").let { hex(it).toString(Charsets.UTF_8).trimEnd('\u0000').removePrefix("%!") }
                        val font = faceIds.getOrPut(name) {
                            val descriptor = name.lowercase(java.util.Locale.ROOT)
                            val weight = when { "semibold" in descriptor -> 600; "bold" in descriptor || "heavy" in descriptor || "black" in descriptor -> 700; "medium" in descriptor -> 500; else -> 400 }
                            val face = fonts[name] ?: Typeface.create(Typeface.create(
                                if("rounded" in descriptor) "sans-serif-rounded" else "sans-serif",Typeface.NORMAL),weight,false)
                            val existing = faces.indexOf(face)
                            if(existing >= 0) 10000 + existing else { faces.add(face); 10000 + faces.lastIndex }
                        }
                        val point = vector(p, 31)
                        captions.add(Caption(font, size, color(p, 5, android.graphics.Color.BLACK),
                            number(p, 2), color(p, 6, android.graphics.Color.BLACK), point[0], point[1]))
                    }
                    require(styles.put(row.getLong("id"), Style(row.getInt("id"), rect, captions)) == null)
                }
            }
            require(styles.size == index.getInt("selected_count") && styles.size == 890)
            source = Source(index, pages, styles, faces)
            NativeCore.log("shield artwork loaded kinds=2673 overrides=18 styles=${styles.size} pages=${pages.size}")
        } catch (failure: Exception) {
            pages.forEach { it.recycle() }
            throw failure
        }
    }

    private fun hex(value: String): ByteArray {
        require(value.length % 2 == 0)
        return ByteArray(value.length / 2) { value.substring(it * 2, it * 2 + 2).toInt(16).toByte() }
    }

    private fun number(p: JSONObject, id: Int): Float {
        val bytes = hex(p.optString(id.toString()))
        if (bytes.isEmpty()) return 0f
        require(bytes.size == 4)
        return ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN).float.also { require(it.isFinite()) }
    }

    private fun vector(p: JSONObject, id: Int): FloatArray {
        val bytes = hex(p.optString(id.toString()))
        if (bytes.isEmpty()) return floatArrayOf(0f, 0f)
        require(bytes.size == 8)
        val buffer = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN)
        return floatArrayOf(buffer.float, buffer.float).also { require(it.all { v -> v.isFinite() }) }
    }

    private fun color(p: JSONObject, id: Int, fallback: Int): Int {
        val bytes = hex(p.optString(id.toString()))
        if (bytes.isEmpty()) return fallback
        require(bytes.size == 4)
        return android.graphics.Color.argb(bytes[3].toInt() and 255, bytes[0].toInt() and 255,
            bytes[1].toInt() and 255, bytes[2].toInt() and 255)
    }

    /** Payload keeps the full unsigned kind as decimal before its first newline; remainder is original UTF-8 caption. */
    private fun layout(payload: String): Layout? {
        val current = requireNotNull(source) { "shield artwork not initialized" }
        val split = payload.indexOf('\n')
        require(split > 0) { "shield identity framing" }
        val kind = payload.substring(0, split)
        val text = payload.substring(split + 1)
        var id = current.index.getJSONObject("kinds").optLong(kind, -1)
        current.index.getJSONObject("overrides").optJSONObject(kind)?.let { id = it.optLong(text, id) }
        val style = current.styles[id]
        if (style == null) {
            synchronized(unavailable) {
                if (unavailable.size < 2673 && unavailable.add(kind)) NativeCore.log("shield artwork unavailable kind=$kind icon=$id")
            }
            return null
        }
        return Layout(current, style, text, style.background[3], style.background[4])
    }

    /** Purpose: source selection only; route text is returned as a recipe for the shared RG8 engine.
     * Invocation: MapTextPlatform.shieldStyle on a native recipe-cache miss. Contract: one optional text layer,
     * original source font/size/ink and placement hint; no text is baked into the colour artwork. */
    fun recipe(payload: String): ByteBuffer? {
        val layout = layout(payload) ?: return null
        require(layout.style.captions.size <= 1)
        val caption = layout.style.captions.firstOrNull()
        return ByteBuffer.allocateDirect(32).order(ByteOrder.LITTLE_ENDIAN).apply {
            putInt(layout.style.id); putInt(caption?.font ?: -1); putFloat(caption?.size ?: 0f)
            putInt(caption?.ink ?: 0); putInt(if(caption != null && caption.stroke > 0) caption.outline else 0)
            putFloat(caption?.x ?: 0f); putFloat(caption?.baseline ?: 0f); putInt(if(caption == null) 0 else 1); flip()
        }
    }
    /** Page, x, y, width, height of a background (test access: TextContractTest crop identity). */
    fun rect(id: Int): IntArray = requireNotNull(requireNotNull(source).styles[id.toLong()]).background.copyOf()
    fun ids(): List<Int> = requireNotNull(source).styles.keys.map { it.toInt() }
    fun face(index: Int): Typeface = requireNotNull(source).faces[index-10000]
    fun measure(id: Int): FloatArray {
        val r = requireNotNull(requireNotNull(source).styles[id.toLong()]).background
        val w = r[3].toFloat(); val h = r[4].toFloat()
        return floatArrayOf(w,-w/2,-h/2,w,h,0f,w)
    }
    /** Only the original crop crosses the RGBA boundary. Caption pixels use ALPHA_8 in MapTextPlatform. */
    fun pixels(id: Int): ByteArray {
        val current = requireNotNull(source); val r = requireNotNull(current.styles[id.toLong()]).background
        val colors = IntArray(r[3]*r[4])
        CoreArtwork.decodeRegion(current.pages[r[0]],r[1],r[2],r[3],r[4],colors,"shield id=$id")
        return ByteArray(colors.size*4).also { out -> for(i in colors.indices) {
            val c = colors[i]; out[i*4]=(c ushr 16).toByte(); out[i*4+1]=(c ushr 8).toByte()
            out[i*4+2]=c.toByte(); out[i*4+3]=(c ushr 24).toByte()
        } }
    }
}
