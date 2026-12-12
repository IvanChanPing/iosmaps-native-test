package com.iosmaps.core

import android.content.res.AssetManager
import android.graphics.Typeface
import android.graphics.fonts.Font
import android.graphics.fonts.FontFamily
import android.graphics.fonts.FontStyle
import java.nio.ByteBuffer
import java.nio.ByteOrder
import org.json.JSONArray
import org.json.JSONObject

/** Purpose: interpret the hash-bound Apple appearance facts in LABEL_TEXT_SPEC.md, independently of tiles.
 * Invocation: MapTextPlatform.boot on the native startup worker, then appearance on tile workers.
 * Contract: JSON exists only during construction; profiles, sequences and clauses become plain primitive arrays.
 * Parents/conditions are validated and flattened once. A returned 24-row
 * table is cached by the native owner, shared by every label in that group. No View/Activity or mutable Paint.
 * Visual: source zoom-specific font, height, ink and halo, including the owner's small-street substitution.
 * Verification: Actions platform assertions and actual road/place tour; no translated implementation used. */
internal class LabelAppearanceBook(assets: AssetManager) {
    data class Face(val typeface: Typeface, val stretch: Float)
    private val profileFonts: IntArray
    private val profileFill: IntArray
    private val profileHalo: IntArray
    private val profileHeight: FloatArray
    private val profilePresent: ByteArray
    private val sequences: Array<IntArray>
    private val bases: IntArray
    private val conditionSequences: IntArray
    private val conditionClauses: Array<Array<IntArray>> // key followed by allowed values
    private val flattened: Array<IntArray>
    // Purpose: share one mapped SF data owner across every axis variant and repeated descriptor.
    // Invocation: startup worker before defaults/appearance tables. Contract: Font.Builder(Font) retains
    // source identity; Font.equals can use its native identity shortcut instead of comparing7.8MB buffers.
    // Verification: TextContractTest compares real shaped fonts' source IDs across different width axes.
    private val sourceFont = Font.Builder(assets, "map-fonts/SFUI.ttf")
        .setWeight(400).setSlant(FontStyle.FONT_SLANT_UPRIGHT).build()
    private val sourceFaces = HashMap<Pair<Int, Float>, Face>()
    private val roadDefault = sourceUprightFace(400, 100f)
    private val placeDefault = sourceUprightFace(500, 90f)
    val faces: List<Face>
    val styleCount: Int get() = bases.size
    private val small: Int
    private val fontIds: IntArray
    private val defaultIds: IntArray

