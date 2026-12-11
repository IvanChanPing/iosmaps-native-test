package com.iosmaps.core;

import android.content.res.AssetManager;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Typeface;
import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.Map;

/** Purpose: reuse Android's maintained text shaper/rasterizer and the recovered Apple appearance table.
 * Invocation: labels.cpp on native build/raster workers only; no Activity or View is captured.
 * Contract: canonical32px words are measured once; neutral fill/halo masks remain reusable across zoom/colors.
 * Source UTF-8 is decoded by the platform, whole-word shaping precedes the legacy zero-width merged letter cuts.
 * Each raster is <=1022x128; native admission bounds outstanding images. Bitmaps are recycled in finally.
 * Visual: source road names bend with roads; source cities/states use the recovered font proportions and halos.
 * Verification: Actions JNI startup, content counters and tour screenshots; no local Android build.
 */
public final class CoreText {
    private static final float SIZE = 32f, PAD = 5f;
    private static CoreLabelAppearance appearance;
    private static final ArrayList<Typeface> fonts = new ArrayList<>();
    private CoreText() {}

    /** Purpose: publish immutable per-zoom looks to native workers, sharing registered platform faces.
     * Invocation: one call per attribute group per tile. Contract:5 ints/zoom: face token,width,height,fill,halo;
     * float values retain raw IEEE bits. The asset's source digest is checked by its existing decoder.
     * Verification: Actions native bridge validates exact120-int return and finite dimensions. */
    public static synchronized int[] profiles(AssetManager assets, int styles, int style, int[] pairs,
                                               int type, int rank, int point) throws Exception {
        if (appearance == null) {
            try (InputStream in = assets.open("ios_label_appearance.json")) {
                ByteArrayOutputStream out = new ByteArrayOutputStream();
                byte[] buffer = new byte[16384];
                for (int n; (n = in.read(buffer)) != -1;) {
                    if (out.size() + n > (1 << 20)) throw new IllegalArgumentException("label asset budget");
                    out.write(buffer, 0, n);
                }
                appearance = new CoreLabelAppearance(out.toByteArray(), styles);
            }
        }
        Map<Integer,Integer> attrs = new HashMap<>();
        for (int i = 0; i + 1 < pairs.length; i += 2) attrs.put(pairs[i], pairs[i + 1]);
        CoreLabelAppearance.Profile[] rows = point == 0 ? appearance.resolve(style, attrs, false) : null;
        int[] result = new int[24 * 5];
        for (int z = 0; z < 24; ++z) {
            CoreLabelAppearance.Profile p = point == 0 ? rows[z] : appearance.point(type, rank, z);
            int face = fonts.indexOf(p.face);
            if (face < 0) { face = fonts.size(); fonts.add(p.face); }
            result[z * 5] = face;
            result[z * 5 + 1] = Float.floatToRawIntBits(p.width);
            result[z * 5 + 2] = Float.floatToRawIntBits(p.height);
            result[z * 5 + 3] = p.fill; result[z * 5 + 4] = p.halo;
        }
        return result;
    }
    private static Paint paint(int font, float width) {
        Paint p = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
        synchronized (CoreText.class) { p.setTypeface(fonts.get(font)); }
        p.setTextSize(SIZE); p.setTextScaleX(width); p.setColor(Color.WHITE);
        p.setStrokeWidth(3f); p.setStrokeJoin(Paint.Join.ROUND);
        return p;
    }
    private static String text(byte[] bytes, int type) {
        return CoreLabelAppearance.placeText(type, new String(bytes, StandardCharsets.UTF_8));
    }
    /** Purpose: retain the existing complete-word metrics/cuts without rendering a bitmap on a frame thread.
     * Invocation: native tile worker. Contract: advance,left,top,width,height then cuts0..N; zero-width units merge,
     * as LabelStager::cuts; source fonts and full-word advance remain authoritative. Verification: Actions. */
    public static float[] measure(int font, float width, byte[] bytes, int type) {
        Paint p = paint(font, width); String s = text(bytes, type);
        float advance = p.measureText(s);
        Paint.FontMetrics fm = p.getFontMetrics();
        float[] widths = new float[s.length()]; p.getTextWidths(s, widths);
        int count = 1;
        for (int i = 1; i < widths.length; ++i) if (widths[i] > 0) ++count;
        float[] result = new float[6 + count];
        result[0] = advance; result[1] = -advance / 2 - PAD;
        result[2] = fm.top - PAD + SIZE * 0.34f;
        result[3] = (float)Math.ceil(advance + 2 * PAD);
        result[4] = (float)Math.ceil(fm.bottom - fm.top + 2 * PAD);
        float sum = 0;
        for (int i = 0, g = 0; i < widths.length; ++i) {
            if (i > 0 && widths[i] > 0) result[5 + ++g] = sum;
            sum += widths[i];
        }
        result[5 + count] = sum;
        if (sum > 0) for (int i = 1; i <= count; ++i) result[5 + i] *= advance / sum;
        return result;
    }
    /** Purpose: supply a neutral reusable Vulkan word image, independent of label color/display zoom.
     * Invocation: one bounded native raster worker. Contract: R=fill coverage,G=halo coverage,B=0,A=255;
     * bitmap dimensions match measure(), and oversized words fail explicitly without allocating.
     * Verification: Actions raster/atlas tests and visible label captures. */
    public static byte[] pixels(int font, float width, byte[] bytes, int type) {
        Paint p = paint(font, width); String s = text(bytes, type);
        float advance = p.measureText(s); Paint.FontMetrics fm = p.getFontMetrics();
        int w = (int)Math.ceil(advance + 2 * PAD), h = (int)Math.ceil(fm.bottom - fm.top + 2 * PAD);
        if (w < 1 || h < 1 || w > 1022 || h > 128) throw new IllegalArgumentException("label raster dimensions");
        Bitmap bitmap = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
        try {
            Canvas canvas = new Canvas(bitmap);
            canvas.drawText(s, PAD, PAD - fm.top, p);
            int[] fill = new int[w * h]; bitmap.getPixels(fill, 0, w, 0, 0, w, h);
            bitmap.eraseColor(Color.TRANSPARENT); p.setStyle(Paint.Style.STROKE);
            canvas.drawText(s, PAD, PAD - fm.top, p);
            int[] halo = new int[w * h]; bitmap.getPixels(halo, 0, w, 0, 0, w, h);
            byte[] result = new byte[w * h * 4];
            for (int i = 0; i < fill.length; ++i) {
                result[i * 4] = (byte)(fill[i] >>> 24); result[i * 4 + 1] = (byte)(halo[i] >>> 24);
                result[i * 4 + 3] = (byte)255;
            }
            return result;
        } finally { bitmap.recycle(); }
    }
}
