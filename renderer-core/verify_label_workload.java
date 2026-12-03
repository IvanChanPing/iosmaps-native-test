package com.iosmaps.renderer.demo;

import java.awt.Font;
import java.awt.font.FontRenderContext;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.function.IntUnaryOperator;

/** Purpose: compare new layout helpers against exhaustive admission/stable sorting using saved tiles.
 * Invocation: host javac/java with existing pure-Java geometry/style owners and real assets/NXYP path.
 * Contract: no altered records; desktop font metrics exercise packing/index math, not Android typography.
 * Verification: checks every decoded label, all three style-group types and reports exact counts.
 */
final class VerifyLabelWorkload {
    public static void main(String[] args) throws Exception {
        Path assets = Path.of(args[0]);
        byte[] roads = Files.readAllBytes(assets.resolve("ios_road_styles.bin"));
        var ctor = IosRoadStyles.class.getDeclaredConstructor(ByteBuffer.class, byte[].class, byte[].class, byte[].class);
        ctor.setAccessible(true);
        IosRoadStyles styles = ctor.newInstance(ByteBuffer.wrap(roads).order(ByteOrder.LITTLE_ENDIAN),
                Files.readAllBytes(assets.resolve("ios_palette_conditions.bin")),
                Files.readAllBytes(assets.resolve("ios_label_visibility.bin")), MessageDigest.getInstance("SHA-256").digest(roads));
        NativeMapGeometry g;
        try (InputStream in = Files.newInputStream(Path.of(args[1]))) { g = NativeMapGeometry.read(in, styles); }
        if (g.labels.length != 227) throw new AssertionError("Expected authoritative saved-tile count 227, got " + g.labels.length);
        Font font = new Font("Dialog", Font.PLAIN, 13);
        FontRenderContext context = new FontRenderContext(null, true, true);
        int decisions = 0, accepted = 0, regions = 0, pages = 0, orderChecks = 0;
        LabelCollisionGrid grid = new LabelCollisionGrid();
        for (double scale : new double[]{1, 2, 4}) for (double angle : new double[]{0, Math.PI / 6, Math.PI / 2})
            for (int center = 0; center < 4; center++) {
                grid.reset(13, 1080, 1920);
                ArrayList<float[]> used = new ArrayList<>();
                var origin = g.labels[center];
                for (var label : g.labels) {
                    float x = (float) ((label.x - origin.x) * 1080 * scale + 540);
                    float y = (float) ((label.y - origin.y) * 1920 * scale + 960);
                    double direction = Math.atan2(label.dy, label.dx) + angle;
                    float w = (float) font.getStringBounds(label.text, context).getWidth();
                    float bw = (float) (Math.abs(Math.cos(direction)) * w + Math.abs(Math.sin(direction)) * 13);
                    float bh = (float) (Math.abs(Math.sin(direction)) * w + Math.abs(Math.cos(direction)) * 13);
                    float l = x - bw / 2 - 3, t = y - bh / 2 - 3, r = x + bw / 2 + 3, b = y + bh / 2 + 3;
                    boolean overlap = false;
                    for (float[] box : used) if (l < box[2] && box[0] < r && t < box[3] && box[1] < b) { overlap = true; break; }
                    if (grid.intersects(l, t, r, b) != overlap) throw new AssertionError("Collision parity " + label.text);
                    decisions++;
                    if (!overlap) { grid.insert(l, t, r, b); used.add(new float[]{l, t, r, b}); accepted++; }
                }
                float[] box = used.get(0);
                grid.reset(13, 1080, 1920); grid.insert(box[0], box[1], box[2], box[3]);
                if (grid.intersects(box[2], box[1], box[2] + box[2] - box[0], box[3]))
                    throw new AssertionError("Touching real-box edge rejected");
            }
        LabelAtlasLayout atlas = new LabelAtlasLayout(1024); pages++;
        ArrayList<int[]> packed = new ArrayList<>();
        for (var label : g.labels) {
            int w = (int) Math.ceil(font.getStringBounds(label.text, context).getWidth()) + 10, h = 30;
            int[] slot = atlas.allocate(w, h);
            if (slot == null) { atlas = new LabelAtlasLayout(1024); pages++; packed.clear(); slot = atlas.allocate(w, h); }
            if (slot == null || slot[0] < 1 || slot[1] < 1 || slot[0] + w >= 1024 || slot[1] + h >= 1024)
                throw new AssertionError("Region bounds " + label.text);
            for (int[] box : packed) if (slot[0] < box[2] && box[0] < slot[0] + w && slot[1] < box[3] && box[1] < slot[1] + h)
                throw new AssertionError("Atlas overlap");
            packed.add(new int[]{slot[0], slot[1], slot[0] + w, slot[1] + h}); regions++;
        }
        if (atlas.allocate(1024, 1) != null || atlas.allocate(0, 1) != null) throw new AssertionError("Invalid atlas request");
        for (float z = 10; z <= 22; z += 0.25f) {
            final float zoom = z;
            orderChecks += order(g.polygons.length, i -> styles.appleOrder(g.polygons[i].style, g.polygons[i].variant, zoom));
            orderChecks += order(g.roads.length, i -> styles.appleOrder(g.roads[i].style, g.roads[i].variant, zoom));
            orderChecks += order(g.surfaces.length, i -> styles.appleOrder(g.surfaces[i].style, g.surfaces[i].variant, zoom));
        }
        System.out.println("PASS realLabels=" + g.labels.length + " collisionDecisions=" + decisions + " accepted=" + accepted
                + " atlasRegions=" + regions + " pages=" + pages + " stableOrderEntries=" + orderChecks);
    }
    private static int order(int count, IntUnaryOperator key) {
        Integer[] original = new Integer[count];
        for (int i = 0; i < count; i++) original[i] = i;
        Arrays.sort(original, (a, b) -> Integer.compare(key.applyAsInt(a), key.applyAsInt(b)));
        int[] actual = TileDrawOrder.sorted(count, key);
        for (int i = 0; i < count; i++) if (actual[i] != original[i]) throw new AssertionError("Stable draw order");
        return count;
    }
}
