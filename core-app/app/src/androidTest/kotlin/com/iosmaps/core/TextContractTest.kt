package com.iosmaps.core

import androidx.test.ext.junit.runners.AndroidJUnit4
import androidx.test.platform.app.InstrumentationRegistry
import java.nio.ByteBuffer
import java.nio.ByteOrder
import org.junit.Assert.*
import org.junit.Test
import org.junit.runner.RunWith

/** Purpose: exercise the real API29+ platform shaper, mask pixels and Apple assets on Actions Android.
 * Invocation: core_collect.py before GestureTest, separate retained text-contract-instrument.txt receipt.
 * Contract: instrumentation worker only; no mocks, network, UI control or local compilation.
 * Verification: checks byte count, nonempty fill/halo, cluster cuts, source look and split shield layers;
 * visual placement remains the real map tour's job. */
@RunWith(AndroidJUnit4::class)
class TextContractTest {
    private fun masks(packet: ByteBuffer): Int {
        packet.order(ByteOrder.LITTLE_ENDIAN)
        assertEquals(0x44524f57,packet.int)
        val width=packet.int;val height=packet.int;assertEquals(2,packet.int)
        val advance=packet.float;packet.float;packet.float;val count=packet.int
        assertTrue(width in 1..1022 && height in 1..128 && advance>0 && count>=2)
        val cuts=FloatArray(count) { packet.float }
        assertEquals(0f,cuts.first(),0f);assertEquals(advance,cuts.last(),.01f)
        for(i in 1 until cuts.size) assertTrue(cuts[i-1]<cuts[i])
        assertEquals(width*height*2,packet.remaining())
        var fill=0;var halo=0
        while(packet.hasRemaining()) { fill+=packet.get().toInt() and 255;halo+=packet.get().toInt() and 255 }
        assertTrue("fill and halo coverage",fill>0 && halo>0)
        return count
    }
    @Test fun platformTextAndAppleArtwork() {
        val assets=InstrumentationRegistry.getInstrumentation().targetContext.assets
        assertEquals(11572,MapTextPlatform.boot(assets))
        val small=MapTextPlatform.appearance(-1,intArrayOf(),190,50).order(ByteOrder.LITTLE_ENDIAN)
        repeat(24) {
            assertTrue(small.int>=0);assertEquals(1f,small.float,0f);assertEquals(10.5f,small.float,0f)
            assertEquals(0xff333333.toInt(),small.int);assertEquals(0xccf8f8f6.toInt(),small.int)
        }
        assertEquals("NEW YORK",MapTextPlatform.canonical("New York",2))
        assertEquals("Manhattan",MapTextPlatform.canonical("Manhattan",3))
        for(text in listOf("Broadway","A\u0301venue","شارع 12","רחוב 5","Map \uD83C\uDF0D")) {
            masks(requireNotNull(MapTextPlatform.raster(-1,1f,text,0)))
        }
        assertNull(MapTextPlatform.raster(-1,1f,"W".repeat(2000),0))
        val recipe=requireNotNull(MapTextPlatform.shieldStyle("84000001\n95")).order(ByteOrder.LITTLE_ENDIAN)
        val art=recipe.int;val font=recipe.int
        assertTrue(art>0 && font>=10000)
        masks(requireNotNull(MapTextPlatform.raster(font,1f,"95",0)))
        val background=requireNotNull(MapTextPlatform.raster(art,1f,"",2)).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals(0x44524f57,background.int);val w=background.int;val h=background.int
        assertEquals(4,background.int);background.position(28);val cuts=background.int
        assertEquals(32+cuts*4+w*h*4,background.capacity())
    }
}
