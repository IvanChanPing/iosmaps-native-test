package com.iosmaps.core

import android.content.res.AssetManager
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.BitmapRegionDecoder
import android.graphics.Rect
import android.os.SystemClock
import java.io.DataInputStream
import org.json.JSONObject

/** Purpose: reuse the recovered Apple-only365-type artwork export, never alternate category art.
 * Invocation: MapTextPlatform on native tile/raster workers. Contract: CI-verified2x PNG/POI1 metadata; immutable decoded bitmap,
 * no Activity/View, no per-frame asset IO; compressed sheet, one region decode per icon type. Unknown types use the icon map's original generic fallback.
 * Visual: original category glyphs, source badge colours/gradient/shadow; caption is separately platform-shaped.
 * Verification: Actions metadata/type/PNG identity checks and actual POI tour captures. */
internal object CoreArtwork {
    private data class Row(val x: Int, val y: Int, val width: Int, val height: Int, val visual: Float)
    // The sheet stays compressed (BitmapRegionDecoder keeps the ~0.8 MB PNG bytes); each icon is decoded on its first use,
    // the way VectorKit renders one IconRenderItem at a time from its icon pack instead of keeping a decoded sheet. The
    // native artwork cache (text_engine.cpp artworkImages) keeps each icon's pixels, so a type is decoded once per process.
    private data class Atlas(val decoder: BitmapRegionDecoder, val rows: Map<Int, Row>, val textColours: Map<Int, IntArray>)
    @Volatile private var atlas: Atlas? = null // publish immutable bitmap/table together to the independent raster worker

    /** Purpose: bounded asset loading only; integrity is checked by core_artwork_check.py before packaging.
     * Invocation: POI/shield boot on core-load. Contract: no startup digest/formatting pass; runtime schema and
     * image-bound checks remain with their consumers. Verification: Actions asset hashes and platform loading. */
    fun readAsset(assets: AssetManager, name: String): ByteArray {
        val bytes = assets.open(name).use { it.readBytes() }
        require(bytes.size <= 1 shl 20) { "artwork asset budget" }
        return bytes
    }

    @Synchronized fun initialize(assets: AssetManager) {
        if (atlas != null) return
        val pixels = readAsset(assets, "poi-icons-ios-light.png")
        val table = readAsset(assets, "poi-icons-ios-light.bin")
        val metadata = JSONObject(readAsset(assets, "poi-ios-light-style.json").toString(Charsets.UTF_8))
        require(metadata.getInt("raster_scale") == 2 && metadata.getJSONArray("omitted_types").length() == 0)
        val visual = HashMap<Int, Float>()
        // Per-icon caption ink from Apple's icon pack (core_poi_text_colours.py): [source5, source6] ARGB, 0 = none.
        val textColours = HashMap<Int, IntArray>()
        val records = metadata.getJSONArray("records")
        require(records.length() == 365)
        for (i in 0 until records.length()) {
            val r = records.getJSONObject(i)
            require(visual.put(r.getInt("type"), r.getDouble("visual_points").toFloat()) == null)
            val ink = r.optJSONArray("icon_text_rgba")
            textColours[r.getInt("type")] = IntArray(2) { source ->
                val c = ink?.optJSONArray(source) ?: return@IntArray 0
                require(c.length() == 4)
                (c.getInt(3) shl 24) or (c.getInt(0) shl 16) or (c.getInt(1) shl 8) or c.getInt(2)
            }
        }
        val image = BitmapRegionDecoder.newInstance(pixels, 0, pixels.size)
        try {
            require(image.width == 2048 && image.height == 1772) { "artwork dimensions" }
            val found = HashMap<Int, Row>()
            DataInputStream(table.inputStream()).use { input ->
                require(input.readInt() == 0x504f4931 && input.readInt() == image.width && input.readInt() == image.height)
                require(input.readInt() == 365)
                repeat(365) {
                    val type = input.readInt()
                    val x = input.readUnsignedShort(); val y = input.readUnsignedShort()
                    val w = input.readUnsignedShort(); val h = input.readUnsignedShort()
                    val size = requireNotNull(visual[type])
                    require(w in 1..114 && h in 1..114 && x + w <= image.width && y + h <= image.height && size.isFinite() && size > 0)
                    require(found.put(type, Row(x, y, w, h, size)) == null)
                }
                require(input.read() == -1 && found.containsKey(-1))
            }
            atlas = Atlas(image, found, textColours)
            NativeCore.log("poi artwork region decoder ready ${image.width}x${image.height} compressedBytes=${pixels.size}")
        } catch (failure: Exception) {
            image.recycle()
            throw failure
        }
    }

