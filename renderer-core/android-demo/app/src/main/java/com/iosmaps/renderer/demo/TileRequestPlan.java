package com.iosmaps.renderer.demo;

import java.util.ArrayList;
import java.util.Comparator;
import java.util.LinkedHashSet;
import java.util.List;

/** Purpose: warm adjacent tiles before they enter the viewport without cache churn.
 * Invocation: NativeMapView.updateVisible after visible centre-first prioritization.
 * Contract: visible keys retain exact priority and are never dropped; only spare
 * cache slots request the closest one-tile border. Wrapped duplicates and polar
 * rows are excluded. This scheduling policy adds no drawable coverage or features.
 * Verification: host test uses the captured Manhattan viewport/real adjacent keys;
 * full arrival-time improvement still requires an authorized APK/Redroid test.
 */
final class TileRequestPlan {
    private static final class Candidate {
        final TileKey key;
        final double distance;
        Candidate(TileKey key, double distance) { this.key = key; this.distance = distance; }
    }
    static List<TileKey> withBorder(List<TileKey> visible, int level,
            int left, int right, int top, int bottom, double centerX, double centerY,
            double span, int capacity) {
        LinkedHashSet<TileKey> keys = new LinkedHashSet<>(visible);
        if (keys.size() >= capacity) return new ArrayList<>(keys);
        int extent = 1 << level;
        List<Candidate> border = new ArrayList<>();
        for (int y = Math.max(0, top - 1); y <= Math.min(extent - 1, bottom + 1); y++) {
            for (int x = left - 1; x <= right + 1; x++) {
                if (x >= left && x <= right && y >= top && y <= bottom) continue;
                TileKey key = new TileKey(level, Math.floorMod(x, extent), y);
                if (keys.contains(key)) continue;
                double dx = (x + 0.5) * span - centerX, dy = (y + 0.5) * span - centerY;
                border.add(new Candidate(key, dx * dx + dy * dy));
            }
        }
        border.sort(Comparator.comparingDouble(value -> value.distance));
        for (Candidate candidate : border) {
            if (keys.size() >= capacity) break;
            keys.add(candidate.key);
        }
        return new ArrayList<>(keys);
    }
}
