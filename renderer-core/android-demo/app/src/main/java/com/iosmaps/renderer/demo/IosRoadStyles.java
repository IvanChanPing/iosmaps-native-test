package com.iosmaps.renderer.demo;

import android.content.res.AssetManager;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Map;

/**
 * IosRoadStyles — Apple's road styling from the native iOS stylesheet (Claude 2026-11-30, plan B2/B4).
 *
 * What it is: the style lookup for road widths and switchable native colors of roads, surfaces and polygons.
 * Data: assets/ios_road_styles.bin (IRS2), ios_palette_conditions.igz (IPC4, gzip), and ios_label_visibility.bin
 * (ILV1), derived from native-default-58552.styl; renderer-core/generate_palette_conditions.py emits the latter two using
 * the existing compile_styles.py port. Nothing is hand-picked: the matching graph is
 * STYL chapter 30, the scores chapter 21, and the per-zoom values are chapter 20 sets resolved with a port of
 * gss::CartoStyle::applyStyle (inherit first, own set, then zoom entries in order, later overwrites).
 * Matching = gss::StyleMatchingTreeNode::matchAttributes (value child vs fallback child, higher score wins,
 * tie -> value child) + MatchingGraphEndChain::matches (every listed attribute present with a listed value).
 * Widths = md::getRoadWidths 0x1b65216c8: inner = PID94; casing = inner + 2*PID97 (if > 0); outer =
 * max(inner,casing) + 2*PID404 (if > 0); PID105 true -> inner 1, casing 0. Colours: fill PID92, casing PID93
 * (AccessibilityHelper adds 489/490 only with the contrast setting on, not ported). Values at a fractional
 * zoom blend linearly between floor(z) and floor(z)+1 (styleSampledValueForKeyAtZ), z clamped to 0..23.
 * Client attributes for the standard light map: 65537=0 (light), 65605=2 (standard), 65617=0, 65536=0 —
 * meanings read from Apple's debug style names, not yet from code (see the plan doc LOG).
 * Threading: load() is called once on the tile worker; after that all reads are immutable and thread-safe.
 * Verification: python reference resolves all 320 roads of real tile s20 z15/9647/12320; this Java port is
 * compile-only until the APK is built.
 */
final class IosRoadStyles {
    static final int[][] CLIENT = {{65537, 0}, {65605, 2}, {65617, 0}, {65536, 0}};
    private static volatile IosRoadStyles instance;
    // Purpose: keep native linear-channel color sampling free of power functions on the GL thread.
    // Invocation: one class initialization, then every Apple-mode fractional zoom color sample.
    // Contract: 8-bit source channels quantize to 16-bit linear like rgba8Decoder; nearest byte is display output.
    // Visual: smooth Apple zoom colors without per-frame transfer-function cost.
    // Verification: native decoder/sample evidence; device transfer and frame timing remain UNVERIFIED.
    private static final int[] SRGB_LINEAR16 = new int[256];
    private static final byte[] LINEAR16_SRGB8 = new byte[65536];
    static {
        for (int i = 0; i < 256; i++) {
            double value = i / 255.0;
            double linear = value < 0.040449936 ? value * 0.07739938
                    : Math.pow(value * 0.94786733 + 0.052132703, 2.4);
            SRGB_LINEAR16[i] = (int) (linear * 65535.0);
        }
        int color = 0;
        for (int value = 0; value < 65536; value++) {
            while (color < 255 && Math.abs(SRGB_LINEAR16[color + 1] - value)
                    < Math.abs(SRGB_LINEAR16[color] - value)) color++;
            LINEAR16_SRGB8[value] = (byte) color;
        }
    }

    // node arrays (index = node id)
    private final byte[] leaf;
    private final int[] a, b;            // leaf: style, chain | branch: attribute, undefined child (-1 none)
    private final int[] childStart, childCount;
    private final int[] childValue, childNode;
    private final int[][] chainAttr; private final int[][][] chainValues;
    private final int[] score;
    private final float[] w94, w97, w404; private final int[] c92, c93; private final byte[] b105, b104;
    private final int waterStyle;
    private final IosPalette palette;
    // Appearance is loaded with the sheet on its existing worker, before volatile publication.
    final IosLabelAppearance labelAppearance;
    // iOS dashes (2026-12-04): dashIndex[style] = entry or -1; dashLengths = entries x 24 zooms x 6 lengths.
    private final int[] dashIndex;
    private final float[] dashLengths;
    private final int[] labelVisible, labelText;
    private final float[] labelRank;

