package com.iosmaps.core

import android.content.res.AssetManager
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Typeface
import java.io.ByteArrayOutputStream
import kotlin.math.ceil

/** Purpose: supply Android-shaped source words to the native Vulkan atlas, preserving its static JNI ABI.
 * Invocation: labels.cpp build/raster workers; no Activity, View or UI-thread shaping.
 * Contract: canonical 32px words, neutral fill/halo masks, private Paint/Bitmap ownership. The font registry
 * and appearance publication share one monitor; JNI entry points remain public static after the Kotlin port.
 * Visual: curved road names and source city/state/borough lettering with the retained source appearance.
 * Verification: Actions JNI lookup, actual label submissions and tour captures; bounded native raster admission. */
object CoreText {
    private const val SIZE = 32f
    private const val PAD = 5f
    private var appearance: CoreLabelAppearance? = null
    private val fonts = ArrayList<Typeface>()

    /** Purpose: retain the 24 source zoom looks without per-frame Java/Kotlin calls.
     * Invocation: native tile worker, once per attribute group. Contract: five ints/zoom: face token,
     * raw width/height bits, fill, halo; exact asset digest and count checked by the appearance owner.
     * Verification: native validates 120 entries; Actions exercises these unchanged JNI signatures. */
    @JvmStatic
    fun profiles(assets: AssetManager, styles: Int, style: Int, pairs: IntArray,
                 type: Int, rank: Int, point: Int): IntArray = synchronized(fonts) {
        val source = appearance ?: assets.open("ios_label_appearance.json").use { input ->
            val out = ByteArrayOutputStream()
            val buffer = ByteArray(16384)
            while (true) {
                val count = input.read(buffer)
                if (count < 0) break
                require(out.size() + count <= 1 shl 20) { "label asset budget" }
                out.write(buffer, 0, count)
            }
            CoreLabelAppearance(out.toByteArray(), styles).also { appearance = it }
        }
        val attrs = HashMap<Int, Int>()
        for (i in 0 until pairs.size - 1 step 2) attrs[pairs[i]] = pairs[i + 1]
        val rows = if (point == 0) source.resolve(style, attrs, false) else null
        val result = IntArray(24 * 5)
        for (z in 0..23) {
            val look = rows?.get(z) ?: source.point(type, rank, z)
            val face = requireNotNull(look.face)
            var token = fonts.indexOf(face)
            if (token < 0) { token = fonts.size; fonts.add(face) }
            result[z * 5] = token
            result[z * 5 + 1] = look.width.toRawBits()
            result[z * 5 + 2] = look.height.toRawBits()
            result[z * 5 + 3] = look.fill
            result[z * 5 + 4] = look.halo
        }
        result
    }

    private fun paint(font: Int, width: Float) = Paint(Paint.ANTI_ALIAS_FLAG or Paint.SUBPIXEL_TEXT_FLAG).apply {
        typeface = synchronized(fonts) { fonts[font] }
        textSize = SIZE
        textScaleX = width
        color = Color.WHITE
        strokeWidth = 3f
        strokeJoin = Paint.Join.ROUND
    }

    private fun text(bytes: ByteArray, type: Int) = CoreLabelAppearance.placeText(type, bytes.toString(Charsets.UTF_8))

    /** Purpose: measure a fully shaped word and the retained zero-width-merged letter cuts.
     * Invocation: native tile worker. Contract: advance,left,top,width,height,cuts0..N; no Bitmap allocation.
     * Verification: native finite/dimension checks and Actions curved road captures. */
    @JvmStatic
    fun measure(font: Int, width: Float, bytes: ByteArray, type: Int): FloatArray {
        val p = paint(font, width)
        val s = text(bytes, type)
        val advance = p.measureText(s)
        val fm = p.fontMetrics
        val widths = FloatArray(s.length)
        p.getTextWidths(s, widths)
        val count = 1 + (1 until widths.size).count { widths[it] > 0 }
        val result = FloatArray(6 + count)
        result[0] = advance
        result[1] = -advance / 2 - PAD
        result[2] = fm.top - PAD + SIZE * 0.34f
        result[3] = ceil(advance + 2 * PAD)
        result[4] = ceil(fm.bottom - fm.top + 2 * PAD)
        var sum = 0f
        var group = 0
        for (i in widths.indices) {
            if (i > 0 && widths[i] > 0) result[5 + ++group] = sum
            sum += widths[i]
        }
        result[5 + count] = sum
        if (sum > 0) for (i in 1..count) result[5 + i] *= advance / sum
        return result
    }

    /** Purpose: rasterize one reusable neutral word image after native collision admission.
     * Invocation: bounded native raster worker. Contract: R=fill,G=halo,B=0,A=255, at most 1022x128;
     * dimensions match measure(), and Bitmap recycling occurs even on platform failure.
     * Verification: Actions atlas linkage/content captures and existing auto-uploaded error path. */
    @JvmStatic
    fun pixels(font: Int, width: Float, bytes: ByteArray, type: Int): ByteArray {
        val p = paint(font, width)
        val s = text(bytes, type)
        val fm = p.fontMetrics
        val w = ceil(p.measureText(s) + 2 * PAD).toInt()
        val h = ceil(fm.bottom - fm.top + 2 * PAD).toInt()
        require(w in 1..1022 && h in 1..128) { "label raster dimensions" }
        val bitmap = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888)
        try {
            val canvas = Canvas(bitmap)
            canvas.drawText(s, PAD, PAD - fm.top, p)
            val fill = IntArray(w * h)
            bitmap.getPixels(fill, 0, w, 0, 0, w, h)
            bitmap.eraseColor(Color.TRANSPARENT)
            p.style = Paint.Style.STROKE
            canvas.drawText(s, PAD, PAD - fm.top, p)
            val halo = IntArray(w * h)
            bitmap.getPixels(halo, 0, w, 0, 0, w, h)
            val result = ByteArray(w * h * 4)
            for (i in fill.indices) {
                result[i * 4] = (fill[i] ushr 24).toByte()
                result[i * 4 + 1] = (halo[i] ushr 24).toByte()
                result[i * 4 + 3] = 255.toByte()
            }
            return result
        } finally { bitmap.recycle() }
    }
}