    init {
        val source = JSONObject(assets.open("ios_label_appearance.json").bufferedReader().use { it.readText() })
        require(source.getInt("version") == 2 && source.getString("source_sha256") ==
            "bf7ac8fa4471dd352d1aadc0fb8e71b7d9753fefe0dbe4f75005b8f51d5daa44") { "label appearance identity" }
        val names = source.getJSONArray("fonts")
        faces = List(names.length()) { index ->
            val name = names.getString(index).lowercase(java.util.Locale.ROOT)
            val weight = when { "black" in name -> 900; "heavy" in name -> 800; "semibold" in name -> 600; "bold" in name -> 700; "medium" in name -> 500; else -> 400 }
            val family = when { "rounded" in name -> "sans-serif-rounded"; "%\$compact" in name -> "sans-serif-condensed"; else -> "sans-serif" }
            val width = if("width=" in name) name.substringAfter("width=").substringBefore(',').toFloat()/100 else 1f
            require(width.isFinite() && width > 0) { "font width" }
            if (name.startsWith("%\$default") && "italic" !in name && "rounded" !in name)
                sourceUprightFace(weight, width * 100)
            else Face(Typeface.create(Typeface.create(family, Typeface.NORMAL), weight, "italic" in name), width)
        }
        // Descriptors with different source suffixes can select the same Android face/stretch. Canonical IDs
        // ensure that equivalent faces share a process word rather than causing duplicate shaping/rasterisation.
        fontIds = IntArray(faces.size) { i -> faces.indexOfFirst { it == faces[i] } }
        defaultIds = intArrayOf(faces.indexOf(roadDefault).let { if(it < 0) -1 else fontIds[it] },
            faces.indexOf(placeDefault).let { if(it < 0) -2 else fontIds[it] })
        val profiles = source.getJSONArray("profiles")
        profileFonts = IntArray(profiles.length())
        profileFill = IntArray(profiles.length()); profileHalo = IntArray(profiles.length())
        profileHeight = FloatArray(profiles.length()); profilePresent = ByteArray(profiles.length())
        for (i in 0 until profiles.length()) {
            val p = profiles.getJSONArray(i); require(p.length() == 5 && p.getInt(0) in -1 until faces.size)
            profileFonts[i] = p.getInt(0)
            var present = 0
            if (!p.isNull(1)) { profileFill[i] = rgba(p.getString(1)); present = present or 1 }
            if (!p.isNull(2)) { profileHalo[i] = rgba(p.getString(2)); present = present or 2 }
            for (field in 3..4) if (!p.isNull(field)) require(p.getDouble(field).isFinite())
            if (!p.isNull(4) || !p.isNull(3)) {
                profileHeight[i] = if (!p.isNull(4)) p.getDouble(4).toFloat() else (p.getDouble(3) * 1.3).toFloat()
                require(profileHeight[i].isFinite()); present = present or 4
            }
            profilePresent[i] = present.toByte()
        }
        fun ints(row: JSONArray) = IntArray(row.length()) { row.getInt(it) }
        val sequenceRows = source.getJSONArray("sequences")
        sequences = Array(sequenceRows.length()) { i ->
            ints(sequenceRows.getJSONArray(i)).also { row ->
                require(row.size == 24 && row.all { it in profileFonts.indices })
            }
        }
        bases = ints(source.getJSONArray("style_sequences"))
        require(bases.all { it in sequences.indices })
        val conditions = source.getJSONArray("conditions")
        conditionSequences = IntArray(conditions.length())
        conditionClauses = Array(conditions.length()) { i ->
            val c = conditions.getJSONObject(i)
            conditionSequences[i] = c.getInt("sequence").also { require(it in sequences.indices) }
            val clauses = c.getJSONArray("when")
            Array(clauses.length()) { j ->
                val clause = clauses.getJSONArray(j); require(clause.length() == 2)
                val key = clause.getInt(0); val allowed = clause.getJSONArray(1)
                IntArray(allowed.length() + 1) { k -> if (k == 0) key else allowed.getInt(k - 1) }
            }
        }
        val parents = source.getJSONArray("style_parents"); val own = source.getJSONArray("style_conditions")
        require(parents.length() == styleCount && own.length() == styleCount)
        val visit = ByteArray(styleCount); val rows = arrayOfNulls<IntArray>(styleCount)
        fun flatten(style: Int): IntArray {
            require(style in 0 until styleCount && visit[style] != 1.toByte()) { "label inheritance cycle/range" }
            rows[style]?.let { return it }
            visit[style] = 1
            val order = LinkedHashSet<Int>()
            fun append(id: Int) { require(id in conditionSequences.indices); order.remove(id); order.add(id) }
            val p = parents.getJSONArray(style)
            for (i in 0 until p.length()) for (id in flatten(p.getInt(i))) append(id)
            val c = own.getJSONArray(style); for (i in 0 until c.length()) append(c.getInt(i))
            return order.toIntArray().also { rows[style] = it; visit[style] = 2 }
        }
        flattened = Array(styleCount) { flatten(it) }
        small = profileFonts.indices.firstOrNull {
            profileFonts[it] >= 0 && names.getString(profileFonts[it]) == "%\$default,medium-g4,width=100" &&
                profilePresent[it].toInt() == 7 && profileFill[it] == 0xff333333.toInt() &&
                profileHalo[it] == 0xccf8f8f6.toInt() && profileHeight[it] == 10.5f
        } ?: error("required small-street profile missing")
    }

    /** Purpose: render upright default map labels with the retained iOS SF UI outlines and designed width axis.
     * Invocation: startup worker constructs immutable faces; shaping and raster workers share those faces.
     * Contract: SFUI.ttf from24B156; all variants clone one Font data owner and identical(weight,width)
     * descriptors reuse one Face. wght/width remain resolved values, opsz32 is the canonical shaping size;
     * sans-serif remains the system fallback. Named/italic/rounded routes remain separate.
     * Visual: narrow place labels keep designed stroke proportions rather than squeezing an Android font.
     * Verification: retained font axes/advance probes and Android TextContractTest checks the shaping font axes. */
    private fun sourceUprightFace(weight: Int, width: Float): Face {
        require(width in 30f..150f)
        return sourceFaces.getOrPut(weight to width) {
            val font = Font.Builder(sourceFont).setWeight(weight).setSlant(FontStyle.FONT_SLANT_UPRIGHT)
                .setFontVariationSettings("'wght' $weight, 'wdth' $width, 'opsz' 32").build()
            val face = Typeface.CustomFallbackBuilder(FontFamily.Builder(font).build())
                .setStyle(FontStyle(weight, FontStyle.FONT_SLANT_UPRIGHT)).setSystemFallback("sans-serif").build()
            Face(face, 1f)
        }
    }

