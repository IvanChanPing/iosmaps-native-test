package com.iosmaps.renderer.demo;

import java.io.DataInputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Files;
import java.nio.file.Path;

/** Purpose: reuse production TilePath/EarClip for captured polygon and road contours.
 * Invocation: host Java with the contour directory written by export_vulkan_flat_inputs.py.
 * Contract: selects one largest visible-area polygon and one longest visible road without
 * changing any source vertex or shape topology. Both index representations use identical
 * triangles; widening indices is a representation test, never invented map geometry.
 * Verification: exported immutable bytes drive both real GLES and Vulkan host passes.
 */
public final class ExportVulkanFlatFixtures {
    private static void require(boolean value, String message) { if (!value) throw new AssertionError(message); }
    private static TilePath select(Path file, boolean stroke) throws Exception {
        TilePath best = null; double bestScore = -1; int selected = -1;
        try (DataInputStream input = new DataInputStream(Files.newInputStream(file))) {
            int count = input.readInt(); require(count > 0 && count <= 10000, "Shape count");
            for (int shape = 0; shape < count; shape++) {
                int n = input.readInt(); require(n > 0 && n <= 1000000, "Vertex count");
                float[] xy = new float[n * 2]; boolean visible = false;
                for (int i = 0; i < xy.length; i++) xy[i] = input.readFloat();
                for (int i = 0; i < n; i++) if (xy[2*i] > 0 && xy[2*i] < 1 && xy[2*i+1] > 0 && xy[2*i+1] < 1) visible = true;
                if (!visible || n < (stroke ? 2 : 3)) continue;
                double score = 0;
                for (int i = 0; i < n - 1; i++) score += stroke ?
                        Math.hypot(xy[2*i+2] - xy[2*i], xy[2*i+3] - xy[2*i+1]) :
                        (double) xy[2*i] * xy[2*i+3] - (double) xy[2*i+2] * xy[2*i+1];
                if (!stroke) score += (double)xy[2*n-2] * xy[1] - (double)xy[0] * xy[2*n-1];
                score = Math.abs(score);
                if (score <= bestScore) continue;
                TilePath path = new TilePath(); path.moveTo(xy[0], xy[1]);
                for (int i = 1; i < n; i++) path.lineTo(xy[2*i], xy[2*i+1]);
                if (!stroke) path.close();
                path.prepare(stroke);
                if ((!stroke && !path.isTriangles()) || path.vertexCount() == 0) continue;
                best = path; bestScore = score; selected = shape;
            }
            require(input.read() == -1, "Trailing contour data");
        }
        require(best != null, "No real visible prepared path");
        System.out.println("REAL_PATH_SELECTED stroke=" + stroke + " shape=" + selected + " vertices=" + best.vertexCount());
        return best;
    }
    public static void main(String[] args) throws Exception {
        Path directory = Path.of(args[0]);
        for (String name : new String[]{"fill", "stroke"}) {
            TilePath path = select(directory.resolve(name + ".contours"), name.equals("stroke"));
            Files.write(directory.resolve(name + ".vertices"), path.vertexBytes());
            byte[] indices = path.indexBytes();
            if (indices == null) indices = new byte[0];
            require(!path.wideIndices(), "Chosen real fixture must exercise the native 16-bit producer");
            Files.write(directory.resolve(name + ".indices16"), indices);
            ByteBuffer original = ByteBuffer.wrap(indices).order(ByteOrder.nativeOrder());
            ByteBuffer wide = ByteBuffer.allocate(indices.length * 2).order(ByteOrder.nativeOrder());
            while (original.hasRemaining()) wide.putInt(original.getShort() & 65535);
            Files.write(directory.resolve(name + ".indices32"), wide.array());
        }
        System.out.println("VULKAN_REAL_FIXTURE_PASS fill stroke index16 index32 topology_unchanged");
    }
}