    /** The loaded sheet, or null before the tile worker has loaded it (UI thread never loads). */
    static IosRoadStyles loaded() { return instance; }

    static IosRoadStyles load(AssetManager assets) throws IOException {
        IosRoadStyles current = instance;
        if (current != null) return current;
        synchronized (IosRoadStyles.class) {
            if (instance == null) {
                byte[] roads = readAsset(assets, "ios_road_styles.bin", 16 << 20);
                byte[] conditions = readAsset(assets, "ios_palette_conditions.igz", 2 << 20);
                byte[] labels = readAsset(assets, "ios_label_visibility.bin", 1 << 20);
                byte[] appearance = readAsset(assets, "ios_label_appearance.json", 1 << 20);
                byte[] dashes = readAsset(assets, "ios_road_dashes.igz", 1 << 20);
                try {
                    byte[] digest = MessageDigest.getInstance("SHA-256").digest(roads);
                    instance = new IosRoadStyles(ByteBuffer.wrap(roads).order(ByteOrder.LITTLE_ENDIAN),
                            conditions, labels, digest, appearance, dashes);
                } catch (NoSuchAlgorithmException missing) {
                    throw new IOException("SHA-256 unavailable", missing);
                }
            }
            return instance;
        }
    }

    private static byte[] readAsset(AssetManager assets, String name, int maximum) throws IOException {
        // Purpose: decode the compressed IPC4 asset on the existing worker, retaining the size bound.
        // Invocation: load() only; raw IRS2/ILV1 paths keep their original byte stream.
        // Contract: close raw input even if gzip construction fails; malformed data reaches the existing error.
        // Verification: deterministic gzip roundtrip and Android build; UI pixels checked separately.
        try (InputStream raw = assets.open(name);
                InputStream in = name.endsWith(".igz") ? new java.util.zip.GZIPInputStream(raw) : raw) {
            // ".igz" not ".gz" (2026-12-04): the APK packager strips ".gz" from asset names, so open("x.gz") failed
            // on the phone with FileNotFoundException ("Tile unavailable"). Gzip bytes are unchanged.
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buf = new byte[65536];
            for (int n; (n = in.read(buf)) != -1;) {
                if (n > maximum - out.size()) throw new IOException("Style asset too large: " + name);
                out.write(buf, 0, n);
            }
            return out.toByteArray();
        }
    }

