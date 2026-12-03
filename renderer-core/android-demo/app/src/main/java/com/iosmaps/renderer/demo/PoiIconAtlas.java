package com.iosmaps.renderer.demo;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import java.io.DataInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.Collections;
import java.util.HashMap;
import java.util.Map;

/**
 * Purpose: load the retained native POI glyph atlas and type lookup before map drawing.
 * Invocation: MapRoadLabels constructor, with no asset reads in its GL frame pass.
 * Contract: POI1 bounds and duplicate IDs fail visibly; absent special types remain
 * absent, while types outside the native key-6 map use its explicit generic fallback.
 * Visual: legacy masks retain caller tint; native composed artwork retains its own RGBA.
 * Native artwork uses a 3x raster; intrinsic point dimensions survive type lookup.
 * Verification: exporter readback and Java source parser; phone pixels remain unverified.
 */
final class PoiIconAtlas {
    final Bitmap bitmap;
    final float rasterScale;
    final boolean nativeColors;
    private final Map<Integer, IosLabelAppearance.Profile> looks = new HashMap<>();
    // Visible shape diameter (points) per type, excluding the baked drop-shadow margin of the rect.
    private final Map<Integer, Float> visual = new HashMap<>();

    private final Map<Integer, int[]> rects;

    private PoiIconAtlas(Bitmap bitmap, Map<Integer, int[]> rects, boolean nativeColors) {
        this.bitmap = bitmap;
        this.nativeColors = nativeColors;
        this.rasterScale = nativeColors ? 2f : 1f; // iOS-light atlas is rasterised at 2x (shadowed style-11 badges)
        this.rects = Collections.unmodifiableMap(rects);
    }

    static PoiIconAtlas load(Context context) { return load(context, false); }

    // Purpose/invocation: preload either palette before GL drawing, preserving the saved toggle.
    // Contract: native RGBA uses neutral-white modulation; legacy masks retain their old tint.
    // Verification: both actual POI1 tables reconcile; Android loading remains untested.
    static PoiIconAtlas load(Context context, boolean nativeColors) {
        String stem = nativeColors ? "poi-icons-ios-light" : "poi-icons";
        try (InputStream pixels = context.getAssets().open(stem + ".png");
             DataInputStream table = new DataInputStream(context.getAssets().open(stem + ".bin"))) {
            BitmapFactory.Options options = new BitmapFactory.Options();
            options.inScaled = false; options.inMutable = true;
            Bitmap bitmap = BitmapFactory.decodeStream(pixels, null, options);
            if (bitmap == null) throw new IOException("Invalid POI icon atlas");
            try {
                if (table.readInt() != 0x504f4931 || table.readInt() != bitmap.getWidth()
                        || table.readInt() != bitmap.getHeight()) throw new IOException("POI icon atlas mismatch");
                int count = table.readInt();
                if (count < 1 || count > 1000) throw new IOException("Invalid POI icon count");
                Map<Integer, int[]> rects = new HashMap<>(count);
                for (int i = 0; i < count; i++) {
                    int type = table.readInt();
                    int x = table.readUnsignedShort(), y = table.readUnsignedShort();
                    int w = table.readUnsignedShort(), h = table.readUnsignedShort();
                    if ((w == 0) != (h == 0) || x + w > bitmap.getWidth()
                            || y + h > bitmap.getHeight() || (w == 0 && (x != 0 || y != 0))
                            || rects.containsKey(type)) throw new IOException("Invalid POI icon record");
                    rects.put(type, w == 0 ? null : new int[]{x, y, w, h});
                }
                if (table.read() != -1 || !rects.containsKey(-1) || rects.get(-1) == null)
                    throw new IOException("Missing POI icon fallback or trailing data");
                PoiIconAtlas result = new PoiIconAtlas(bitmap, rects, nativeColors);
                result.loadLooks(context);
                return result;
            } catch (IOException bad) {
                bitmap.recycle();
                throw bad;
            }
        } catch (IOException bad) {
            throw new IllegalStateException("POI icon assets unavailable", bad);
        }
    }

    // Fonts and immutable appearance are loaded once, never during a frame.
    private void loadLooks(Context context) throws IOException {
        android.graphics.Typeface face = nativeColors
                ? android.graphics.Typeface.createFromAsset(context.getAssets(), "poi-sfui-semibold.ttf") : null;
        Map<Integer, Integer> colors = new HashMap<>();
        if (nativeColors) try (InputStream input = context.getAssets().open("poi-ios-light-style.json")) {
            java.io.ByteArrayOutputStream bytes = new java.io.ByteArrayOutputStream();
            byte[] buffer = new byte[4096];
            for (int n; (n = input.read(buffer)) != -1;) {
                if (bytes.size() + n > (1 << 20)) throw new IOException("POI style asset too large");
                bytes.write(buffer, 0, n);
            }
            org.json.JSONObject root = new org.json.JSONObject(bytes.toString("UTF-8"));
            if (root.getInt("raster_scale") != 2) throw new IOException("POI raster scale mismatch");
            org.json.JSONArray records = root.getJSONArray("records");
            if (records.length() != rects.size()) throw new IOException("POI style count mismatch");
            for (int i = 0; i < records.length(); i++) {
                org.json.JSONObject record = records.getJSONObject(i);
                int type = record.getInt("type");
                if (!rects.containsKey(type)) throw new IOException("POI style identity mismatch");
                if (record.has("visual_points")) visual.put(type, (float) record.getDouble("visual_points"));
                if (record.isNull("text_color_rgba")) continue;
                org.json.JSONArray c = record.getJSONArray("text_color_rgba");
                colors.put(type, android.graphics.Color.argb(c.getInt(3), c.getInt(0), c.getInt(1), c.getInt(2)));
            }
        } catch (org.json.JSONException bad) { throw new IOException("Invalid POI appearance metadata", bad); }
        if (!nativeColors) {
            android.graphics.Canvas canvas = new android.graphics.Canvas(bitmap);
            android.graphics.Paint tint = new android.graphics.Paint();
            tint.setColor(0xff505963);
            tint.setXfermode(new android.graphics.PorterDuffXfermode(android.graphics.PorterDuff.Mode.SRC_IN));
            canvas.drawRect(0, 0, bitmap.getWidth(), bitmap.getHeight(), tint);
        }
        for (int type : rects.keySet()) looks.put(type, new IosLabelAppearance.Profile(
                (nativeColors ? 100000 : 200000) + type,
                nativeColors ? colors.getOrDefault(type, 0xff4c4c4c) : 0xff505963,
                nativeColors ? 0xccffffff : 0xfff9f5ed, nativeColors ? 10.5f : 10f, face, 1f));
    }

    IosLabelAppearance.Profile look(int type) { return looks.getOrDefault(type, looks.get(-1)); }

    Map<Integer, int[]> records() { return rects; }

    // Purpose: label offset/collision use the visible badge, not its transparent shadow margin.
    // Returns 0 when unknown (legacy atlas), so callers keep the full rect size.
    float visualSize(int type) { return visual.getOrDefault(rects.containsKey(type) ? type : -1, 0f); }

    int[] rect(int type) { return rects.containsKey(type) ? rects.get(type) : rects.get(-1); }

    // Purpose: expose native point dimensions without normalizing every glyph to one size.
    // Invocation: existing placement/collision owner after selecting this palette.
    float intrinsicWidth(int type) { int[] r = rect(type); return r == null ? 0f : r[2] / rasterScale; }
    float intrinsicHeight(int type) { int[] r = rect(type); return r == null ? 0f : r[3] / rasterScale; }
}
