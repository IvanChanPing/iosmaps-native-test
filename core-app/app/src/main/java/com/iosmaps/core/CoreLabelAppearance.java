package com.iosmaps.core;

import android.graphics.Paint;
import android.graphics.Typeface;
import android.os.Build;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.HashMap;
import java.util.LinkedHashSet;
import java.util.Locale;
import java.util.Map;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

/**
 * Purpose: supply recovered iOS label appearance to the existing native-map engine.
 * Invocation: CoreText loads once on native tile workers; geometry resolves appearance
 * per attribute group; the Vulkan text pass and platform raster worker consume immutable profiles.
 * Contract: no network, GPU resources, placement, timing or collision policy is owned here.
 * The 24 integer-zoom rows retain source colors, font descriptors and packed text heights.
 * Android system faces substitute for iOS fonts; conditional appearance resolves on workers.
 * Visual: road names use the recovered foreground/halo and weight; city/state/country text
 * uses source appearance with an app-owned class mapping and original source text casing.
 * Verification: 11,572 source-style rows and 18 packed-height fixture samples reconciled;
 * Android compilation and actual phone presentation are separate checks.
 */
final class CoreLabelAppearance {
    static final class Profile {
        final int font, fill, halo;
        final float height, width;
        final boolean hasFill, hasHalo, hasHeight;
        final Typeface face;
        final String key;
        Profile(int font, Integer fill, Integer halo, Float height, Typeface face, float width) {
            this.font = font; hasFill = fill != null; hasHalo = halo != null; hasHeight = height != null;
            this.fill = fill == null ? 0 : fill; this.halo = halo == null ? 0 : halo;
            this.height = height == null ? 10f : height; this.face = face; this.width = width;
            key = font + ":" + this.fill + ":" + this.halo + ":" + Float.floatToIntBits(this.height);
        }
        Profile over(Profile base) {
            return new Profile(font < 0 ? base.font : font, hasFill ? fill : base.fill,
                    hasHalo ? halo : base.halo, hasHeight ? height : base.height,
                    font < 0 ? base.face : face, font < 0 ? base.width : width);
        }
        String key(String text, boolean place) { return (place ? "place:" : "road:") + key + ":" + text; }
    }
    private final Profile[] profiles;
    private final Profile[][] sequences;
    private final int[] baseSequence;
    private final int[][] inheritedConditions;
    private final int[][][] predicates;
    private final int[] conditionSequence;
    private final Profile roadDefault, placeDefault;
    // The small street-name look (user 2026-12-03 "good" screenshot): source font "%$default,medium-g4,width=100",
    // fill #333333, halo #f8f8f6cc, height 10.5. Used for house numbers and for any light-on-dark street style.
    private Profile smallStreet;
    private final Profile[][][] places = new Profile[3][101][];