    private IosRoadStyles(ByteBuffer in, byte[] conditions, byte[] labels, byte[] roadDigest, byte[] appearance,
            byte[] dashes) throws IOException {
        // 'IRS2' little-endian (Claude 2026-11-30): IRS1 + per-zoom u8 PID104 draw order; colours now decoded as Apple's
        // gss::rgba8Decoder does (sheet bytes A,B,G,R -> ARGB), the IRS1 asset had red/blue swapped.
        if (in.getInt() != 0x32535249) throw new IOException("Not an IRS2 style asset");
        int nodes = in.getInt();
        leaf = new byte[nodes]; a = new int[nodes]; b = new int[nodes];
        childStart = new int[nodes]; childCount = new int[nodes];
        int[] values = new int[nodes * 4], targets = new int[nodes * 4]; int used = 0;
        for (int i = 0; i < nodes; i++) {
            leaf[i] = in.get();
            if (leaf[i] == 1) { a[i] = in.getShort() & 0xffff; b[i] = in.getShort() & 0xffff; continue; }
            a[i] = in.getInt(); b[i] = in.getInt(); int n = in.getShort() & 0xffff;
            if (used + n > values.length) {
                values = java.util.Arrays.copyOf(values, Math.max(values.length * 2, used + n));
                targets = java.util.Arrays.copyOf(targets, values.length);
            }
            childStart[i] = used; childCount[i] = n;
            for (int k = 0; k < n; k++) { values[used] = in.getShort() & 0xffff; targets[used] = in.getInt(); used++; }
        }
        childValue = values; childNode = targets;
        int chains = in.getInt();
        chainAttr = new int[chains][]; chainValues = new int[chains][][];
        for (int c = 0; c < chains; c++) {
            int n = in.get() & 0xff; chainAttr[c] = new int[n]; chainValues[c] = new int[n][];
            for (int k = 0; k < n; k++) {
                chainAttr[c][k] = in.getInt(); int m = in.get() & 0xff; chainValues[c][k] = new int[m];
                for (int v = 0; v < m; v++) chainValues[c][k][v] = in.getShort() & 0xffff;
            }
        }
        int styles = in.getInt();
        score = new int[styles];
        w94 = new float[styles * 24]; w97 = new float[styles * 24]; w404 = new float[styles * 24];
        c92 = new int[styles * 24]; c93 = new int[styles * 24]; b105 = new byte[styles * 24]; b104 = new byte[styles * 24];
        for (int s = 0; s < styles; s++) {
            score[s] = in.getInt();
            for (int z = 0; z < 24; z++) {
                int i = s * 24 + z;
                w94[i] = in.getFloat(); w97[i] = in.getFloat(); w404[i] = in.getFloat();
                c92[i] = in.getInt(); c93[i] = in.getInt(); b105[i] = in.get(); b104[i] = in.get();
            }
        }
        if (in.hasRemaining()) throw new IOException("Trailing road style data");
        labelAppearance = new IosLabelAppearance(appearance, styles);
        // IRD1 (renderer-core/generate_road_dashes.py): magic, uint32 n, n x (uint16 style, uint16 0, 24 x 6 float32).
        ByteBuffer dashIn = ByteBuffer.wrap(dashes).order(ByteOrder.LITTLE_ENDIAN);
        if (dashIn.getInt() != 0x31445249) throw new IOException("Not an IRD1 dash asset");
        int dashCount = dashIn.getInt();
        if (dashCount < 0 || dashCount > styles || dashIn.remaining() != dashCount * (4 + 24 * 6 * 4))
            throw new IOException("Bad dash asset size");
        dashIndex = new int[styles];
        java.util.Arrays.fill(dashIndex, -1);
        dashLengths = new float[dashCount * 24 * 6];
        for (int e = 0; e < dashCount; e++) {
            int style = dashIn.getShort() & 0xffff; dashIn.getShort();
            if (style >= styles || dashIndex[style] >= 0) throw new IOException("Bad dash style " + style);
            dashIndex[style] = e;
            for (int k = 0; k < 24 * 6; k++) {
                float v = dashIn.getFloat();
                if (!(v >= 0f) || v > 1000f) throw new IOException("Bad dash length");
                dashLengths[e * 24 * 6 + k] = v;
            }
        }
        palette = new IosPalette(conditions, styles, roadDigest);
        // Purpose: validate the label asset beside its palette before publishing the immutable sheet.
        // Invocation: one worker-side style load; malformed/mismatched assets reach the existing load error.
        // Contract: 24-bit native zoom predicates and finite PID120 rank, tied to the exact IRS2 digest.
        // Verification: generated-sheet host load and bounds comparison; Android runtime unverified.
        ByteBuffer labelData = ByteBuffer.wrap(labels).order(ByteOrder.LITTLE_ENDIAN);
        if (labels.length != 40 + styles * 12 || labelData.getInt() != 0x31564c49
                || labelData.getInt() != styles) throw new IOException("Invalid ILV1 label styles");
        byte[] expected = new byte[32]; labelData.get(expected);
        if (!MessageDigest.isEqual(expected, roadDigest)) throw new IOException("Label and IRS2 revisions differ");
        labelVisible = new int[styles]; labelText = new int[styles]; labelRank = new float[styles];
        for (int s = 0; s < styles; s++) {
            labelVisible[s] = labelData.getInt(); labelText[s] = labelData.getInt(); labelRank[s] = labelData.getFloat();
            if ((labelVisible[s] & ~0xffffff) != 0 || (labelText[s] & ~0xffffff) != 0
                    || !Float.isFinite(labelRank[s]) || labelRank[s] < 0 || labelRank[s] > 252)
                throw new IOException("Invalid base label eligibility");
        }
        Map<Integer, Integer> waterAttrs = new java.util.HashMap<>();
        waterAttrs.put(3, NativeMapGeometry.ATTR3_WATER);
        waterAttrs.put(5, 2);
        for (int[] client : CLIENT) waterAttrs.put(client[0], client[1]);
        waterStyle = match(waterAttrs);
        if (waterStyle < 0) throw new IOException("Apple water style missing from IRS2 asset");
    }

    /** Style index for a road's attributes (tile attributes plus CLIENT), or -1 when no Apple style applies. */
    int match(Map<Integer, Integer> attrs) {
        long r = match(0, attrs);
        return r < 0 ? -1 : (int) (r >>> 32);
    }

