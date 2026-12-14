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
    // iOS draws "italic" descriptors with the system italic face (FontKey italic -> CTFontSymbolicTraits bit0), which is
    // SFUIItalic.ttf from the same 24B156 Fonts/Core folder as SFUI.ttf (axes opsz 17..28, wght; no wdth).
    private val italicFont = Font.Builder(assets, "map-fonts/SFUIItalic.ttf")
        .setWeight(400).setSlant(FontStyle.FONT_SLANT_ITALIC).build()
    /** One SF face request: italic file or upright file, resolved wght axis value and wdth (upright only). */
    private data class SfSpec(val italic: Boolean, val weight: Float, val width: Float)
    private val sourceFaces = java.util.concurrent.ConcurrentHashMap<Pair<SfSpec, Float>, Face>()
    private val roadSpec = SfSpec(false, 400f, 100f)
    private val placeSpec = SfSpec(false, 500f, 90f)
    private val roadDefault = sourceFace(roadSpec, CANONICAL_OPSZ)
    private val placeDefault = sourceFace(placeSpec, CANONICAL_OPSZ)
    private val specs: Array<SfSpec?>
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
        specs = Array(names.length()) { sfSpec(names.getString(it)) }
        faces = List(names.length()) { index ->
            specs[index]?.let { return@List sourceFace(it, CANONICAL_OPSZ) }
            val name = names.getString(index).lowercase(java.util.Locale.ROOT)
            val weight = when { "black" in name -> 900; "heavy" in name -> 800; "semibold" in name -> 600; "bold" in name -> 700; "medium" in name -> 500; else -> 400 }
            val family = when { "rounded" in name -> "sans-serif-rounded"; "%\$compact" in name -> "sans-serif-condensed"; else -> "sans-serif" }
            val width = if("width=" in name) name.substringAfter("width=").substringBefore(',').toFloat()/100 else 1f
            require(width.isFinite() && width > 0) { "font width" }
            Face(Typeface.create(Typeface.create(family, Typeface.NORMAL), weight, "italic" in name), width)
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

    /** Purpose: one SF face per (descriptor, optical size), the way VectorKit grl::FontManager::fontForKey builds it.
     * Invocation: startup (canonical representatives) and tile-worker shaping (per point bucket); thread-safe cache.
     * Contract (REA 24B156, evidence font-fontforkey/font-fontkey-init 2026-12-14): wght = resolved axis value,
     * wdth = descriptor width (upright file only), opsz = the font size the key was made with (clamped to the file's
     * axis range). Italic descriptors use SFUIItalic.ttf. All variants clone one Font data owner per file.
     * Visual: the shaped Font object carries these axes, so glyph rasters (PlatformGlyphs.raster) draw the same outlines.
     * Verification: TextContractTest checks the shaped run's opsz/wght/wdth axes and the italic file. */
    private fun sourceFace(spec: SfSpec, points: Float): Face {
        require(spec.width in 30f..150f && spec.weight in 1f..1000f)
        val opsz = points.coerceIn(17f, if (spec.italic) 28f else 96f)
        return sourceFaces.computeIfAbsent(spec to opsz) {
            val slant = if (spec.italic) FontStyle.FONT_SLANT_ITALIC else FontStyle.FONT_SLANT_UPRIGHT
            val axes = if (spec.italic) "'wght' ${spec.weight}, 'opsz' $opsz"
                else "'wght' ${spec.weight}, 'wdth' ${spec.width}, 'opsz' $opsz"
            val weight = spec.weight.toInt().coerceIn(1, 1000)
            val font = Font.Builder(if (spec.italic) italicFont else sourceFont).setWeight(weight).setSlant(slant)
                .setFontVariationSettings(axes).build()
            val face = Typeface.CustomFallbackBuilder(FontFamily.Builder(font).build())
                .setStyle(FontStyle(weight, slant)).setSystemFallback("sans-serif").build()
            Face(face, 1f)
        }
    }

    /** Purpose: port of esl::FontKey::initialize + esl::toFontWeight + toFontWeightAxisValue (REA 24B156 2026-12-14).
     * Contract: "%$" system descriptors only; tokens are lower-cased (FontKey::tokenize); weight word with optional
     * "-gN" (N clamped 1..4) moves the wght axis N/5 of the way to the next weight enum (not for black); no weight
     * word = medium (grl::FontKey passes FontWeight 4); "width=" sets wdth; italic picks the italic file.
     * rounded/compact/condensed are separate SF designs not bundled here -> null keeps the Android route (they only
     * appear in dark/offline/Munin styles). styl-alt/lower-case features are not applied (not used by light labels). */
    private fun sfSpec(descriptor: String): SfSpec? {
        if (!descriptor.startsWith("%\$")) return null
        var weight = 4; var grade = 0; var width = 100f; var italic = false
        for (raw in descriptor.substring(2).split(',')) {
            val token = raw.filterNot { it.isWhitespace() }.lowercase(java.util.Locale.ROOT)
            when {
                token == "italic" -> italic = true
                token == "rounded" || token == "compact" || token == "condensed" -> return null
                token == "default" || token.isEmpty() -> {}
                "width=" in token -> token.substringAfterLast('=').toFloatOrNull()?.let { if (it != 0f) width = it }
                "styl-alt=" in token || "lower-case=" in token -> {}
                else -> {
                    val g = token.indexOf("-g")
                    val w = WEIGHT_NAMES.indexOf(if (g < 0) token else token.substring(0, g))
                    if (w >= 0) { weight = w; if (g >= 0) grade = (token.getOrNull(g + 2)?.digitToIntOrNull() ?: 0).coerceIn(1, 4) }
                }
            }
        }
        var axis = WEIGHT_AXIS[weight]
        if (grade > 0 && weight != 8) axis += (WEIGHT_AXIS[weight + 1] - axis) * grade / 5f
        return SfSpec(italic, axis, if (italic) 100f else width)
    }

    fun face(index: Int): Face = when (index) {
        -1 -> roadDefault
        -2 -> placeDefault
        else -> faces[index]
    }

    /** Shaping face for a label at [points] (the integer source-point bucket): SF descriptors get opsz = points,
     * like VectorKit (fontForKey sets opsz to the key's font size). Other faces are size independent. */
    fun face(index: Int, points: Int): Face {
        val spec = when (index) { -1 -> roadSpec; -2 -> placeSpec; else -> specs.getOrNull(index) }
        return if (spec == null) face(index) else sourceFace(spec, points.toFloat())
    }

    companion object {
        /** Representative optical size for the startup faces (identity / tests); shaping uses the point size. */
        private const val CANONICAL_OPSZ = 32f
        // esl::toFontWeight enum order and esl::toFontWeightAxisValue values (REA 24B156 0x1b68f6ecc / 0x1b69c6970).
        private val WEIGHT_NAMES = listOf("ultralight", "light", "thin", "regular", "medium", "semibold", "bold", "heavy", "black")
        private val WEIGHT_AXIS = floatArrayOf(200f, 300f, 100f, 400f, 500f, 600f, 700f, 800f, 900f)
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
