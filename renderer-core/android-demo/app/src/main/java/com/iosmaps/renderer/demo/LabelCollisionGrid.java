package com.iosmaps.renderer.demo;

import java.util.Arrays;

/** Purpose: index accepted screen-space boxes without changing strict overlap admission.
 * Invocation: reset once per label frame, query before insertion on the GL thread.
 * Contract: boxes may extend beyond the viewport; touching edges do not intersect.
 * Cell size derives from text height and viewport; clamping cells preserves original box bounds
 * for comparisons and bounds traversal to 64 cells per axis even for huge live text scales.
 * Verification: compare admission with the former exhaustive rectangle scan.
 */
final class LabelCollisionGrid {
    private int[] heads = new int[1], next = new int[128], boxes = new int[128], visited = new int[32];
    private float[] bounds = new float[128];
    private float cell;
    private int columns, rows, entries, count, query;
    void reset(float textHeight, int width, int height) {
        cell = Math.max(Math.max(width, height) / 64f, Math.max(1f, textHeight * 4f));
        columns = Math.max(1, (int) Math.ceil(width / cell)); rows = Math.max(1, (int) Math.ceil(height / cell));
        if (heads.length < columns * rows) heads = new int[columns * rows];
        Arrays.fill(heads, -1); Arrays.fill(visited, 0); entries = count = query = 0;
    }
    private int column(float x) { return Math.max(0, Math.min(columns - 1, (int) Math.floor(x / cell))); }
    private int row(float y) { return Math.max(0, Math.min(rows - 1, (int) Math.floor(y / cell))); }
    boolean intersects(float l, float t, float r, float b) {
        if (++query == 0) { Arrays.fill(visited, 0); query = 1; }
        for (int y = row(t); y <= row(b); y++)
            for (int x = column(l); x <= column(r); x++) {
                for (int e = heads[y * columns + x]; e != -1; e = next[e]) {
                    int box = boxes[e];
                    if (visited[box] == query) continue;
                    visited[box] = query; int at = box * 4;
                    if (l < bounds[at + 2] && bounds[at] < r && t < bounds[at + 3] && bounds[at + 1] < b) return true;
                }
            }
        return false;
    }
    void insert(float l, float t, float r, float b) {
        if (count == visited.length) {
            visited = Arrays.copyOf(visited, visited.length * 2); bounds = Arrays.copyOf(bounds, bounds.length * 2);
        }
        int at = count * 4; bounds[at] = l; bounds[at + 1] = t; bounds[at + 2] = r; bounds[at + 3] = b;
        for (int y = row(t); y <= row(b); y++)
            for (int x = column(l); x <= column(r); x++) {
                if (entries == next.length) { next = Arrays.copyOf(next, next.length * 2); boxes = Arrays.copyOf(boxes, boxes.length * 2); }
                int cell = y * columns + x;
                boxes[entries] = count; next[entries] = heads[cell]; heads[cell] = entries++;
            }
        count++;
    }
}