    // returns (style << 32 | score) or -1
    private long match(int node, Map<Integer, Integer> attrs) {
        int i = node;
        while (leaf[i] != 1) {
            Integer value = attrs.get(a[i]);
            int fallback = b[i];
            int exact = -1;
            if (value != null) {
                for (int k = childStart[i], e = k + childCount[i]; k < e; k++) {
                    if (childValue[k] == value) { exact = childNode[k]; break; }
                }
            }
            if (value == null) { if (fallback < 0) return -1; i = fallback; continue; }
            if (fallback < 0) { if (exact < 0) return -1; i = exact; continue; }
            if (exact < 0) { i = fallback; continue; }
            long d = match(exact, attrs), u = match(fallback, attrs);
            long ds = d < 0 ? 0 : (d & 0xffffffffL), us = u < 0 ? 0 : (u & 0xffffffffL);
            return us <= ds ? d : u;
        }
        int chain = b[i];
        if (chain < chainAttr.length) {
            for (int k = 0; k < chainAttr[chain].length; k++) {
                Integer value = attrs.get(chainAttr[chain][k]);
                if (value == null) return -1;
                boolean listed = false;
                for (int v : chainValues[chain][k]) if (v == value) { listed = true; break; }
                if (!listed) return -1;
            }
        }
        int style = a[i];
        return ((long) style << 32) | (score[style] & 0xffffffffL);
    }

    /** md::getRoadWidths: out[0] inner width, out[1] casing width (0 = none), in Apple points. False = not drawn. */
    boolean widths(int style, float zoom, float[] out) { return widths(style, null, zoom, out); }

    // Purpose: sample feature-specific native width curves behind the iOS appearance switch.
    // Invocation: NativeGpuRenderer's road pass; null preserves the exact prior width branch.
    // Contract: worker-owned immutable arrays; interpolate native points without allocations or IO.
    // Visual: matching road conditions change inner/casing widths; switching off restores base widths.
    // Verification: binary/source checks and Actions compile; real switch/pixels tested separately.
    boolean widths(int style, Variant variant, float zoom, float[] out) {
        boolean conditional = variant != null && variant.inner != null;
        float[] innerCurve = conditional ? variant.inner : w94;
        float[] halfCurve = conditional ? variant.half : w97;
        byte[] oneCurve = conditional ? variant.onePoint : b105;
        float z = Math.max(0f, Math.min(23f, zoom));
        int z0 = Math.min(22, (int) z), z1 = z0 + 1; float f = z - z0;
        int offset = conditional ? 0 : style * 24;
        int i0 = offset + z0, i1 = offset + z1;
        // Preserve the ON branch's one-point override before the ordinary width rejection.
        if (conditional && oneCurve[i0] == 1) { out[0] = 1f; out[1] = 0f; return true; }
        float inner = lerp(innerCurve[i0], innerCurve[i1], f);
        if (!(inner > 0f)) return false;
        float casingHalf = lerp(halfCurve[i0], halfCurve[i1], f);
        float casing = casingHalf > 0f ? inner + casingHalf * 2f : 0f;
        if (oneCurve[i0] == 1) { inner = 1f; casing = 0f; }
        out[0] = inner; out[1] = casing;
        return true;
    }

