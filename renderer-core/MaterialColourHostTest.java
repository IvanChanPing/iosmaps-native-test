package com.iosmaps.renderer.demo;

import java.nio.file.Files;
import java.nio.file.Path;

/** Purpose: exercise the production colour resolver against three actual DvMt assets.
 * Invocation: host JVM with TreeAssets and its existing library dependencies; arguments
 * are material010c, material1772 and crosswalk00fd files, version20323055, in that order.
 * Contract: real bytes only; validates parent inheritance and half-open zoom boundaries.
 * Verification: host-only material parsing, not HTTP delivery or Android UI. */
public final class MaterialColourHostTest {
    public static void main(String[] args) throws Exception {
        if (args.length != 3) throw new IllegalArgumentException("Three native material files required");
        System.loadLibrary("iosmaps_renderer");   // W3: the resolver is native (engine/dvmt.cpp via engine_jni.cpp)
        int[][] expected = {{0xfff7f7f5,0xfff7f7f1},{0xfffff8e8,0xfffff8e8},{0x7fffffff,0xffffffff}};
        for (int i = 0; i < args.length; i++) {
            byte[] data = Files.readAllBytes(Path.of(args[i]));
            for (int z = 16; z <= 17; z++) {
                int colour = TreeAssets.engineColours(data)[z];
                if (colour != expected[i][z-16]) throw new AssertionError("Native material colour mismatch");
                System.out.printf("%s z%d albedo=%08x%n",Path.of(args[i]).getFileName(),z,colour);
            }
            if (i == 2 && TreeAssets.engineColours(data)[15] != 0x35ffffff)
                throw new AssertionError("Crosswalk low-zoom opacity");
        }
    }
}