    fun face(index: Int): Face = when (index) {
        -1 -> roadDefault
        -2 -> placeDefault
        else -> faces[index]
    }

    /** Native-framed 24 x {font:i32,stretch:f32,height:f32,fill:ARGB32,halo:ARGB32}; little endian.
     * Invocation: native appearance cache miss only. Contract: field-wise null inheritance, ordered all-clause matches. */
    fun resolve(requestedStyle: Int, packedAttrs: IntArray, type: Int, requestedRank: Int, poi: Boolean = false): ByteBuffer {
        require(packedAttrs.size % 2 == 0)
        val point = type != 0
        val attrs = HashMap<Int, Int>()
        for (i in packedAttrs.indices step 2) attrs[packedAttrs[i]] = packedAttrs[i + 1]
        val rank = requestedRank.coerceIn(0, 100)
        // Purpose: retain the source-matched geographic style as well as POI category styles.
        // Invocation: native appearance cache miss after Sheet::match on the feature attributes.
        // Contract: matched points keep their attributes/conditions; only an unmatched geographic point
        // uses the legacy rank fallback. VectorKit PointLabelFeature::styleAttributes preserves source pairs.
        // Visual: neighbourhood/water labels use their own sizes and ink, not a32pt city substitution.
        // Verification: TextContractTest exercises matched place/water styles and existing POI/street rules.
        val matched = requestedStyle in 0 until styleCount
        val style = if (!point || poi || matched) requestedStyle else when (type) {
            2 -> 5199; 187 -> 5302; else -> 4112 + 13 * (rank.coerceIn(2, 13) - 2)
        }
        if (point && !poi && !matched) {
            attrs.clear()
            for ((k,v) in arrayOf(65537 to 0,65605 to 2,65617 to 0,65536 to 0,5 to 3,65573 to 0,65671 to 0,85 to rank)) attrs[k] = v
            attrs[6] = when(type) { 2 -> 2; 187 -> 187; else -> 3 }
        }
        val fonts = IntArray(24) { if(point) -2 else -1 }
        val fill = IntArray(24) { if(point) 0xff5a5e5e.toInt() else 0xff4d4d4d.toInt() }
        val halo = IntArray(24) { if(point) 0xccf8f8f6.toInt() else 0xb2ffffff.toInt() }
        val heights = FloatArray(24) { 10f }
        fun overlay(profile: Int, z: Int) {
            if (profileFonts[profile] >= 0) fonts[z] = profileFonts[profile]
            val present = profilePresent[profile].toInt()
            if ((present and 1) != 0) fill[z] = profileFill[profile]
            if ((present and 2) != 0) halo[z] = profileHalo[profile]
            if ((present and 4) != 0) heights[z] = profileHeight[profile]
        }
        fun sequence(id: Int) { val row = sequences[id]; for(z in 0..23) overlay(row[z], z) }
        if (type == 190 && !poi) { for(z in 0..23) overlay(small,z) }
        else if (style in 0 until styleCount) {
            sequence(bases[style])
            for (id in flattened[style]) {
                val match = conditionClauses[id].all { clause ->
                    val value = attrs[clause[0]]
                    value != null && (1 until clause.size).any { clause[it] == value }
                }
                if(match) sequence(conditionSequences[id])
            }
        }
        if(!point) { for(z in 0..23) { if(luminance(fill[z]) > luminance(halo[z])) overlay(small,z) } }
        return ByteBuffer.allocateDirect(24 * 20).order(ByteOrder.LITTLE_ENDIAN).apply {
            for(z in 0..23) { val font = when(fonts[z]) { -1 -> defaultIds[0]; -2 -> defaultIds[1]; else -> fontIds[fonts[z]] }; putInt(font); putFloat(face(font).stretch); putFloat(heights[z]); putInt(fill[z]); putInt(halo[z]) }
            flip()
        }
    }
    private fun rgba(value: String): Int {
        require(value.length == 9 && value[0] == '#')
        require((1..8).all { value[it] in '0'..'9' || value[it] in 'a'..'f' || value[it] in 'A'..'F' })
        val n = value.substring(1).toLong(16)
        return ((n ushr 8) or ((n and 255) shl 24)).toInt()
    }
    private fun luminance(c: Int): Int = 299 * (c ushr 16 and 255) + 587 * (c ushr 8 and 255) + 114 * (c and 255)
}
