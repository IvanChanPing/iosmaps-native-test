package com.iosmaps.core

import android.graphics.Typeface
import java.io.IOException
import java.util.Locale
import org.json.JSONArray
import org.json.JSONException
import org.json.JSONObject

/** Purpose: retain the recovered Apple label appearance and existing owner-selected small street look in Kotlin.
 * Invocation: CoreText's native worker bridge, once per process; never from Compose or the render thread.
 * Contract: exact stylesheet digest, 24 zoom rows, inherited conditional profiles and platform typefaces.
 * Visual: source foreground/halo/font proportions; state/borough casing and class mapping retain the earlier owner.
 * Verification: asset provenance/count checks and Actions JNI/text captures; system faces remain an explicit substitute. */
internal class CoreLabelAppearance(bytes: ByteArray, styleCount: Int) {
    class Profile(val font: Int, fill: Int?, halo: Int?, height: Float?, val face: Typeface?, val width: Float) {
        val hasFill = fill != null
        val hasHalo = halo != null
        val hasHeight = height != null
        val fill = fill ?: 0
        val halo = halo ?: 0
        val height = height ?: 10f

        fun over(base: Profile) = Profile(
            if (font < 0) base.font else font, if (hasFill) fill else base.fill,
            if (hasHalo) halo else base.halo, if (hasHeight) height else base.height,
            if (font < 0) base.face else face, if (font < 0) base.width else width,
        )
    }

    private val profiles: Array<Profile>
    private val sequences: Array<Array<Profile>>
    private val baseSequence: IntArray
    private val inheritedConditions: Array<IntArray?>
    private val predicates: Array<Array<IntArray>>
    private val conditionSequence: IntArray
    private val roadDefault = Profile(-1, 0xff4d4d4d.toInt(), 0xb2ffffff.toInt(), 10f,
        Typeface.create("sans-serif", Typeface.NORMAL), 1f)
    private val placeDefault = Profile(-1, 0xff5a5e5e.toInt(), 0xccf8f8f6.toInt(), 10f,
        Typeface.create("sans-serif-medium", Typeface.NORMAL), 0.9f)
    private val smallStreet: Profile
    private val places = Array(3) { Array(101) { emptyArray<Profile>() } }

    init {
        try {
            val root = JSONObject(bytes.toString(Charsets.UTF_8))
            if (root.getInt("version") != 2 || root.getString("source_sha256") !=
                "bf7ac8fa4471dd352d1aadc0fb8e71b7d9753fefe0dbe4f75005b8f51d5daa44")
                throw IOException("Label appearance revision mismatch")
            val names = root.getJSONArray("fonts")
            val widths = FloatArray(names.length()) { 1f }
            val faces = Array(names.length()) { i ->
                val name = names.getString(i).lowercase(Locale.ROOT)
                val weight = when {
                    "semibold" in name -> 600
                    "bold" in name -> 700
                    "medium" in name -> 500
                    else -> 400
                }
                val family = Typeface.create(if ("rounded" in name) "sans-serif-rounded"
                    else if (weight >= 500) "sans-serif-medium" else "sans-serif", Typeface.NORMAL)
                for (part in name.split(',')) if (part.startsWith("width=")) widths[i] = part.substring(6).toFloat() / 100f
                if (!widths[i].isFinite() || widths[i] <= 0) throw IOException("Invalid label font width")
                Typeface.create(family, weight, "italic" in name) // minSdk29; weighted API introduced at28
            }
            val rawProfiles = root.getJSONArray("profiles")
            profiles = Array(rawProfiles.length()) { i ->
                val row = rawProfiles.getJSONArray(i)
                val font = row.getInt(0)
                if (font < -1 || font >= faces.size || row.length() != 5) throw IOException("Invalid label profile")
                val height = when {
                    !row.isNull(4) -> row.getDouble(4).toFloat()
                    !row.isNull(3) -> row.getDouble(3).toFloat() * 1.3f
                    else -> null
                }
                if (height != null && (!height.isFinite() || height < 0)) throw IOException("Invalid label height")
                Profile(font, color(row, 1), color(row, 2), height, if (font < 0) null else faces[font],
                    if (font < 0) 1f else widths[font])
            }
            smallStreet = profiles.firstOrNull { p -> p.font >= 0 &&
                names.getString(p.font) == "%\$default,medium-g4,width=100" && p.hasFill &&
                p.fill == 0xff333333.toInt() && p.hasHalo && p.halo == 0xccf8f8f6.toInt() &&
                p.hasHeight && p.height == 10.5f } ?: throw IOException("Small street-name profile missing")
            val rawSequences = root.getJSONArray("sequences")
            sequences = Array(rawSequences.length()) { i ->
                val row = rawSequences.getJSONArray(i)
                if (row.length() != 24) throw IOException("Invalid label zoom sequence")
                Array(24) { z -> profiles[index(row.getInt(z), profiles.size)] }
            }
            val ids = root.getJSONArray("style_sequences")
            if (ids.length() != styleCount) throw IOException("Label and road style counts differ")
            baseSequence = IntArray(styleCount) { index(ids.getInt(it), sequences.size) }
            val conditions = root.getJSONArray("conditions")
            conditionSequence = IntArray(conditions.length())
            predicates = Array(conditions.length()) { i ->
                val condition = conditions.getJSONObject(i)
                conditionSequence[i] = index(condition.getInt("sequence"), sequences.size)
                val clauses = condition.getJSONArray("when")
                Array(clauses.length()) { j ->
                    val pair = clauses.getJSONArray(j)
                    val values = pair.getJSONArray(1)
                    IntArray(values.length() + 1) { k -> if (k == 0) pair.getInt(0) else values.getInt(k - 1) }
                }
            }
            val parents = root.getJSONArray("style_parents")
            val own = root.getJSONArray("style_conditions")
            if (parents.length() != styleCount || own.length() != styleCount) throw IOException("Invalid label inheritance")
            inheritedConditions = arrayOfNulls(styleCount)
            val active = BooleanArray(styleCount)
            for (i in 0 until styleCount) flatten(i, parents, own, active)
            val attrs = hashMapOf(65537 to 0, 65605 to 2, 65617 to 0, 65536 to 0, 5 to 3, 65573 to 0, 65671 to 0)
            val cities = intArrayOf(4112, 4125, 4138, 4151, 4164, 4177, 4190, 4203, 4216, 4229, 4242, 4255)
            for (rank in 0..100) {
                attrs[85] = rank
                attrs[6] = 2
                places[0][rank] = resolve(5199, attrs, true)
                attrs[6] = 187
                places[1][rank] = resolve(5302, attrs, true)
                attrs[6] = 3
                places[2][rank] = resolve(cities[rank.coerceIn(2, 13) - 2], attrs, true)
            }
        } catch (bad: JSONException) {
            throw IOException("Invalid label appearance data", bad)
        } catch (bad: NumberFormatException) {
            throw IOException("Invalid label appearance data", bad)
        }
    }

