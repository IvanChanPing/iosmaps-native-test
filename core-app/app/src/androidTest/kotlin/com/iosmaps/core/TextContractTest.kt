package com.iosmaps.core

import android.graphics.Bitmap
import android.graphics.Paint
import android.os.Build
import androidx.test.ext.junit.runners.AndroidJUnit4
import androidx.test.platform.app.InstrumentationRegistry
import java.nio.ByteBuffer
import java.nio.ByteOrder
import org.junit.Assert.*
import org.junit.Test
import org.junit.runner.RunWith

/** Purpose: exercise actual Android glyph IDs/fonts/bitmaps and the public API29 compatibility layout.
 * Invocation: Actions instrumentation worker. Contract: source look/case/Bidi/colour/stride checks use production
 * boundaries, not mocks. Geometry placement and cache lifetime have native fixtures and the real map tour. */
@RunWith(AndroidJUnit4::class)
class TextContractTest {
    private fun metadata(run: ShapedText): ByteBuffer = run.metadata.duplicate().order(ByteOrder.LITTLE_ENDIAN)
    private fun bytes(buffer: ByteBuffer): ByteArray = ByteArray(buffer.remaining()).also { buffer.get(it) }
    private fun glyphs(run: ShapedText): List<IntArray> {
        val b=metadata(run);assertEquals(0x314e5552,b.int)
        val count=b.int;val cuts=b.int;val advance=b.float;val lineHeight=b.float;val baseline=b.float
        b.float;val compatibility=b.int
        assertTrue(count>0&&cuts>=2&&advance>0&&lineHeight>0&&baseline>=0)
        assertEquals(if(Build.VERSION.SDK_INT>=31) 0 else 1,compatibility)
        val positions=FloatArray(cuts) { b.float }
        assertEquals(0f,positions.first(),0f);assertEquals(advance,positions.last(),.01f)
        for(i in 1 until cuts) assertTrue(positions[i]>positions[i-1])
        return List(count) { intArrayOf(b.int,b.int).also { b.float;b.float } }.also { assertFalse(b.hasRemaining()) }
    }
    private fun bitmap(run: ShapedText,glyph: IntArray,bucket: Int): Boolean {
        MapTextPlatform.rasterGlyph(run,glyph[0],glyph[1],bucket,1f,4,4).use { image ->
            val low=image.low
            assertTrue(low.width in 1..1022&&low.height in 1..512)
            assertEquals(bucket.toFloat(),image.metrics[3],0f)
            if(low.config==Bitmap.Config.ARGB_8888) {
                assertNull(image.high)
                val data=ByteBuffer.allocateDirect(low.byteCount);low.copyPixelsToBuffer(data);data.flip()
                assertTrue(bytes(data).any { it.toInt()!=0 });return true
            }
            assertEquals(Bitmap.Config.ALPHA_8,low.config)
            val high=requireNotNull(image.high)
            assertEquals(low.width*4,high.width);assertEquals(low.height*4,high.height)
            assertEquals(Bitmap.Config.ALPHA_8,high.config)
            assertTrue(low.rowBytes>=low.width&&high.rowBytes>=high.width)
            val data=ByteBuffer.allocateDirect(low.byteCount);low.copyPixelsToBuffer(data);data.flip()
            assertTrue(bytes(data).any { it.toInt()!=0 });return false
        }
    }
    @Test fun platformTextAndAppleArtwork() {
        val assets=InstrumentationRegistry.getInstrumentation().targetContext.assets
        assertEquals(11572,MapTextPlatform.boot(assets))
        val small=MapTextPlatform.appearance(-1,intArrayOf(),190,50).order(ByteOrder.LITTLE_ENDIAN)
        repeat(24) {
            assertTrue(small.int>=0);assertEquals(1f,small.float,0f);assertEquals(10.5f,small.float,0f)
            assertEquals(0xff333333.toInt(),small.int);assertEquals(0xccf8f8f6.toInt(),small.int)
        }
        for((original,upper) in listOf("New York" to "NEW YORK","Straße" to "STRASSE")) {
            assertArrayEquals(bytes(metadata(requireNotNull(MapTextPlatform.shape(-1,1f,upper,false)))),
                bytes(metadata(requireNotNull(MapTextPlatform.shape(-1,1f,original,true)))))
        }
        var colour=false
        for(text in listOf("Broadway","A\u0301venue","شارع 12","רחוב 5","\uD83C\uDF0D")) {
            val run=requireNotNull(MapTextPlatform.shape(-1,1f,text,false))
            val gs=glyphs(run)
            colour=bitmap(run,gs.first(),32)||colour
            if(Build.VERSION.SDK_INT>=31) { for(bucket in intArrayOf(16,48,64,96,128)) { bitmap(run,gs.first(),bucket) } }
        }
        if(Build.VERSION.SDK_INT>=31) {
            assertTrue("Android colour glyph must remain RGBA",colour)
            val a=glyphs(requireNotNull(MapTextPlatform.shape(-1,1f,"New York",false))).first()
            val b=glyphs(requireNotNull(MapTextPlatform.shape(-1,1f,"New Jersey",false))).first()
            assertArrayEquals("same font/glyph identity across different names",a,b)
        }
        // Exercise the older public layout directly, even on an API31+ test device.
        val legacy=requireNotNull(LegacyText.create("Broadway",Paint(Paint.ANTI_ALIAS_FLAG).apply { textSize=32f }))
        assertEquals(1,legacy.metadata.getInt(28))
        legacy.raster(32,4,4).use { assertEquals(Bitmap.Config.ALPHA_8,it.low.config);assertNotNull(it.high) }
        assertNull(MapTextPlatform.shape(-1,1f,"",false))
        val recipe=requireNotNull(MapTextPlatform.shieldStyle("84000001\n95")).order(ByteOrder.LITTLE_ENDIAN)
        val art=recipe.int;val font=recipe.int;assertTrue(art>0&&font>=10000)
        glyphs(requireNotNull(MapTextPlatform.shape(font,1f,"95",false)))
        val background=requireNotNull(MapTextPlatform.raster(art,1f,"",2)).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals(0x44524f57,background.int);val w=background.int;val h=background.int
        assertEquals(4,background.int);background.position(28);val cuts=background.int
        assertEquals(32+cuts*4+w*h*4,background.capacity())
    }
}