    int fill(int style, float zoom) { return sampleColor(c92, style, zoom); }
    // Purpose: retain the exact feature's conditional fill/casing/order through tile grouping and disk cache.
    // Invocation: NativeMapGeometry on the tile worker after matching the style and full feature attrs.
    // Contract: arrays are immutable after publication; null means no matching override; width arrays
    // are allocated only for matching IPC3 width conditions and are ignored by the OFF rendering branch.
    // Verification: real VMP4 attr-set comparison with decoded STYL; Android pixels pending.
    static final class Variant {
        final int[] fill, casing, outerColor;
        final byte[] order;
        final float[] inner, half, outer;
        final byte[] onePoint;
        Variant(int[] fill, int[] casing, int[] outerColor, byte[] order, float[] inner, float[] half, float[] outer, byte[] onePoint) {
            this.fill = fill; this.casing = casing; this.outerColor = outerColor; this.order = order;
            this.inner = inner; this.half = half; this.outer = outer; this.onePoint = onePoint;
        }
    }
    // Purpose: sample the native outer stroke independently of inner/casing visibility.
    // Invocation: NativeGpuRenderer's first road pass, only with iOS appearance ON.
    // Contract: max(inner,casing)+2*PID404; PID105 suppresses outer strokes.
    // No allocation or I/O on the frame thread; all arrays remain immutable.
    // Visual: native outer-only trails retain their color and zoom-dependent width.
    // Verification: getRoadWidths and actual style11373 zoom18/23; UI pending.
    float outerWidth(int style, Variant variant, float zoom) {
        boolean conditional = variant != null && variant.inner != null;
        int offset = conditional ? 0 : style * 24;
        float z = Math.max(0f, Math.min(23f, zoom));
        int lower = Math.min(22, (int) z), upper = lower + 1;
        float fraction = z - lower;
        byte[] one = conditional ? variant.onePoint : b105;
        if (one[offset + lower] == 1) return 0f;
        float[] inner = conditional ? variant.inner : w94;
        float[] half = conditional ? variant.half : w97;
        float[] outer = conditional ? variant.outer : w404;
        float padding = lerp(outer[offset + lower], outer[offset + upper], fraction);
        if (!(padding > 0f)) return 0f;
        float fill = Math.max(0f, lerp(inner[offset + lower], inner[offset + upper], fraction));
        float casingHalf = lerp(half[offset + lower], half[offset + upper], fraction);
        float casing = casingHalf > 0f ? fill + 2f * casingHalf : 0f;
        return Math.max(fill, casing) + 2f * padding;
    }
    int appleOuter(int style, Variant variant, float zoom) {
        return sampleAppleColor(variant == null ? palette.outerColors : variant.outerColor,
                variant == null ? style * 24 : 0, zoom);
    }
    int styleCount() { return score.length; }
    // Purpose: iOS dash pattern of one road style at this zoom, scaled to tile units (scale = units per length).
    // Contract: false (and out untouched) = solid; zoom is floored like Apple's per-zoom style rows. No allocation.
    boolean dash(int style, float zoom, float scale, float[] out) {
        if (style < 0 || style >= dashIndex.length || dashIndex[style] < 0) return false;
        int at = (dashIndex[style] * 24 + Math.max(0, Math.min(23, (int) zoom))) * 6;
        if (!(dashLengths[at] > 0f)) return false;
        for (int k = 0; k < 6; k++) out[k] = dashLengths[at + k] * scale;
        return true;
    }
    // Purpose: reuse the matched road style and conditional attributes for road-text visibility.
    // Invocation: NativeMapGeometry's tile-worker label construction, never the GL/UI threads.
    // Contract: immutable ILV1/IPC2 values tied to IRS2; missing styles produce an empty interval.
    // Native line rank uses component0 (65612, unless already set), non-alternate65594=0;
    // visibility/text ranges keep the base query. Both reuse the existing matcher/conditional owner.
    // Visual: each road class has its own minimum zoom; device behavior remains unverified.
    // Verification: native range predicate/default evidence and real-data host checks.
    float[] labelBounds(int style, Map<Integer, Integer> attrs) {
        if (style < 0) return new float[] {252, 252};
        Map<Integer, Integer> lineAttrs = new java.util.TreeMap<>(attrs);
        lineAttrs.putIfAbsent(65612, 0); lineAttrs.put(65594, 0);
        int lineStyle = match(lineAttrs);
        float rank = lineStyle < 0 ? 0f : palette.labelRank(lineStyle, lineAttrs, labelRank[lineStyle]);
        return palette.labelBounds(style, attrs, labelVisible[style], labelText[style], rank);
    }
    Variant variant(int style, Map<Integer, Integer> attrs) {
        if (!palette.hasConditions(style)) return null;
        int first = style * 24;
        int[] fill = java.util.Arrays.copyOfRange(c92, first, first + 24);
        int[] casing = java.util.Arrays.copyOfRange(c93, first, first + 24);
        byte[] order = java.util.Arrays.copyOfRange(b104, first, first + 24);
        int[] outerColor = java.util.Arrays.copyOfRange(palette.outerColors, first, first + 24);
        boolean matched = palette.apply(style, attrs, fill, casing, outerColor, order);
        float[] inner = null, half = null, outer = null;
        byte[] onePoint = null;
        if (palette.hasWidthOverrides(style, attrs)) {
            inner = java.util.Arrays.copyOfRange(w94, first, first + 24);
            half = java.util.Arrays.copyOfRange(w97, first, first + 24);
            outer = java.util.Arrays.copyOfRange(w404, first, first + 24);
            onePoint = java.util.Arrays.copyOfRange(b105, first, first + 24);
            palette.applyWidths(style, attrs, inner, half, outer, onePoint);
            matched = true;
        }
        return matched ? new Variant(fill, casing, outerColor, order, inner, half, outer, onePoint) : null;
    }
    int appleFill(int style, Variant variant, float zoom) {
        return sampleAppleColor(variant == null ? c92 : variant.fill, variant == null ? style * 24 : 0, zoom);
    }
    int appleCasing(int style, Variant variant, float zoom) {
        return sampleAppleColor(variant == null ? c93 : variant.casing, variant == null ? style * 24 : 0, zoom);
    }
    int appleOrder(int style, Variant variant, float zoom) {
        int z = Math.max(0, Math.min(23, (int) zoom));
        int value = (variant == null ? b104[style * 24 + z] : variant.order[z]) & 0xff;
        return value == 255 ? -1 : value;
    }
    // Purpose: select WaterPolygon PID92 through the same Apple matching graph as roads.
    // Invocation: NativeGpuRenderer when the Apple palette switch is on.
    // Contract: resolved once on the tile worker; the renderer only samples immutable zoom colors.
    // Visual: observed water is #8DD5F6 at z0–3, #88D9F6 at z4, #8DDCF7 at z5–23.
    // Verification: 40 real VMP4 tiles/one water attribute set and STYL host comparison; device UNVERIFIED.
    int waterFill(float zoom) { return appleFill(waterStyle, null, zoom); }
    /** PID104 draw order of a style at an integer zoom (PINE surfaces: Terrain 0, RoadBed 1, Divider 10, Sidewalk 11,
     *  CurbCutOut 12, Railway 13), or -1 when the style has none. */
    int order(int style, int zoom) {
        int v = b104[style * 24 + Math.max(0, Math.min(23, zoom))] & 0xff;
        return v == 255 ? -1 : v;
    }
    int casing(int style, float zoom) { return sampleColor(c93, style, zoom); }