    private fun row(type: Int): Row {
        val source = requireNotNull(atlas) { "artwork not initialized" }
        return requireNotNull(source.rows[type] ?: source.rows[-1])
    }

    /** iOS iconPackColor input for the icon this type draws (same generic fallback as the artwork).
     * Invocation: native look-cache miss for POI captions. Contract: [LabelColorSource 5, 6] as ARGB, 0 = no colour. */
    fun textColours(type: Int): IntArray {
        val source = requireNotNull(atlas) { "artwork not initialized" }
        return (source.textColours[type] ?: requireNotNull(source.textColours[-1])).copyOf()
    }

    /** Canonical metrics retain the shadow crop; advance carries the visible badge diameter at2x for collision. */
    fun measure(type: Int): FloatArray {
        val r = row(type)
        return floatArrayOf(r.visual * 2, -r.width / 2f, -r.height / 2f,
            r.width.toFloat(), r.height.toFloat(), 0f, r.visual * 2)
    }

    /** Purpose: one rectangle of a compressed artwork page -> unpremultiplied ARGB ints, as getPixels gave on the old
     * whole-page bitmap. Invocation: CoreArtwork/CoreShields pixels on a native artwork-cache miss (tile workers;
     * decodeRegion is synchronized per decoder). Contract: exact w x h ARGB_8888 decode, bitmap freed at once.
     * Verification: TextContractTest compares every icon/shield crop with a full-page decode; log line per decode. */
    fun decodeRegion(decoder: BitmapRegionDecoder, x: Int, y: Int, w: Int, h: Int, out: IntArray, what: String) {
        val start = SystemClock.elapsedRealtimeNanos()
        val bitmap = requireNotNull(decoder.decodeRegion(Rect(x, y, x + w, y + h),
            BitmapFactory.Options().apply { inPreferredConfig = Bitmap.Config.ARGB_8888 })) { "artwork region $what" }
        try {
            require(bitmap.width == w && bitmap.height == h && bitmap.config == Bitmap.Config.ARGB_8888) { "artwork region size $what" }
            bitmap.getPixels(out, 0, w, 0, 0, w, h)
        } finally {
            bitmap.recycle()
        }
        NativeCore.log("artwork region decoded $what ${w}x$h at $x,$y ms=${"%.2f".format((SystemClock.elapsedRealtimeNanos() - start) / 1e6)}")
    }

    fun types(): List<Int> = requireNotNull(atlas).rows.keys.toList()
    /** Sheet rectangle of an icon type (test access: TextContractTest crop identity). */
    fun rect(type: Int): IntArray = row(type).let { intArrayOf(it.x, it.y, it.width, it.height) }

    /** Original PNG colour/alpha -> straight RGBA, consumed by the existing bounded native upload owner. */
    fun pixels(type: Int): ByteArray {
        val r = row(type)
        val colors = IntArray(r.width * r.height)
        decodeRegion(requireNotNull(atlas).decoder, r.x, r.y, r.width, r.height, colors, "poi type=$type")
        return ByteArray(colors.size * 4).also { out ->
            for (i in colors.indices) {
                val color = colors[i]
                out[i * 4] = (color ushr 16).toByte(); out[i * 4 + 1] = (color ushr 8).toByte()
                out[i * 4 + 2] = color.toByte(); out[i * 4 + 3] = (color ushr 24).toByte()
            }
        }
    }
}
