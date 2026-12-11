package com.iosmaps.core

import android.content.res.AssetManager
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import java.io.DataInputStream
import java.security.MessageDigest
import org.json.JSONObject

/** Purpose: reuse the recovered Apple-only365-type artwork export, never alternate category art.
 * Invocation: MapTextPlatform on native tile/raster workers. Contract: hash-bound2x PNG/POI1 metadata; immutable decoded bitmap,
 * no Activity/View, no per-frame asset IO. Unknown types use the icon map's original generic fallback.
 * Visual: original category glyphs, source badge colours/gradient/shadow; caption is separately platform-shaped.
 * Verification: Actions metadata/type/PNG identity checks and actual POI tour captures. */
internal object CoreArtwork {
    private data class Row(val x: Int, val y: Int, val width: Int, val height: Int, val visual: Float)
    private data class Atlas(val bitmap: Bitmap, val rows: Map<Int, Row>)
    @Volatile private var atlas: Atlas? = null // publish immutable bitmap/table together to the independent raster worker

    /** Shared bounded asset identity check for the POI and shield artwork owners; background callers only. */
    fun verifiedAsset(assets: AssetManager, name: String, hash: String): ByteArray {
        val bytes = assets.open(name).use { it.readBytes() }
        require(bytes.size <= 1 shl 20) { "artwork asset budget" }
        val digest = MessageDigest.getInstance("SHA-256").digest(bytes).joinToString("") { "%02x".format(it.toInt() and 255) }
        require(digest == hash) { "artwork identity: $name" }
        return bytes
    }

    @Synchronized fun initialize(assets: AssetManager) {
        if (atlas != null) return
        fun read(name: String, hash: String) = verifiedAsset(assets, name, hash)
        val pixels = read("poi-icons-ios-light.png", "6c63457746b277f6a4e65429b64983f27d89856e92b177d753197fabf7479356")
        val table = read("poi-icons-ios-light.bin", "930184179f55089d73835e31bdde3febfdb478a6b10456bf5f21d43ffed63bbb")
        val metadata = JSONObject(read("poi-ios-light-style.json", "654367440d6ed9713ae9497761192cd75db7862e59d35c524af70024de665790").toString(Charsets.UTF_8))
        require(metadata.getInt("raster_scale") == 2 && metadata.getJSONArray("omitted_types").length() == 0)
        val visual = HashMap<Int, Float>()
        val records = metadata.getJSONArray("records")
        require(records.length() == 365)
        for (i in 0 until records.length()) {
            val r = records.getJSONObject(i)
            require(visual.put(r.getInt("type"), r.getDouble("visual_points").toFloat()) == null)
        }
        val image = requireNotNull(BitmapFactory.decodeByteArray(pixels, 0, pixels.size,
            BitmapFactory.Options().apply { inScaled = false })) { "artwork PNG" }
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
            atlas = Atlas(image, found)
        } catch (failure: Exception) {
            image.recycle()
            throw failure
        }
    }

    private fun row(type: Int): Row {
        val source = requireNotNull(atlas) { "artwork not initialized" }
        return requireNotNull(source.rows[type] ?: source.rows[-1])
    }

    /** Canonical metrics retain the shadow crop; advance carries the visible badge diameter at2x for collision. */
    fun measure(type: Int): FloatArray {
        val r = row(type)
        return floatArrayOf(r.visual * 2, -r.width / 2f, -r.height / 2f,
            r.width.toFloat(), r.height.toFloat(), 0f, r.visual * 2)
    }

    /** Original PNG colour/alpha -> straight RGBA, consumed by the existing bounded native upload owner. */
    fun pixels(type: Int): ByteArray {
        val r = row(type)
        val colors = IntArray(r.width * r.height)
        requireNotNull(atlas).bitmap.getPixels(colors, 0, r.width, r.x, r.y, r.width, r.height)
        return ByteArray(colors.size * 4).also { out ->
            for (i in colors.indices) {
                val color = colors[i]
                out[i * 4] = (color ushr 16).toByte(); out[i * 4 + 1] = (color ushr 8).toByte()
                out[i * 4 + 2] = color.toByte(); out[i * 4 + 3] = (color ushr 24).toByte()
            }
        }
    }
}
