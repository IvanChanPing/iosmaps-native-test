package com.iosmaps.renderer.demo;

import android.content.res.AssetManager;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

/** Purpose: load recovered iOS footprint colours and widths beside the existing map palette.
 * Invocation: NativeTileClient's tile workers (network decode and decoded-cache restore); GL only samples
 * immutable published arrays.
 * Contract: source style 4023 is the standard light map already selected by IosRoadStyles.CLIENT.
 * Malformed input fails through the tile worker's IOException path; it never replaces the map engine.
 * Visual: iOS regular-map building fill (PID163), outline (PID93) and zoom-dependent line width (PID97).
 * Provenance: ported from Codex branch codex/building-address-appearance-20261203 (9aa266b) without its
 * building-number styling (fonts/label owners not on main). Real-device pixels pending.
 */
final class IosBuildingAppearance {
    private static volatile IosBuildingAppearance instance;
    private final int[] fill = new int[24], outline = new int[24];
    private final float[] width = new float[24];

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
                JSONObject selected = null;
                for (int i = 0; i < records.length(); i++) {
                    JSONObject record = records.getJSONObject(i);
                    if (record.getInt("id") == 4023) {
                        if (selected != null) throw new IOException("Duplicate building style");
                        selected = record;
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
                instance = value;
            } catch (JSONException bad) { throw new IOException("Invalid building style asset", bad); }
        }
    }

    private static int colour(String text) throws IOException {
        if (!text.matches("#[0-9a-fA-F]{8}")) throw new IOException("Invalid building colour");
        long rgba = Long.parseLong(text.substring(1), 16);
        return (int) ((rgba >>> 8) | ((rgba & 255) << 24));
    }
    int fill(float zoom) { return IosRoadStyles.sampleAppleColor(fill, 0, zoom); }
    int outline(float zoom) { return IosRoadStyles.sampleAppleColor(outline, 0, zoom); }
    float width(float zoom) {
        float z = Math.max(0, Math.min(23, zoom));
        int low = Math.min(22, (int) z);
        return width[low] + (width[low + 1] - width[low]) * (z - low);
    }
}
