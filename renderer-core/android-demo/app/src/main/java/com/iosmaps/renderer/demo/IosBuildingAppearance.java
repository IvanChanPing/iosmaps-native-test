package com.iosmaps.renderer.demo;

import android.content.res.AssetManager;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

/** Purpose: load recovered iOS footprint colours and widths beside the existing map palette.
 * Invocation: NativeTileClient's tile worker; GL only samples immutable published arrays.
 * Contract: source style 4023 is the standard light map already selected by IosRoadStyles.CLIENT.
 * The asset preserves dark and number styles for their existing appearance owners. Malformed
 * input fails through the tile worker's IOException path; it never replaces the map engine.
 * Visual: iOS regular-map building fill, outline and zoom-dependent line width.
 * Verification: exact STYL sample provenance; Actions compile and real-device pixels pending.
 */
final class IosBuildingAppearance {
    private static volatile IosBuildingAppearance instance;
    private final int[] fill = new int[24], outline = new int[24];
    private final float[] width = new float[24];
    private final IosLabelAppearance.Profile[] numbers = new IosLabelAppearance.Profile[24];

    static IosBuildingAppearance loaded() { return instance; }

    static void load(AssetManager assets) throws IOException {
        if (instance != null) return;
        synchronized (IosBuildingAppearance.class) {
            if (instance != null) return;
            try (InputStream in = assets.open("ios_building_appearance.json")) {
                ByteArrayOutputStream bytes = new ByteArrayOutputStream();
                byte[] buffer = new byte[16384];
                for (int n; (n = in.read(buffer)) != -1;) {
                    if (n > (1 << 20) - bytes.size()) throw new IOException("Building style asset exceeds budget");
                    bytes.write(buffer, 0, n);
                }
                JSONObject data = new JSONObject(bytes.toString("UTF-8"));
                JSONArray records = data.getJSONArray("records");
                JSONObject selected = null, numberStyle = null;
                for (int i = 0; i < records.length(); i++) {
                    JSONObject record = records.getJSONObject(i);
                    if (record.getInt("id") == 4023) {
                        if (selected != null) throw new IOException("Duplicate building style");
                        selected = record;
                    } else if (record.getInt("id") == 4928) {
                        if (numberStyle != null) throw new IOException("Duplicate number style");
                        numberStyle = record;
                    }
                }
                if (selected == null) throw new IOException("Standard building style missing");
                IosBuildingAppearance value = new IosBuildingAppearance();
                JSONArray zooms = selected.getJSONArray("zooms");
                if (zooms.length() != 24) throw new IOException("Incomplete building zoom table");
                for (int z = 0; z < 24; z++) {
                    JSONObject row = zooms.getJSONObject(z);
                    value.fill[z] = colour(row.getString("163"));
                    value.outline[z] = colour(row.getString("93"));
                    value.width[z] = (float) row.getDouble("97");
                    if (!Float.isFinite(value.width[z]) || value.width[z] < 0)
                        throw new IOException("Invalid building outline width");
                }
                if (numberStyle == null) throw new IOException("Building number style missing");
                // Purpose: apply actual SF UI glyphs and recovered number sizes/colours through the existing worker.
                // Contract: immutable profiles, loaded off GL; zero source halo size disables its raster colour.
                // Visual: condensed medium-G4 numbers at z15/16, semibold at closer zooms. Device pixels pending.
                android.graphics.Typeface medium = android.graphics.Typeface.createFromAsset(assets,
                        "fonts/ios-building-number-medium-g4.ttf");
                android.graphics.Typeface semibold = android.graphics.Typeface.createFromAsset(assets,
                        "fonts/ios-building-number-semibold.ttf");
                JSONArray numberZooms = numberStyle.getJSONArray("zooms");
                if (numberZooms.length() != 24) throw new IOException("Incomplete number zoom table");
                for (int z = 0; z < 24; z++) {
                    JSONObject row = numberZooms.getJSONObject(z);
                    String font = row.getString("114");
                    boolean useMedium = font.contains("medium");
                    if (!useMedium && !font.contains("semibold")) throw new IOException("Unsupported number font");
                    float height = (float) row.getDouble("9");
                    float haloSize = (float) row.getDouble("16");
                    if (!Float.isFinite(height) || height <= 0 || !Float.isFinite(haloSize) || haloSize < 0)
                        throw new IOException("Invalid number appearance");
                    int halo = haloSize == 0 ? 0 : colour(row.getString("116"));
                    value.numbers[z] = new IosLabelAppearance.Profile(65536 + (useMedium ? 0 : 1),
                            colour(row.getString("115")), halo, height, useMedium ? medium : semibold, 1f);
                    // Width 1 (2026-12-03): iOS turns "width=60" into SF's 'wdth' variation axis = 60
                    // (esl::FontKey::initialize stores it at +0x14; grl::FontManager::fontForKey sets 'wdth' from it,
                    // 'wght' from the weight, 'opsz' from the size). The two bundled fonts are now cut from iOS 24B156
                    // SFUI.ttf at wdth 60 / opsz 17 (Medium G4: wght 510 GRAD 464.02; Semibold: wght 590 GRAD 400),
                    // so no horizontal squeeze is applied (the old 0.6 scale squeezed a full-width cut).
                }
                instance = value;
            } catch (JSONException bad) { throw new IOException("Invalid building style asset", bad); }
        }
    }

    private static int colour(String text) throws IOException {
        if (!text.matches("#[0-9a-fA-F]{8}")) throw new IOException("Invalid building colour");
        long rgba = Long.parseLong(text.substring(1), 16);
        return (int) ((rgba >>> 8) | ((rgba & 255) << 24));
    }
    IosLabelAppearance.Profile number(float zoom) {
        return numbers[Math.max(0, Math.min(23, (int) zoom))];
    }
    int fill(float zoom) { return IosRoadStyles.sampleAppleColor(fill, 0, zoom); }
    int outline(float zoom) { return IosRoadStyles.sampleAppleColor(outline, 0, zoom); }
    float width(float zoom) {
        float z = Math.max(0, Math.min(23, zoom));
        int low = Math.min(22, (int) z);
        return width[low] + (width[low + 1] - width[low]) * (z - low);
    }
}
