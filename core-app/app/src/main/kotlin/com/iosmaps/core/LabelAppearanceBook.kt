package com.iosmaps.core

import android.content.res.AssetManager
import android.graphics.Typeface
import java.nio.ByteBuffer
import java.nio.ByteOrder
import org.json.JSONArray
import org.json.JSONObject

/** Purpose: interpret the hash-bound Apple appearance facts in LABEL_TEXT_SPEC.md, independently of tiles.
 * Invocation: MapTextPlatform.boot on the native startup worker, then appearance on tile workers.
 * Contract: immutable after construction; parents/conditions validated and flattened once. A returned 24-row
 * table is cached by the native owner, shared by every label in that group. No View/Activity or mutable Paint.
 * Visual: source zoom-specific font, height, ink and halo, including the owner's small-street substitution.
 * Verification: Actions platform assertions and actual road/place tour; no translated implementation used. */
internal class LabelAppearanceBook(assets: AssetManager) {
    data class Face(val typeface: Typeface, val stretch: Float)
    private val source = JSONObject(assets.open("ios_label_appearance.json").bufferedReader().use { it.readText() })
    private val profiles = source.getJSONArray("profiles")
    private val sequences = source.getJSONArray("sequences")
    private val bases = source.getJSONArray("style_sequences")
    private val conditions = source.getJSONArray("conditions")
    private val flattened: Array<IntArray>
    private val roadDefault = Face(Typeface.create("sans-serif", Typeface.NORMAL), 1f)
    private val placeDefault = Face(Typeface.create("sans-serif-medium", Typeface.NORMAL), .9f)
    val faces: List<Face>
    val styleCount: Int get() = bases.length()
    private val small: Int
    private val fontIds: IntArray
    private val defaultIds: IntArray

