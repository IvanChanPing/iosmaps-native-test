package com.iosmaps.renderer.demo;

import java.io.DataInputStream;
import java.io.FileInputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/** Purpose: feed real captured contours through the exact app TilePath owner.
 * Invocation: host Java CLI CONTOURS_FILE STROKE_FLAG; writes packed GPU bytes.
 * Contract: input is big-endian shape count then per-shape vertex count and XY
 * float32; no Android framework, mocked APIs or generated shapes involved.
 * Verification: exported mesh rendered by verify_tile_gpu_render on real GLES.
 */
final class TilePathProbe {
    public static void main(String[] args) throws Exception {
        TilePath path = new TilePath();
        try (DataInputStream in = new DataInputStream(new FileInputStream(args[0]))) {
            int count = in.readInt();
            for (int shape = 0; shape < count; shape++) {
                int n = in.readInt();
                for (int i = 0; i < n; i++) {
                    float x = in.readFloat(), y = in.readFloat();
                    if (i == 0) path.moveTo(x, y); else path.lineTo(x, y);
                }
            }
            if (in.read() != -1) throw new IllegalStateException("Trailing captured contour data");
        }
        path.prepare("1".equals(args[1]));
        float[] vertices = path.vertices();
        ByteBuffer bytes = ByteBuffer.allocate(Math.multiplyExact(vertices.length, 4)).order(ByteOrder.LITTLE_ENDIAN);
        for (float value : vertices) bytes.putFloat(value);
        System.out.write(bytes.array());
    }
}
