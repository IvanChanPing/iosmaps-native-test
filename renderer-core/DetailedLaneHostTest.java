package com.iosmaps.renderer.demo;

import java.io.DataInputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Files;
import java.nio.file.Path;

/** Purpose: exercise the exact production lane adapter on unchanged captured XYZ.
 * Invocation: host JVM, args exported .lanes files from verify_detailed_render.
 * Contract: no Android runtime or substitute data; every packed anchor is checked
 * against the originating point's XYZ, including repeated XY at different heights.
 * Verification: count reconciliation and exact source Z through canonical TilePath.
 */
public final class DetailedLaneHostTest {
    public static void main(String[] args) throws Exception {
        var method = DetailedSurface.class.getDeclaredMethod("laneVertices", float[].class);
        method.setAccessible(true);
        int strips = 0, points = 0, vertices = 0;
        for (String file : args) try (var in = new DataInputStream(Files.newInputStream(Path.of(file)))) {
            int count = in.readInt();
            for (int s = 0; s < count; s++) {
                float[] xyz = new float[in.readInt()];
                for (int i = 0; i < xyz.length; i++) xyz[i] = in.readFloat();
                byte[] packed = (byte[]) method.invoke(null, (Object) xyz);
                ByteBuffer b = ByteBuffer.wrap(packed).order(ByteOrder.nativeOrder());
                int n = xyz.length / 3;
                if (packed.length != (12 * n - 6) * 24) throw new AssertionError("lane vertex count");
                for (int p = 0; p < n; p++) {
                    int[] owners = p+1 == n ? new int[]{p,p,p,p,p,p}
                            : new int[]{p,p,p,p,p,p,p,p,p+1,p+1,p,p+1};
                    for (int owner : owners) {
                        for (int k = 0; k < 3; k++) if (b.getFloat() != xyz[3*owner+k])
                            throw new AssertionError("source XYZ changed");
                        b.getFloat(); b.getFloat(); b.getFloat(); vertices++;
                    }
                }
                if (b.hasRemaining()) throw new AssertionError("unconsumed lane vertices");
                strips++; points += n;
            }
            if (in.read() != -1) throw new AssertionError("trailing lane data");
        }
        System.out.println("PASS laneStrips="+strips+" sourcePoints="+points+" packedVertices="+vertices);
    }
}