    /** Purpose: flatten source conditional inheritance once, preserving parent override order.
     * Invocation: constructor only. Contract: recursion guard rejects cycles; cached arrays never change after load.
     * Verification: retained appearance fixture and Actions asset initialization. */
    private fun flatten(style: Int, parents: JSONArray, own: JSONArray, active: BooleanArray): IntArray {
        inheritedConditions[style]?.let { return it }
        if (active[style]) throw IOException("Cyclic label appearance inheritance")
        active[style] = true
        val result = LinkedHashSet<Int>()
        var row = parents.getJSONArray(style)
        for (j in 0 until row.length()) for (c in flatten(index(row.getInt(j), baseSequence.size), parents, own, active)) {
            result.remove(c)
            result.add(c)
        }
        row = own.getJSONArray(style)
        for (j in 0 until row.length()) result.add(index(row.getInt(j), predicates.size))
        active[style] = false
        return result.toIntArray().also { inheritedConditions[style] = it }
    }

    /** Purpose: sample only immutable source appearance while the worker owns feature attributes.
     * Invocation: CoreText profiles and constructor place presets. Contract: 24 rows; inherited predicates retain
     * source order, and the owner's small dark street override stays independent of geometry/visibility.
     * Verification: Actions source profiles/JNI/rendering; no GPU or placement work here. */
    fun resolve(style: Int, attrs: Map<Int, Int>, place: Boolean): Array<Profile> {
        val fallback = if (place) placeDefault else roadDefault
        if (style !in baseSequence.indices) return Array(24) { fallback }
        val result = Array(24) { z -> sequences[baseSequence[style]][z].over(fallback) }
        for (c in requireNotNull(inheritedConditions[style])) {
            val matches = predicates[c].all { clause -> attrs[clause[0]]?.let { value ->
                (1 until clause.size).any { clause[it] == value } } ?: false }
            if (matches) for (z in 0..23) result[z] = sequences[conditionSequence[c]][z].over(result[z])
        }
        if (!place) for (z in 0..23) {
            val look = result[z]
            if (look.hasFill && look.hasHalo && luminance(look.fill) > luminance(look.halo)) result[z] = smallStreet
        }
        return result
    }

    fun point(type: Int, rank: Int, zoom: Int): Profile {
        if (type == 190) return smallStreet
        return places[if (type == 2) 0 else if (type == 187) 1 else 2][rank.coerceIn(0, 100)][zoom.coerceIn(0, 23)]
    }

    companion object {
        private fun index(value: Int, length: Int): Int {
            if (value !in 0 until length) throw IOException("Label appearance index out of bounds")
            return value
        }

        private fun color(row: JSONArray, field: Int): Int? {
            if (row.isNull(field)) return null
            val text = row.getString(field)
            if (!text.matches(Regex("#[0-9a-fA-F]{8}"))) throw IOException("Invalid label RGBA")
            val rgba = text.substring(1).toLong(16)
            return ((rgba ushr 8) or ((rgba and 255) shl 24)).toInt()
        }

        private fun luminance(argb: Int) = 299 * (argb shr 16 and 255) +
            587 * (argb shr 8 and 255) + 114 * (argb and 255)

        fun placeText(type: Int, text: String) = if (type == 2 || type == 187) text.uppercase(Locale.ROOT) else text
    }
}
