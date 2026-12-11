package com.iosmaps.core
import android.content.res.AssetManager
import android.graphics.Color
import android.graphics.Paint
import android.os.Build
import android.os.Looper
import java.nio.ByteBuffer
import java.nio.ByteOrder

/** Purpose: Android shaping and bitmap ownership, separate from native frame-owned glyph residency.
 * Invocation: startup/tile/raster workers. Contract: API31+ exposes real glyph IDs and fallback fonts;
 * API29-30 retains one MeasuredText layout per live run. Source tiles never retain word pixels.
 * Visual: shared glyph coverage/SDF, original colour glyphs and separate Apple artwork.
 * Verification: Actions platform contract and road/place/POI/shield tour; no UI-thread text work. */
internal object MapTextPlatform {
    @Volatile private lateinit var book: LabelAppearanceBook
    private fun worker() { check(Looper.myLooper()!=Looper.getMainLooper()) { "text work on UI thread" } }
    @JvmStatic fun boot(assets: AssetManager): Int {
        worker();book=LabelAppearanceBook(assets);CoreArtwork.initialize(assets);CoreShields.initialize(assets)
        return book.styleCount
    }
    @JvmStatic fun appearance(style: Int,attrs: IntArray,type: Int,rank: Int): ByteBuffer {
        worker();return book.resolve(style,attrs,type,rank)
    }
    @JvmStatic fun shieldStyle(payload: String): ByteBuffer? { worker();return CoreShields.recipe(payload) }
    /** Shape once per live run key, including case expansion; metadata only. Invocation: tile workers.
     * API31 class stays behind its SDK guard. Verification: Actions Bidi/case/font reuse fixtures. */
    @JvmStatic fun shape(font: Int,stretch: Float,source: String,uppercase: Boolean): ShapedText? {
        worker();val text=if(uppercase) source.uppercase(java.util.Locale.ROOT) else source
        if(text.isEmpty()) return null
        val face=if(font>=10000) LabelAppearanceBook.Face(CoreShields.face(font),1f) else book.face(font)
        val paint=Paint(Paint.ANTI_ALIAS_FLAG or Paint.SUBPIXEL_TEXT_FLAG).apply {
            typeface=face.typeface;textSize=32f;textScaleX=stretch;color=Color.WHITE
        }
        return if(Build.VERSION.SDK_INT>=31) PlatformGlyphs.shape(text,paint)?.let { ShapedText(it,null) }
        else LegacyText.create(text,paint)?.let { ShapedText(it.metadata,it) }
    }
    /** Raster-worker boundary: FILL bitmaps, no stroked halo or Java pixel-array copies.
     * Native locks both buffers, writes RG8 once, then closes the owner. API29-30's run raster shares the
     * frame LRU but does not claim per-glyph sharing. Verification: Actions bitmap/tour checks. */
    @JvmStatic fun rasterGlyph(run: ShapedText,font: Int,glyph: Int,bucket: Int,stretch: Float,ss: Int,pad: Int): GlyphBitmap {
        worker()
        return if(Build.VERSION.SDK_INT>=31) PlatformGlyphs.raster(font,glyph,bucket,stretch,ss,pad)
        else requireNotNull(run.legacy).raster(bucket,ss,pad)
    }
    /** Separate immutable Apple artwork. Invocation: tile-worker artwork miss.
     * Contract: WORD header/cuts then straight RGBA; no text pixels. Verification: Actions asset/crop gate. */
    @JvmStatic fun raster(font: Int,stretch: Float,source: String,kind: Int,uppercase: Boolean=false): ByteBuffer? {
        worker();require(kind==1||kind==2)
        val m=if(kind==1) CoreArtwork.measure(font) else CoreShields.measure(font)
        val w=m[3].toInt();val h=m[4].toInt()
        if(w<=0||h<=0||w>1022||h>1022) return null
        val bytes=if(kind==1) CoreArtwork.pixels(font) else CoreShields.pixels(font)
        require(bytes.size==w*h*4)
        return ByteBuffer.allocateDirect(40+bytes.size).order(ByteOrder.LITTLE_ENDIAN).apply {
            putInt(0x44524f57);putInt(w);putInt(h);putInt(4)
            putFloat(m[0]);putFloat(m[1]);putFloat(m[2]);putInt(2)
            putFloat(0f);putFloat(m[0]);put(bytes);flip()
        }
    }
}
/** JNI run owner: RUN1 header, cuts and {font,id,x,y} records; retained only while the source run is live. */
internal class ShapedText(@JvmField val metadata: ByteBuffer,@JvmField val legacy: LegacyText?)
