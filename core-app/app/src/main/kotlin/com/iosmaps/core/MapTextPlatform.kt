package com.iosmaps.core

import android.content.res.AssetManager
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.text.MeasuredText
import android.os.Looper
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.text.Bidi
import kotlin.math.ceil
import kotlin.math.floor

/** Purpose: fresh platform shaping/raster boundary from LABEL_TEXT_SPEC.md. Android owns font fallback and shaping.
 * Invocation: native startup/tile workers only. Contract: native per-key ownership calls raster exactly once per process;
 * no managed word cache, global word lock, ARGB text bitmap or int[] pixel bridge. RG8 masks cross JNI once in a direct
 * buffer, separately from RGBA Apple artwork. Colour/zoom changes reuse the same word and source geometry.
 * Visual: 32px canonical neutral text with a 3px round halo; road quads bend source glyph clusters along paths.
 * Verification: Actions instrumentation must inspect masks/strides/case and tour road/place/shield submissions. */
internal object MapTextPlatform {
    @Volatile private lateinit var book: LabelAppearanceBook
    private fun worker() { check(Looper.myLooper() != Looper.getMainLooper()) { "text work on UI thread" } }
    @JvmStatic fun boot(assets: AssetManager): Int {
        worker(); book = LabelAppearanceBook(assets)
        CoreArtwork.initialize(assets); CoreShields.initialize(assets)
        return book.styleCount
    }
    @JvmStatic fun canonical(text: String, type: Int): String =
        if(type == 2 || type == 187) text.uppercase(java.util.Locale.ROOT) else text

    @JvmStatic fun appearance(style: Int, attrs: IntArray, type: Int, rank: Int): ByteBuffer {
        worker(); return book.resolve(style, attrs, type, rank)
    }

    @JvmStatic fun shieldStyle(payload: String): ByteBuffer? { worker(); return CoreShields.recipe(payload) }

    /** Purpose: shape one process word and raster its two masks from the same MeasuredText layout.
     * Invocation: native per-key producer on tile workers, never the UI/render threads. Contract: size/cut/stride
     * validation, explicit oversize skip; RG8 text and separate RGBA artwork. Verification: TextContractTest on Actions.
     * Packet: magic WORD, width,height,channels:i32; advance,left,top:f32; cutCount:i32; cuts:f32[]; pixels.
     * kind 0=neutral text, 1=Apple POI, 2=Apple shield. Caller owns the only retained native copy. */
    @JvmStatic fun raster(font: Int, stretch: Float, text: String, kind: Int): ByteBuffer? {
        worker()
        if(kind != 0) {
            val m = if(kind == 1) CoreArtwork.measure(font) else CoreShields.measure(font)
            val w = m[3].toInt(); val h = m[4].toInt()
            if(w <= 0 || h <= 0 || w > 1022 || h > 1022) return null
            val bytes = if(kind == 1) CoreArtwork.pixels(font) else CoreShields.pixels(font)
            require(bytes.size == w*h*4)
            return packet(w,h,4,m[0],m[1],m[2],floatArrayOf(0f,m[0])).apply { put(bytes); flip() }
        }
        if(text.isEmpty()) return null
        val face = if(font >= 10000) LabelAppearanceBook.Face(CoreShields.face(font), 1f) else book.face(font)
        val paint = Paint(Paint.ANTI_ALIAS_FLAG or Paint.SUBPIXEL_TEXT_FLAG).apply {
            typeface = face.typeface; textSize = 32f; textScaleX = stretch; color = Color.WHITE
            strokeJoin = Paint.Join.ROUND; strokeCap = Paint.Cap.ROUND
        }
        val chars = text.toCharArray(); val bidi = Bidi(text, Bidi.DIRECTION_DEFAULT_LEFT_TO_RIGHT)
        data class Run(val start: Int, val end: Int, val level: Int) {
            val rtl: Boolean get() = level and 1 != 0
        }
        val logical = Array(bidi.runCount) { Run(bidi.getRunStart(it),bidi.getRunLimit(it),bidi.getRunLevel(it)) }
        val builder = MeasuredText.Builder(chars).setComputeLayout(true).setComputeHyphenation(false)
        for(run in logical) builder.appendStyleRun(paint,run.end-run.start,run.rtl)
        val measured = builder.build() // the single shape; both mask draws use its retained layout
        val runs = logical.copyOf()
        Bidi.reorderVisually(ByteArray(logical.size) { logical[it].level.toByte() },0,runs,0,runs.size)
        val clusters = ArrayList<Float>()
        val advance = measured.getWidth(0,chars.size)
        require(advance.isFinite() && advance >= 0)
        for(run in runs) {
            val order = if(run.rtl) (run.start until run.end).reversed() else run.start until run.end
            for(j in order) measured.getCharWidthAt(j).let { if(it > 0) clusters.add(it) }
        }
        if(advance <= 0 || clusters.isEmpty()) return null
        val pad = 4; val fm = paint.fontMetrics
        val top = floor(fm.top).toInt() - pad
        val width = ceil(advance).toInt() + pad*2; val height = ceil(fm.bottom).toInt() + pad - top
        if(width > 1022 || height > 128) {
            NativeCore.log("text skipped oversized width=$width height=$height")
            return null
        }
        val cuts = FloatArray(clusters.size+1); val sum = clusters.sum()
        for(i in clusters.indices) cuts[i+1] = cuts[i] + clusters[i] * advance/sum
        cuts[cuts.lastIndex] = advance
        val fill = Bitmap.createBitmap(width,height,Bitmap.Config.ALPHA_8)
        val halo = Bitmap.createBitmap(width,height,Bitmap.Config.ALPHA_8)
        try {
            fun draw(bitmap: Bitmap, stroke: Boolean) {
                val canvas = Canvas(bitmap); paint.style = if(stroke) Paint.Style.STROKE else Paint.Style.FILL
                paint.strokeWidth = 3f
                var x = pad.toFloat()
                for(run in runs) {
                    val runWidth = measured.getWidth(run.start,run.end)
                    canvas.drawTextRun(measured,run.start,run.end,run.start,run.end,
                        x + if(run.rtl) runWidth else 0f,-top.toFloat(),run.rtl,paint)
                    x += runWidth
                }
            }
            draw(fill,false); draw(halo,true)
            val f = ByteBuffer.allocate(fill.byteCount); val h = ByteBuffer.allocate(halo.byteCount)
            fill.copyPixelsToBuffer(f); halo.copyPixelsToBuffer(h)
            return packet(width,height,2,advance,-advance/2-pad,top.toFloat(),cuts).apply {
                for(y in 0 until height) for(x in 0 until width) { put(f.get(y*fill.rowBytes+x)); put(h.get(y*halo.rowBytes+x)) }
                flip()
            }
        } finally { fill.recycle(); halo.recycle() }
    }
    private fun packet(w: Int,h: Int,channels: Int,advance: Float,left: Float,top: Float,cuts: FloatArray): ByteBuffer =
        ByteBuffer.allocateDirect(32+cuts.size*4+w*h*channels).order(ByteOrder.LITTLE_ENDIAN).apply {
            putInt(0x44524f57); putInt(w); putInt(h); putInt(channels)
            putFloat(advance); putFloat(left); putFloat(top); putInt(cuts.size); for(cut in cuts) putFloat(cut)
        }
}
