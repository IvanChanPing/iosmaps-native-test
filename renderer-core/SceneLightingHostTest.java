package com.iosmaps.renderer.demo;

import java.nio.file.Files;
import java.nio.file.Path;

/** Purpose/Invocation: validate production sampling against the actual scene asset.
 * Contract: one real generated ISL1 argument; known native intervals are the oracle.
 * Verification: host JVM only; no synthetic scene data or Android runtime claim. */
public final class SceneLightingHostTest {
    public static void main(String[] args) throws Exception {
        IosSceneLighting scene = new IosSceneLighting(Files.readAllBytes(Path.of(args[0])));
        for (int z = 0; z < 24; z++) {
            float[] expected = {z < 14 ? 0 : (z < 16 ? 26 : z < 18 ? 77 : 102) / 255f,
                    z >= 14 && z < 16 ? 26 / 255f : 0, z >= 16 ? 51 / 255f : 0};
            for (int k = 0; k < 3; k++) check(scene.sample(80 + k, z), expected[k]);
            System.out.printf("z%d shadow=%.9f radius=%.9f intensity=%.9f%n", z,
                    scene.sample(80, z), scene.sample(81, z), scene.sample(82, z));
        }
        check(scene.sample(81, 15.5f), 13 / 255f);
        check(scene.sample(82, 15.5f), 25.5f / 255f);
        check(scene.sample(80, 24), scene.sample(80, 23));
        System.out.println("PASS 24 integer rows, fractional transition, upper cap");
    }
    private static void check(float actual, float expected) {
        if (Math.abs(actual - expected) > 1e-7f) throw new AssertionError(actual + " != " + expected);
    }
}
