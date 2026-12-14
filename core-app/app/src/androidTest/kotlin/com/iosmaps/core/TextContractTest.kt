package com.iosmaps.core

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Paint
import android.graphics.text.TextRunShaper
import androidx.test.ext.junit.runners.AndroidJUnit4
import androidx.test.platform.app.InstrumentationRegistry
import java.nio.ByteBuffer
import java.nio.ByteOrder
import org.junit.Assert.*
import org.junit.Test
import org.junit.runner.RunWith

/** Purpose: exercise actual Android glyph IDs/fonts/bitmaps on every supported Android12+ device.
 * Invocation: Actions instrumentation worker. Contract: source look/case/Bidi/colour/stride checks use production
 * boundaries, not mocks. Geometry placement and cache lifetime have native fixtures and the real map tour. */
@RunWith(AndroidJUnit4::class)
class TextContractTest {
    private fun metadata(run: ByteBuffer): ByteBuffer = run.duplicate().order(ByteOrder.LITTLE_ENDIAN)
    private fun bytes(buffer: ByteBuffer): ByteArray = ByteArray(buffer.remaining()).also { buffer.get(it) }
    private fun glyphs(run: ByteBuffer): List<IntArray> {
        val b=metadata(run);assertEquals(0x314e5552,b.int)
        val count=b.int;val cuts=b.int;val advance=b.float;val lineHeight=b.float;val baseline=b.float
        b.float;val lines=b.int
        assertTrue(count>0&&cuts>=2&&advance>0&&lineHeight>0&&baseline>=0)
        assertTrue(lines>=1)
        val positions=FloatArray(cuts) { b.float }
        assertEquals(0f,positions.first(),0f);assertEquals(advance,positions.last(),.01f)
        for(i in 1 until cuts) assertTrue(positions[i]>positions[i-1])
        return List(count) { intArrayOf(b.int,b.int).also { b.float;b.float } }.also { assertFalse(b.hasRemaining()) }
    }
    private fun bitmap(glyph: IntArray,bucket: Int): Boolean {
        MapTextPlatform.rasterGlyph(glyph[0],glyph[1],bucket,1f,4,4).use { image ->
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
    /** Purpose: on-demand region decoding must give exactly the pixels the old whole-page decode gave.
     * Invocation: platform contract after boot. Contract: every POI icon and every shield background, byte for byte. */
    private fun assertRegionsMatchFullDecode(assets: android.content.res.AssetManager) {
        fun page(name: String) = requireNotNull(assets.open(name).use {
            BitmapFactory.decodeStream(it, null, BitmapFactory.Options().apply { inScaled = false }) })
        fun rgba(bitmap: Bitmap, x: Int, y: Int, w: Int, h: Int): ByteArray {
            val c = IntArray(w * h); bitmap.getPixels(c, 0, w, x, y, w, h)
            return ByteArray(c.size * 4).also { o -> for (i in c.indices) { val v = c[i]
                o[i*4]=(v ushr 16).toByte(); o[i*4+1]=(v ushr 8).toByte(); o[i*4+2]=v.toByte(); o[i*4+3]=(v ushr 24).toByte() } }
        }
        val sheet = page("poi-icons-ios-light.png")
        val types = CoreArtwork.types(); assertEquals(365, types.size)
        for (type in types) { val r = CoreArtwork.rect(type)
            assertArrayEquals("poi type $type", rgba(sheet, r[0], r[1], r[2], r[3]), CoreArtwork.pixels(type)) }
        sheet.recycle()
        val pages = listOf(page("shield-backgrounds-0.png"), page("shield-backgrounds-1.png"))
        val ids = CoreShields.ids(); assertEquals(890, ids.size)
        for (id in ids) { val r = CoreShields.rect(id)
            assertArrayEquals("shield $id", rgba(pages[r[0]], r[1], r[2], r[3], r[4]), CoreShields.pixels(id)) }
        pages.forEach { it.recycle() }
    }
    @Test fun platformTextAndAppleArtwork() {
        val assets=InstrumentationRegistry.getInstrumentation().targetContext.assets
        // Purpose: catch compressed-font packaging at the actual installed-APK boundary before text boot.
        // Invocation: platform contract; openFd rejects compressed assets, unlike a source-tree file check.
        // Contract: unchanged source font bytes are directly mappable. Verification: this assertion plus boot below.
        assets.openFd("map-fonts/SFUI.ttf").use { assertEquals(7872452L,it.declaredLength) }
        assertEquals(11572,MapTextPlatform.boot(assets))
        assertRegionsMatchFullDecode(assets)
        // Purpose: catch substituted or geometrically squeezed default place fonts at Android's shaping boundary.
        // Invocation: existing platform contract test. Contract: actual asset Font has wdth60/wght600; scale stays1.
        // Verification: TextRunShaper must return the configured variation axes for the Latin place name.
        val sourceBook=LabelAppearanceBook(assets)
        val sourceFace=sourceBook.face(14)
        assertEquals(1f,sourceFace.stretch,0f)
        val sourcePaint=Paint().apply { typeface=sourceFace.typeface;textSize=32f;textScaleX=sourceFace.stretch }
        val sourceChars="East Village".toCharArray()
        val sourceRun=TextRunShaper.shapeTextRun(sourceChars,0,sourceChars.size,0,sourceChars.size,0f,0f,false,sourcePaint)
        val sourceAxes=requireNotNull(sourceRun.getFont(0).axes).associate { it.tag to it.styleValue }
        assertEquals(60f,requireNotNull(sourceAxes["wdth"]),.001f)
        assertEquals(600f,requireNotNull(sourceAxes["wght"]),.001f)
        // Distinct real axis instances must retain the same native data identity, avoiding Font byte comparisons.
        // Verification: width90 and width60 remain distinct glyph layouts over one shared source owner.
        val widerPaint=Paint(sourcePaint).apply { typeface=sourceBook.face(10).typeface }
        val widerRun=TextRunShaper.shapeTextRun(sourceChars,0,sourceChars.size,0,sourceChars.size,0f,0f,false,widerPaint)
        assertEquals(sourceRun.getFont(0).sourceIdentifier,widerRun.getFont(0).sourceIdentifier)
        assertEquals(90f,requireNotNull(widerRun.getFont(0).axes).first { it.tag=="wdth" }.styleValue,.001f)
        assertTrue("source width axis must still change advance",widerRun.advance>sourceRun.advance)
        // 2026-12-14 owner "Font is wron": VectorKit fontForKey sets opsz = the key's font size (clamped to the file's
        // 17..96 range); the fixed opsz 32 gave display-size spacing. REA evidence font-fontforkey.
        fun axis(face: LabelAppearanceBook.Face,tag: String,text: String="East Village"): Float {
            val chars=text.toCharArray()
            val run=TextRunShaper.shapeTextRun(chars,0,chars.size,0,chars.size,0f,0f,false,Paint(sourcePaint).apply { typeface=face.typeface })
            return requireNotNull(run.getFont(0).axes).first { it.tag==tag }.styleValue
        }
        assertEquals(18f,axis(sourceBook.face(14,18),"opsz"),.001f)
        assertEquals(17f,axis(sourceBook.face(14,9),"opsz"),.001f)
        assertEquals(600f,axis(sourceBook.face(14,9),"wght"),.001f)
        // "-gN" moves wght N/5 toward the next weight: medium-G4 (descriptor 15, width 60) = 500 + 0.8*100.
        assertEquals(580f,axis(sourceBook.face(15,13),"wght"),.001f)
        // Italic water names ("%$default,medium,italic", descriptor 24) use Apple's SFUIItalic, not Android Roboto.
        val italicChars="The Lake".toCharArray()
        val italicRun=TextRunShaper.shapeTextRun(italicChars,0,italicChars.size,0,italicChars.size,0f,0f,false,
            Paint(sourcePaint).apply { typeface=sourceBook.face(24,12).typeface })
        assertEquals(android.graphics.fonts.FontStyle.FONT_SLANT_ITALIC,italicRun.getFont(0).style.slant)
        assertEquals(500f,requireNotNull(italicRun.getFont(0).axes).first { it.tag=="wght" }.styleValue,.001f)
        assertNotEquals(sourceRun.getFont(0).sourceIdentifier,italicRun.getFont(0).sourceIdentifier)
        // Apple PID111 "capitals" = small caps (smcp + c2sc), not upper-cased text: every glyph, including the capital G,
        // must be a different (small-cap) glyph than the plain run.
        val plainIds=glyphs(requireNotNull(MapTextPlatform.shape(14,1f,"Gramercy",false,18))).map { it[1] }
        val capsIds=glyphs(requireNotNull(MapTextPlatform.shape(14,1f,"Gramercy",true,18))).map { it[1] }
        assertEquals(plainIds.size,capsIds.size)
        for(i in plainIds.indices) assertNotEquals("small-cap glyph $i",plainIds[i],capsIds[i])
        assertEquals(.034f,SfProTracking.em(1f),.000001f)
        assertEquals(.009f,SfProTracking.em(10.5f),.000001f)
        assertEquals(-.026f,SfProTracking.em(17f),.000001f)
        assertEquals(.003f,SfProTracking.em(40f),.000001f)
        assertTrue(SourceLineBreaks.flags(' ',null,0) and 8 != 0)
        for(c in '\u2000'..'\u200b') assertTrue(SourceLineBreaks.flags(c,null,0) and 8 != 0)
        assertEquals(0,SourceLineBreaks.flags('\u200c',null,0) and 8)
        assertEquals(0,SourceLineBreaks.flags('\u00a0',null,0) and 8)
        assertEquals(0,SourceLineBreaks.flags('(',null,1) and 1)
        assertEquals(0,SourceLineBreaks.flags('\u3001',null,2) and 2)
        assertTrue(SourceLineBreaks.flags('A','\u6f22',2) and 4 != 0)
        // VectorKit caption wrapping (breakLine/mergeWordsToLines), checked against the iOS 26 Midtown reference shot.
        assertEquals(listOf("230 Fifth","Rooftop Bar"),SourceLineBreaks.wrap("230 Fifth Rooftop Bar",16))
        assertEquals(listOf("Madison","Square Park"),SourceLineBreaks.wrap("Madison Square Park",18))
        assertEquals(listOf("The Morgan","Library & Museum"),SourceLineBreaks.wrap("The Morgan Library & Museum",16))
        assertEquals(listOf("Oscar Wilde"),SourceLineBreaks.wrap("Oscar Wilde",16))
        assertEquals(listOf("Oscar Wilde Bar"),SourceLineBreaks.wrap("Oscar Wilde Bar",0))
        assertEquals(0,SourceLineBreaks.flags('A','\u6f22',0) and 4)
        assertEquals(listOf("A","","B"),SourceLineBreaks.paragraphs("A\u001e\u001eB"))
        val tight=metadata(requireNotNull(MapTextPlatform.shape(-1,1f,"BROADWAY",false,17)))
        val wide=metadata(requireNotNull(MapTextPlatform.shape(-1,1f,"BROADWAY",false,7)))
        assertTrue("source point size must affect shaped spacing",wide.getFloat(12)>tight.getFloat(12))
        val paragraph=metadata(requireNotNull(MapTextPlatform.shape(-1,1f,"230 Fifth\u001eRooftop Bar",false)))
        glyphs(paragraph)
        assertEquals(2,paragraph.getInt(28))
        val single=metadata(requireNotNull(MapTextPlatform.shape(-1,1f,"230 Fifth",false)))
        assertTrue("source paragraph leading must reach the native metadata",paragraph.getFloat(16)>single.getFloat(16))
        val small=MapTextPlatform.appearance(-1,intArrayOf(),190,50).order(ByteOrder.LITTLE_ENDIAN)
        repeat(24) {
            assertTrue(small.int>=0);assertEquals(1f,small.float,0f);assertEquals(10.5f,small.float,0f)
            assertEquals(0xff333333.toInt(),small.int);assertEquals(0xccf8f8f6.toInt(),small.int)
        }
        // A genuine source POI style must never become a32-point rank2 city label. Keep the existing
        // platform font/colour/glyph assertions and add the producing-boundary regression.
        val poi=MapTextPlatform.appearance(48,intArrayOf(6,5),5,0,4).order(ByteOrder.LITTLE_ENDIAN)
        poi.position(15*20);poi.int;poi.float;assertEquals(11f,poi.float,.001f)
        poi.int;assertEquals(0xccffffff.toInt(),poi.int)
        val pine=MapTextPlatform.appearance(94,intArrayOf(6,5),5,0,4).order(ByteOrder.LITTLE_ENDIAN)
        pine.position(15*20);pine.int;pine.float;assertEquals(10.5f,pine.float,.001f)
        assertEquals(0xff333333.toInt(),pine.int)
        // Purpose: catch city-style substitution at the actual native-to-platform appearance boundary.
        // Invocation: existing Actions Android contract suite, using the shipped Apple appearance asset.
        // Contract: source4961 is14pt at z13; water6632 is12pt blue, even when rank is zero.
        // Verification: these assertions fail with the former32pt fallback; device execution requires build.
        val place=MapTextPlatform.appearance(4961,intArrayOf(6,4),4,0).order(ByteOrder.LITTLE_ENDIAN)
        place.position(13*20);place.int;place.float;assertEquals(14f,place.float,.001f)
        val water=MapTextPlatform.appearance(6632,intArrayOf(),3,0).order(ByteOrder.LITTLE_ENDIAN)
        water.position(13*20);water.int;water.float;assertEquals(12f,water.float,.001f)
        assertEquals(0xff4892d4.toInt(),water.int)
        // PID111 "capitals" keeps the source characters and draws them as small caps (2026-12-14): the flagged run has
        // the plain run's glyph count and is not the upper-cased text's glyphs.
        val capsRun=glyphs(requireNotNull(MapTextPlatform.shape(14,1f,"New York",true,18))).map { it[1] }
        assertEquals(glyphs(requireNotNull(MapTextPlatform.shape(14,1f,"New York",false,18))).size,capsRun.size)
        assertNotEquals(glyphs(requireNotNull(MapTextPlatform.shape(14,1f,"NEW YORK",false,18))).map { it[1] },capsRun)
        var colour=false
        for(text in listOf("Broadway","A\u0301venue","شارع 12","רחוב 5","\uD83C\uDF0D")) {
            val run=requireNotNull(MapTextPlatform.shape(-1,1f,text,false))
            val gs=glyphs(run)
            colour=bitmap(gs.first(),32)||colour
            for(bucket in intArrayOf(16,48,64,96,128)) { bitmap(gs.first(),bucket) }
        }
        assertTrue("Android colour glyph must remain RGBA",colour)
        val a=glyphs(requireNotNull(MapTextPlatform.shape(-1,1f,"New York",false))).first()
        val b=glyphs(requireNotNull(MapTextPlatform.shape(-1,1f,"New Jersey",false))).first()
        assertArrayEquals("same font/glyph identity across different names",a,b)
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