    CoreLabelAppearance(byte[] bytes, int styleCount) throws IOException {
        try {
            JSONObject root = new JSONObject(new String(bytes, StandardCharsets.UTF_8));
            if (root.getInt("version") != 2 || !root.getString("source_sha256").equals(
                    "bf7ac8fa4471dd352d1aadc0fb8e71b7d9753fefe0dbe4f75005b8f51d5daa44"))
                throw new IOException("Label appearance revision mismatch");
            JSONArray names = root.getJSONArray("fonts");
            Typeface[] faces = new Typeface[names.length()]; float[] widths = new float[names.length()];
            for (int i = 0; i < faces.length; i++) {
                String name = names.getString(i).toLowerCase(Locale.ROOT);
                int weight = name.contains("semibold") ? 600 : name.contains("bold") ? 700
                        : name.contains("medium") ? 500 : 400;
                Typeface family = Typeface.create(name.contains("rounded") ? "sans-serif-rounded"
                        : weight >= 500 ? "sans-serif-medium" : "sans-serif", Typeface.NORMAL);
                faces[i] = Build.VERSION.SDK_INT >= 28 ? Typeface.create(family, weight, name.contains("italic"))
                        : Typeface.create(family, name.contains("italic") ? Typeface.ITALIC : Typeface.NORMAL);
                widths[i] = 1f;
                for (String part : name.split(",")) if (part.startsWith("width="))
                    widths[i] = Float.parseFloat(part.substring(6)) / 100f;
                if (!Float.isFinite(widths[i]) || widths[i] <= 0f) throw new IOException("Invalid label font width");
            }
            roadDefault = new Profile(-1, 0xff4d4d4d, 0xb2ffffff, 10f,
                    Typeface.create("sans-serif", Typeface.NORMAL), 1f);
            placeDefault = new Profile(-1, 0xff5a5e5e, 0xccf8f8f6, 10f,
                    Typeface.create("sans-serif-medium", Typeface.NORMAL), 0.9f);
            JSONArray rawProfiles = root.getJSONArray("profiles"); profiles = new Profile[rawProfiles.length()];
            for (int i = 0; i < profiles.length; i++) {
                JSONArray v = rawProfiles.getJSONArray(i); int font = v.getInt(0);
                if (font < -1 || font >= faces.length || v.length() != 5) throw new IOException("Invalid label profile");
                Float height = null;
                if (!v.isNull(4)) height = Float.valueOf((float) v.getDouble(4));
                else if (!v.isNull(3)) height = Float.valueOf((float) v.getDouble(3) * 1.3f);
                if (height != null && (!Float.isFinite(height) || height < 0f)) throw new IOException("Invalid label height");
                profiles[i] = new Profile(font, color(v, 1), color(v, 2), height,
                        font < 0 ? null : faces[font], font < 0 ? 1f : widths[font]);
            }
            for (int i = 0; i < profiles.length && smallStreet == null; i++) {
                Profile p = profiles[i];
                if (p.font >= 0 && "%$default,medium-g4,width=100".equals(names.getString(p.font)) && p.hasFill
                        && p.fill == 0xff333333 && p.hasHalo && p.halo == 0xccf8f8f6 && p.hasHeight && p.height == 10.5f)
                    smallStreet = p;
            }
            if (smallStreet == null) throw new IOException("Small street-name profile missing");
            JSONArray rawSequences = root.getJSONArray("sequences"); sequences = new Profile[rawSequences.length()][24];
            for (int i = 0; i < sequences.length; i++) {
                JSONArray seq = rawSequences.getJSONArray(i);
                if (seq.length() != 24) throw new IOException("Invalid label zoom sequence");
                for (int z = 0; z < 24; z++) sequences[i][z] = profiles[index(seq.getInt(z), profiles.length)];
            }
            JSONArray ids = root.getJSONArray("style_sequences");
            if (ids.length() != styleCount) throw new IOException("Label and road style counts differ");
            baseSequence = new int[styleCount];
            for (int i = 0; i < styleCount; i++) baseSequence[i] = index(ids.getInt(i), sequences.length);
            JSONArray rawConditions = root.getJSONArray("conditions"); predicates = new int[rawConditions.length()][][];
            conditionSequence = new int[predicates.length];
            for (int i = 0; i < predicates.length; i++) {
                JSONObject c = rawConditions.getJSONObject(i); conditionSequence[i] = index(c.getInt("sequence"), sequences.length);
                JSONArray when = c.getJSONArray("when"); predicates[i] = new int[when.length()][];
                for (int j = 0; j < when.length(); j++) {
                    JSONArray pair = when.getJSONArray(j), vals = pair.getJSONArray(1);
                    int[] clause = new int[vals.length() + 1]; clause[0] = pair.getInt(0);
                    for (int k = 0; k < vals.length(); k++) clause[k + 1] = vals.getInt(k);
                    predicates[i][j] = clause;
                }
            }
            JSONArray parents = root.getJSONArray("style_parents"), own = root.getJSONArray("style_conditions");
            if (parents.length() != styleCount || own.length() != styleCount) throw new IOException("Invalid label inheritance");
            inheritedConditions = new int[styleCount][];
            // One reusable recursion guard; allocating one per style caused quadratic scratch churn.
            boolean[] active = new boolean[styleCount];
            for (int i = 0; i < styleCount; i++) flatten(i, parents, own, active);
            Map<Integer, Integer> attrs = new HashMap<>();
            for (int[] client : new int[][] {{65537,0},{65605,2},{65617,0},{65536,0}}) attrs.put(client[0], client[1]);
            attrs.put(5, 3); attrs.put(65573, 0); attrs.put(65671, 0);
            int[] cities = {4112,4125,4138,4151,4164,4177,4190,4203,4216,4229,4242,4255};
            for (int rank = 0; rank <= 100; rank++) {
                attrs.put(85, rank); attrs.put(6, 2); places[0][rank] = resolve(5199, attrs, true);
                attrs.put(6, 187); places[1][rank] = resolve(5302, attrs, true);
                attrs.put(6, 3); places[2][rank] = resolve(cities[Math.max(2, Math.min(13, rank)) - 2], attrs, true);
            }
        } catch (JSONException | NumberFormatException bad) { throw new IOException("Invalid label appearance data", bad); }
    }
    private static int index(int value, int length) throws IOException {
        if (value < 0 || value >= length) throw new IOException("Label appearance index out of bounds");
        return value;
    }
    private static Integer color(JSONArray row, int field) throws JSONException, IOException {
        if (row.isNull(field)) return null;
        String text = row.getString(field);
        if (!text.matches("#[0-9a-fA-F]{8}")) throw new IOException("Invalid label RGBA");
        long rgba = Long.parseLong(text.substring(1), 16);
        return (int) ((rgba >>> 8) | ((rgba & 255) << 24));
    }
    private int[] flatten(int style, JSONArray parents, JSONArray own, boolean[] active) throws JSONException, IOException {
        if (inheritedConditions[style] != null) return inheritedConditions[style];
        if (active[style]) throw new IOException("Cyclic label appearance inheritance");
        active[style] = true; LinkedHashSet<Integer> result = new LinkedHashSet<>();
        JSONArray row = parents.getJSONArray(style);
        for (int j = 0; j < row.length(); j++) for (int c : flatten(index(row.getInt(j), baseSequence.length), parents, own, active)) {
            result.remove(c); result.add(c);
        }
        row = own.getJSONArray(style);
        for (int j = 0; j < row.length(); j++) result.add(index(row.getInt(j), predicates.length));
        active[style] = false; int[] refs = new int[result.size()]; int i = 0;
        for (int c : result) refs[i++] = c;
        return inheritedConditions[style] = refs;
    }
    /** Purpose: resolve only appearance while the existing tile worker owns feature attributes.
     * Invocation: RoadGroup construction/cache reopen and place presets during initial load.
     * Contract: returned rows are immutable, shared per group; there is no per-label array or GL matching.
     * Verification: source fixture values and cache read/write checks; phone UI remains separate. */
    Profile[] resolve(int style, Map<Integer, Integer> attrs, boolean place) {
        Profile fallback = place ? placeDefault : roadDefault;
        Profile[] result = new Profile[24];
        if (style < 0 || style >= baseSequence.length) { Arrays.fill(result, fallback); return result; }
        for (int z = 0; z < 24; z++) result[z] = sequences[baseSequence[style]][z].over(fallback);
        for (int c : inheritedConditions[style]) {
            boolean match = true;
            for (int[] clause : predicates[c]) {
                Integer value = attrs.get(clause[0]); boolean found = false;
                if (value != null) for (int j = 1; j < clause.length; j++) if (clause[j] == value) { found = true; break; }
                if (!found) { match = false; break; }
            }
            if (match) for (int z = 0; z < 24; z++) result[z] = sequences[conditionSequence[c]][z].over(result[z]);
        }
        // User 2026-12-03 ("too grey" vs the small names): some street styles switch to light #bdceea text with a
        // near-black halo at sizes 19-30 when zoomed in. Street names keep the small dark look instead.
        if (!place) for (int z = 0; z < 24; z++) if (lightOnDark(result[z])) result[z] = smallStreet;
        return result;
    }
    // Purpose: expose recovered point profiles without the old renderer's geometry ownership.
    // Invocation: CoreText on native tile workers. Contract: source type/rank, immutable rows, no UI/GPU work.
    // Verification: existing source-profile fixture and Core Actions label rendering captures.
    Profile point(int type, int rank, float zoom) {
        if (type == 190) return smallStreet;
        return sample(places[type == 2 ? 0 : type == 187 ? 1 : 2][Math.max(0, Math.min(100, rank))], zoom);
    }
    private static boolean lightOnDark(Profile p) {
        return p.hasFill && p.hasHalo && luminance(p.fill) > luminance(p.halo);
    }
    private static int luminance(int argb) {
        return 299 * ((argb >> 16) & 255) + 587 * ((argb >> 8) & 255) + 114 * (argb & 255);
    }
    private static Profile sample(Profile[] rows, float zoom) { return rows[Math.max(0, Math.min(23, (int) zoom))]; }
    static String placeText(int type, String text) {
        return type == 2 || type == 187 ? text.toUpperCase(Locale.ROOT) : text;
    }
    /** Purpose: apply source color/weight/width to caller-owned Paint, preserving the existing canonical raster size.
     * Invocation: caller-owned measurement Paint and separate worker-private Paint before rasterization.
     * Contract: never shares mutable Paint across threads; source height scales the retained quad, not bitmap allocation.
     * Visual: recovered text/halo colors and source font proportions; system faces are an explicit visual substitution.
     * Verification: Android compile/real-fixture checks; on-device visual comparison remains separate. */
    static void apply(Paint fill, Paint halo, Profile look) {
        fill.setTypeface(look.face); fill.setTextScaleX(look.width); fill.setColor(look.fill);
        if (halo != null) { halo.setTypeface(look.face); halo.setTextScaleX(look.width); halo.setColor(look.halo); }
    }
}
