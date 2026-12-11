package com.iosmaps.core

import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Paint
import android.graphics.text.MeasuredText
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.text.Bidi
import kotlin.math.ceil
import kotlin.math.floor

/** Purpose: public API29-30 shaping compatibility without raising minSdk.
 * Invocation: SDK<31 text workers. Contract: retain layout metadata, never persistent word pixels;
 * raster images belong to the native frame LRU. Both FILL draws reuse one MeasuredText shape.
 * Visual: whole-run coverage/SDF, cluster slices on curves. API31+ shares real glyphs instead.
 * Verification: Actions compatibility-layout fixture also runs on newer Android. */
internal class LegacyText private constructor(
    private val paint: Paint,
    private val measured: MeasuredText,
    private val runs: Array<Run>,
    private val advance: Float,
    val metadata: ByteBuffer
) {
    private data class Run(val start: Int, val end: Int, val level: Int) {
        val rtl: Boolean get() = level and 1 != 0
    }
    companion object {
        fun create(text: String, paint: Paint): LegacyText? {
            if (text.isEmpty()) return null
            val chars = text.toCharArray()
            val bidi = Bidi(text, Bidi.DIRECTION_DEFAULT_LEFT_TO_RIGHT)
            val logical = Array(bidi.runCount) {
                Run(bidi.getRunStart(it), bidi.getRunLimit(it), bidi.getRunLevel(it))
            }
            val builder = MeasuredText.Builder(chars).setComputeLayout(true).setComputeHyphenation(false)
            for (run in logical) builder.appendStyleRun(paint, run.end - run.start, run.rtl)
            val measured = builder.build()
            val advance = measured.getWidth(0, chars.size)
            if (advance <= 0 || advance > 1000) return null
            val visual = logical.copyOf()
            Bidi.reorderVisually(ByteArray(logical.size) { logical[it].level.toByte() }, 0, visual, 0, visual.size)
            val widths = ArrayList<Float>()
            for (run in visual) {
                val order = if (run.rtl) (run.start until run.end).reversed() else run.start until run.end
                for (i in order) measured.getCharWidthAt(i).let { if (it > 0) widths.add(it) }
            }
            if (widths.isEmpty()) return null
            val cuts = FloatArray(widths.size + 1)
            val sum = widths.sum()
            for (i in widths.indices) cuts[i + 1] = cuts[i] + widths[i] * advance / sum
            cuts[cuts.lastIndex] = advance
            val fm = paint.fontMetrics
            val metadata = ByteBuffer.allocateDirect(48 + cuts.size * 4).order(ByteOrder.LITTLE_ENDIAN).apply {
                putInt(0x314e5552); putInt(1); putInt(cuts.size); putFloat(advance)
                putFloat(fm.descent - fm.ascent); putFloat(-fm.ascent); putFloat(fm.top); putInt(1)
                for (cut in cuts) putFloat(cut)
                putInt(0); putInt(0); putFloat(0f); putFloat(0f); flip()
            }
            return LegacyText(Paint(paint), measured, visual, advance, metadata)
        }
    }
    /** Purpose: return lockable buffers, without a Java pixel bridge. Invocation: raster worker.
     * Contract: canonical32px compatibility layout, no re-shaping on zoom or stroked halo.
     * Verification: Actions stride/mask checks; native frame-cache logs identify compatibility entries. */
    fun raster(bucket: Int, ss: Int, pad: Int): GlyphBitmap {
        require(bucket == 32 && ss in 1..8 && pad in 1..32)
        val fm = paint.fontMetrics
        val left = -pad
        val top = floor(fm.top).toInt() - pad
        val width = ceil(advance).toInt() + pad * 2
        val height = ceil(fm.bottom).toInt() + pad - top
        require(width <= 1022 && height <= 512)
        val low = Bitmap.createBitmap(width, height, Bitmap.Config.ALPHA_8)
        var high: Bitmap? = null
        fun draw(bitmap: Bitmap, scale: Int) {
            val canvas = Canvas(bitmap)
            canvas.scale(scale.toFloat(), scale.toFloat())
            var x = pad.toFloat()
            for (run in runs) {
                val w = measured.getWidth(run.start, run.end)
                canvas.drawTextRun(measured, run.start, run.end, run.start, run.end,
                    x + (if (run.rtl) w else 0f), -top.toFloat(), run.rtl, paint)
                x += w
            }
        }
        try {
            val supersampled = Bitmap.createBitmap(width * ss, height * ss, Bitmap.Config.ALPHA_8)
            high = supersampled
            draw(low, 1); draw(supersampled, ss)
            return GlyphBitmap(low, high, floatArrayOf(advance, left.toFloat(), top.toFloat(), 32f, pad.toFloat(), ss.toFloat()))
        } catch (failure: Exception) {
            low.recycle(); high?.recycle(); throw failure
        }
    }
}