    // Absent width (NaN in the asset) = Apple's default: defaultValueForKey<PropertyID,float> 0x1b664d654 has no
    // case for 94/97/404 and returns its generic _defaultValue at 0x1b7733ffc = 0.0f (bytes read from the dyld
    // cache 2026-11-30). So a road blends in from width 0 at the zoom where its style starts.
    private static float lerp(float x, float y, float f) {
        if (Float.isNaN(x)) x = 0f;
        if (Float.isNaN(y)) y = 0f;
        return x + (y - x) * f;
    }

    private static int sampleColor(int[] table, int style, float zoom) {
        float z = Math.max(0f, Math.min(23f, zoom));
        int z0 = Math.min(22, (int) z); float f = z - z0;
        int p = table[style * 24 + z0], q = table[style * 24 + z0 + 1];
        if (p == 0) return q;
        if (q == 0) return p;
        int out = 0;
        for (int shift = 0; shift < 32; shift += 8) {
            int x = (p >>> shift) & 0xff, y = (q >>> shift) & 0xff;
            out |= Math.round(x + (y - x) * f) << shift;
        }
        return out;
    }

    // Purpose: use the native 16-bit linear-channel color blend for fractional Apple zooms.
    // Invocation: GL samples an immutable base or conditional color array; current-color mode keeps sampleColor.
    // Contract: endpoints preserve the source ARGB byte exactly; only fractional RGB uses sRGB transfer.
    // Visual: avoids the old byte-space blend between Apple's per-zoom palette values.
    // Verification: native rgba8Decoder/styleSampledValueForKeyAtZ evidence; device transfer remains UNVERIFIED.
    static int sampleAppleColor(int[] colors, int offset, float zoom) {
        float z = Math.max(0f, Math.min(23f, zoom));
        int lower = Math.min(22, (int) z);
        float fraction = z - lower;
        int a = colors[offset + lower], b = colors[offset + lower + 1];
        if (fraction == 0f || a == b) return a;
        int alpha = Math.round(((a >>> 24) + ((b >>> 24) - (a >>> 24)) * fraction));
        int result = alpha << 24;
        for (int shift = 0; shift <= 16; shift += 8) {
            int x = linear16((a >>> shift) & 0xff), y = linear16((b >>> shift) & 0xff);
            int linear = (int) (x + (y - x) * fraction);
            result |= srgb8(linear) << shift;
        }
        return result;
    }
    private static int linear16(int color) {
        return SRGB_LINEAR16[color];
    }
    private static int srgb8(int color) {
        return LINEAR16_SRGB8[Math.max(0, Math.min(65535, color))] & 0xff;
    }
}
