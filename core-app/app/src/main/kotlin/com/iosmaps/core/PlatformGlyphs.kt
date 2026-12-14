package com.iosmaps.core

import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.graphics.fonts.Font
import android.graphics.text.TextRunShaper
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.text.Bidi
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicInteger
import kotlin.math.ceil
import kotlin.math.floor

/** Purpose: return shaped source glyph IDs/positions/fonts, independently of any raster or atlas residency.
 * Invocation: MapTextPlatform on every supported Android12+ device. Contract: Android selects fallback fonts and shapes each bidi
 * run once at32px; native tiles retain metadata, while frame-owned glyph caches select the raster-size bucket.
 * Visual: public platform glyph outlines and original colour glyphs; no substitute text/art.
 * Verification: Actions platform assertions, including colour glyphs, and map tour. */
internal object PlatformGlyphs {
    private val nextFont = AtomicInteger()
    private val fontIds = ConcurrentHashMap<Font, Int>()
    private val fonts = ConcurrentHashMap<Int, Font>()
    private val colour = ConcurrentHashMap<Int, Boolean>()
    private data class Glyph(val font: Int, val id: Int, val x: Float, val y: Float)
    private data class Run(val start: Int, val count: Int, val level: Int)
    /** Grow-only bitmaps that one raster thread draws every glyph into (VectorKit renders into renderer-owned
     * buffers the same way), so a glyph no longer allocates two fresh bitmaps. ThreadLocal: the native glyph worker
     * and a test thread never share one. */
    private class RasterTargets { var alpha: Bitmap?=null;var colour: Bitmap?=null;var high: Bitmap?=null }
    private val targets=ThreadLocal.withInitial { RasterTargets() }
    private fun target(current: Bitmap?,width: Int,height: Int,config: Bitmap.Config): Bitmap {
        val bytes=width.toLong()*height*(if(config==Bitmap.Config.ARGB_8888) 4 else 1)
        val bitmap=if(current!=null&&current.allocationByteCount>=bytes) {
            try { current.reconfigure(width,height,config);current }
            catch(tooSmall: IllegalArgumentException) { current.recycle();Bitmap.createBitmap(width,height,config) } // row padding
        } else {
            current?.recycle()
            Bitmap.createBitmap(width,height,config) // grows to the largest glyph seen on this thread, then stays
        }
        bitmap.eraseColor(Color.TRANSPARENT);return bitmap
    }

    /** Purpose: honour source-authored paragraphs before shaping, including VectorKit's U+001E.
     * Invocation: tile-worker shape. Contract: one Bidi paragraph per source segment; each segment is
     * centred in the widest advance, with shared line metrics and baseline-relative glyph positions.
     * No invented wrap width or line-count limit. Visual: authored caption lines stay together around
     * one anchor. Verification: Actions paragraph/Bidi/colour-glyph metadata assertions. */
    fun shape(text: String, paint: Paint, wrap: Int = 0): ByteBuffer? {
        if(text.isEmpty()) return null
        // Authored U+001E paragraphs first, then VectorKit's caption wrapping inside each (wrap glyph limit, 0 = none).
        val paragraphs=SourceLineBreaks.paragraphs(text).flatMap { SourceLineBreaks.wrap(it,wrap) }
        val glyphs=ArrayList<Glyph>();val widths=FloatArray(paragraphs.size);val starts=IntArray(paragraphs.size)
        var ascent=paint.fontMetrics.ascent;var descent=paint.fontMetrics.descent
        for((line,paragraph) in paragraphs.withIndex()) {
            starts[line]=glyphs.size
            if(paragraph.isEmpty()) continue
            val chars=paragraph.toCharArray();val bidi=Bidi(paragraph,Bidi.DIRECTION_DEFAULT_LEFT_TO_RIGHT)
            val logical=Array(bidi.runCount) { Run(bidi.getRunStart(it),bidi.getRunLimit(it)-bidi.getRunStart(it),bidi.getRunLevel(it)) }
            val visual=logical.copyOf()
            Bidi.reorderVisually(ByteArray(logical.size) { logical[it].level.toByte() },0,visual,0,visual.size)
            for(run in visual) {
                val shaped=TextRunShaper.shapeTextRun(chars,run.start,run.count,run.start,run.count,0f,0f,run.level and 1 != 0,paint)
                ascent=minOf(ascent,shaped.ascent);descent=maxOf(descent,shaped.descent)
                for(i in 0 until shaped.glyphCount()) {
                    val font=shaped.getFont(i)
                    val token=fontIds.computeIfAbsent(font) { nextFont.incrementAndGet().also { id -> fonts[id]=font } }
                    glyphs.add(Glyph(token,shaped.getGlyphId(i),widths[line]+shaped.getGlyphX(i),shaped.getGlyphY(i)))
                }
                widths[line]+=shaped.advance
            }
        }
        val advance=widths.maxOrNull()?:0f
        if(advance<=0||glyphs.isEmpty()) return null
        require(advance.isFinite()&&glyphs.size<=4096)
        val lineHeight=descent-ascent
        for(line in paragraphs.indices) {
            val end=if(line+1<starts.size) starts[line+1] else glyphs.size
            for(i in starts[line] until end) {
                val glyph=glyphs[i]
                glyphs[i]=glyph.copy(x=glyph.x+(advance-widths[line])/2,y=glyph.y+line*lineHeight)
            }
        }
        val cuts=(listOf(0f)+glyphs.map { it.x.coerceIn(0f,advance) }+advance).distinct().sorted()
        return ByteBuffer.allocateDirect(32+cuts.size*4+glyphs.size*16).order(ByteOrder.LITTLE_ENDIAN).apply {
            putInt(0x314e5552);putInt(glyphs.size);putInt(cuts.size);putFloat(advance)
            putFloat(lineHeight*paragraphs.size);putFloat(-ascent);putFloat(paint.fontMetrics.top);putInt(paragraphs.size)
            for(cut in cuts) putFloat(cut)
            for(glyph in glyphs) { putInt(glyph.font);putInt(glyph.id);putFloat(glyph.x);putFloat(glyph.y) }
            flip()
        }
    }