    init {
        require(source.getInt("version") == 2 && source.getString("source_sha256") ==
            "bf7ac8fa4471dd352d1aadc0fb8e71b7d9753fefe0dbe4f75005b8f51d5daa44") { "label appearance identity" }
        val names = source.getJSONArray("fonts")
        faces = List(names.length()) { index ->
            val name = names.getString(index).lowercase(java.util.Locale.ROOT)
            val weight = when { "semibold" in name -> 600; "bold" in name -> 700; "medium" in name -> 500; else -> 400 }
            val family = when { "rounded" in name -> "sans-serif-rounded"; weight >= 500 -> "sans-serif-medium"; else -> "sans-serif" }
            val width = if("width=" in name) name.substringAfter("width=").substringBefore(',').toFloat()/100 else 1f
            require(width.isFinite() && width > 0) { "font width" }
            Face(Typeface.create(Typeface.create(family, Typeface.NORMAL), weight, "italic" in name), width)
        }
        // Descriptors with different source suffixes can select the same Android face/stretch. Canonical IDs
        // ensure that equivalent faces share a process word rather than causing duplicate shaping/rasterisation.
        fontIds = IntArray(faces.size) { i -> faces.indexOfFirst { it == faces[i] } }
        defaultIds = intArrayOf(faces.indexOf(roadDefault).let { if(it < 0) -1 else fontIds[it] },
            faces.indexOf(placeDefault).let { if(it < 0) -2 else fontIds[it] })
        for (i in 0 until profiles.length()) {
            val p = profiles.getJSONArray(i); require(p.length() == 5 && p.getInt(0) in -1 until faces.size)
            for (field in 1..2) if (!p.isNull(field)) rgba(p.getString(field))
            for (field in 3..4) if (!p.isNull(field)) require(p.getDouble(field).isFinite())
        }
        for (i in 0 until sequences.length()) {
            val s = sequences.getJSONArray(i); require(s.length() == 24)
            for (z in 0..23) require(s.getInt(z) in 0 until profiles.length())
        }
        for (i in 0 until bases.length()) require(bases.getInt(i) in 0 until sequences.length())
        for (i in 0 until conditions.length()) {
            val c = conditions.getJSONObject(i); require(c.getInt("sequence") in 0 until sequences.length())
            val clauses = c.getJSONArray("when")
            for (j in 0 until clauses.length()) {
                val clause = clauses.getJSONArray(j); require(clause.length() == 2)
                clause.getInt(0); val allowed = clause.getJSONArray(1)
                for (k in 0 until allowed.length()) allowed.getInt(k)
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
            fun append(id: Int) { require(id in 0 until conditions.length()); order.remove(id); order.add(id) }
            val p = parents.getJSONArray(style)
            for (i in 0 until p.length()) for (id in flatten(p.getInt(i))) append(id)
            val c = own.getJSONArray(style); for (i in 0 until c.length()) append(c.getInt(i))
            return order.toIntArray().also { rows[style] = it; visit[style] = 2 }
        }
        flattened = Array(styleCount) { flatten(it) }
        small = (0 until profiles.length()).firstOrNull {
            val p = profiles.getJSONArray(it)
            p.getInt(0) >= 0 && names.getString(p.getInt(0)) == "%\$default,medium-g4,width=100" &&
                !p.isNull(1) && rgba(p.getString(1)) == 0xff333333.toInt() &&
                !p.isNull(2) && rgba(p.getString(2)) == 0xccf8f8f6.toInt() &&
                !p.isNull(4) && p.getDouble(4) == 10.5
        } ?: error("required small-street profile missing")
    }

    fun face(index: Int): Face = when (index) {
        -1 -> roadDefault
        -2 -> placeDefault
        else -> faces[index]
    }

    /** Native-framed 24 x {font:i32,stretch:f32,height:f32,fill:ARGB32,halo:ARGB32}; little endian.
     * Invocation: native appearance cache miss only. Contract: field-wise null inheritance, ordered all-clause matches. */
    fun resolve(requestedStyle: Int, packedAttrs: IntArray, type: Int, requestedRank: Int): ByteBuffer {
        require(packedAttrs.size % 2 == 0)
        val point = type != 0
        val attrs = HashMap<Int, Int>()
        for (i in packedAttrs.indices step 2) attrs[packedAttrs[i]] = packedAttrs[i + 1]
        val rank = requestedRank.coerceIn(0, 100)
        val style = if (!point) requestedStyle else when (type) {
            2 -> 5199; 187 -> 5302; else -> 4112 + 13 * (rank.coerceIn(2, 13) - 2)
        }
        if (point) {
            attrs.clear()
            for ((k,v) in arrayOf(65537 to 0,65605 to 2,65617 to 0,65536 to 0,5 to 3,65573 to 0,65671 to 0,85 to rank)) attrs[k] = v
            attrs[6] = when(type) { 2 -> 2; 187 -> 187; else -> 3 }
        }
        val fonts = IntArray(24) { if(point) -2 else -1 }
        val fill = IntArray(24) { if(point) 0xff5a5e5e.toInt() else 0xff4d4d4d.toInt() }
        val halo = IntArray(24) { if(point) 0xccf8f8f6.toInt() else 0xb2ffffff.toInt() }
        val heights = FloatArray(24) { 10f }
        fun overlay(profile: Int, z: Int) {
            val p = profiles.getJSONArray(profile)
            if (p.getInt(0) >= 0) fonts[z] = p.getInt(0)
            if (!p.isNull(1)) fill[z] = rgba(p.getString(1))
            if (!p.isNull(2)) halo[z] = rgba(p.getString(2))
            if (!p.isNull(4)) heights[z] = p.getDouble(4).toFloat()
            else if (!p.isNull(3)) heights[z] = (p.getDouble(3) * 1.3).toFloat()
        }
        fun sequence(id: Int) { val row = sequences.getJSONArray(id); for(z in 0..23) overlay(row.getInt(z), z) }
        if (type == 190) { for(z in 0..23) overlay(small,z) }
        else if (style in 0 until styleCount) {
            sequence(bases.getInt(style))
            for (id in flattened[style]) {
                val c = conditions.getJSONObject(id); val clauses = c.getJSONArray("when")
                val match = (0 until clauses.length()).all { i ->
                    val clause = clauses.getJSONArray(i); val value = attrs[clause.getInt(0)]
                    val allowed = clause.getJSONArray(1)
                    value != null && (0 until allowed.length()).any { allowed.getInt(it) == value }
                }
                if(match) sequence(c.getInt("sequence"))
            }
        }
        if(!point) { for(z in 0..23) { if(luminance(fill[z]) > luminance(halo[z])) overlay(small,z) } }
        return ByteBuffer.allocateDirect(24 * 20).order(ByteOrder.LITTLE_ENDIAN).apply {
            for(z in 0..23) { val font = when(fonts[z]) { -1 -> defaultIds[0]; -2 -> defaultIds[1]; else -> fontIds[fonts[z]] }; putInt(font); putFloat(face(font).stretch); putFloat(heights[z]); putInt(fill[z]); putInt(halo[z]) }
            flip()
        }
    }
    private fun rgba(value: String): Int {
        require(value.matches(Regex("#[0-9a-fA-F]{8}")))
        val n = value.substring(1).toLong(16)
        return ((n ushr 8) or ((n and 255) shl 24)).toInt()
    }
    private fun luminance(c: Int): Int = 299 * (c ushr 16 and 255) + 587 * (c ushr 8 and 255) + 114 * (c and 255)
}