    /** Purpose: render a single glyph at an iOS-selected bucket; both masks are FILL renders of the same glyph.
     * Invocation: native glyph worker, not UI/render threads. Contract: return this thread's reused bitmap buffers for
     * one native interleave/SDF operation; they are overwritten by the next raster on the same thread. No per-word pixel storage.
     * Supersample/padding are explicit renderer parameters from the source-verified configuration.
     * Verification: Actions glyph masks/SDF test, actual shared glyph raster counters and colour-glyph tour. */
    fun raster(fontId: Int, glyphId: Int, bucket: Int, stretch: Float, supersample: Int, padding: Int): GlyphBitmap {
        require(bucket in intArrayOf(16,32,48,64,96,128)&&supersample in 1..8&&padding in 1..32)
        val font=requireNotNull(fonts[fontId]) { "glyph font not registered" }
        val paint=Paint(Paint.ANTI_ALIAS_FLAG or Paint.SUBPIXEL_TEXT_FLAG).apply {
            textSize=bucket.toFloat();textScaleX=stretch;color=Color.WHITE
        }
        val bounds=RectF();val advance=font.getGlyphBounds(glyphId,paint,bounds)
        val left=floor(bounds.left).toInt()-padding;val top=floor(bounds.top).toInt()-padding
        val width=maxOf(1,ceil(bounds.right).toInt()-left+padding)
        val height=maxOf(1,ceil(bounds.bottom).toInt()-top+padding)
        require(width<=1022&&height<=512)
        val colored=colour.computeIfAbsent(fontId) { hasColourTables(font) }
        val reuse=targets.get()
        val low=if(colored) target(reuse.colour,width,height,Bitmap.Config.ARGB_8888).also { reuse.colour=it }
            else target(reuse.alpha,width,height,Bitmap.Config.ALPHA_8).also { reuse.alpha=it }
        var high: Bitmap?=null
        val ids=intArrayOf(glyphId);val xy=floatArrayOf(-left.toFloat(),-top.toFloat())
        Canvas(low).drawGlyphs(ids,0,xy,0,1,font,paint)
        if(!colored) {
            val supersampled=target(reuse.high,width*supersample,height*supersample,Bitmap.Config.ALPHA_8).also { reuse.high=it }
            high=supersampled
            Canvas(supersampled).apply {
                scale(supersample.toFloat(),supersample.toFloat())
                drawGlyphs(ids,0,xy,0,1,font,paint)
            }
        }
        return GlyphBitmap(low,high,floatArrayOf(advance,left.toFloat(),top.toFloat(),bucket.toFloat(),padding.toFloat(),supersample.toFloat()))
    }

    // OpenType font directory, including TTC offsets; table tags identify colour data without filename heuristics.
    private fun hasColourTables(font: Font): Boolean {
        val data=font.buffer.duplicate().order(ByteOrder.BIG_ENDIAN)
        require(data.limit()>=12)
        val offset=if(data.getInt(0)==0x74746366) {
            require(font.ttcIndex>=0&&12L+font.ttcIndex*4L+4<=data.limit())
            data.getInt(12+font.ttcIndex*4)
        } else 0
        require(offset>=0&&offset.toLong()+12<=data.limit())
        val count=data.getShort(offset+4).toInt() and 65535
        require(offset.toLong()+12+count*16L<=data.limit())
        for(i in 0 until count) {
            val tag=data.getInt(offset+12+i*16)
            if(tag==0x434f4c52||tag==0x43424454||tag==0x73626978||tag==0x53564720) return true
        }
        return false
    }
}

/** Direct bitmap-buffer view across JNI. Invocation: glyph worker.
 * Contract: native locks/reads only until close; the bitmaps belong to the raster thread's reused targets, so close
 * releases nothing and the next raster on that thread redraws them. Verification: Actions stride/pixel/SDF assertions. */
internal class GlyphBitmap(@JvmField val low: Bitmap,@JvmField val high: Bitmap?,@JvmField val metrics: FloatArray) : AutoCloseable {
    override fun close() {}
}
