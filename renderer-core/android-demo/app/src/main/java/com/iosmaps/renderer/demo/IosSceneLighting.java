package com.iosmaps.renderer.demo;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/** Purpose: immutable scene-driven shadow and ground-AO values for the 3D pass.
 * Invocation: existing style worker publishes ISL1; GL samples without parsing or IO.
 * Contract: generator resolves native integer applyStyle first; adjacent samples are
 * interpolated with the upper integer capped at 23. Explicit zero is never absence.
 * Verification: real scene-1152 fixture and SceneLightingHostTest; phone UI separate. */
final class IosSceneLighting {
    private static volatile IosSceneLighting instance;
    private final float[] values = new float[72];

    static IosSceneLighting loaded() { return instance; }
    static void publish(byte[] bytes) throws IOException { instance = new IosSceneLighting(bytes); }

    IosSceneLighting(byte[] bytes) throws IOException {
        if (bytes.length != 324) throw new IOException("Invalid ISL1 scene length");
        ByteBuffer in = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN);
        if (in.getInt() != 0x314c5349) throw new IOException("Invalid ISL1 scene header");
        in.position(36); // source digest retained in asset for provenance, not a value sentinel
        for (int i = 0; i < values.length; i++) {
            float value = in.getFloat();
            if (!Float.isFinite(value) || value < 0 || value > 1)
                throw new IOException("Invalid normalized scene value");
            values[i] = value;
        }
    }

    float sample(int key, float zoom) {
        if (key < 80 || key > 82 || !Float.isFinite(zoom))
            throw new IllegalArgumentException("Invalid scene sample");
        float z = Math.max(0, Math.min(23, zoom));
        int lower = (int) Math.floor(z), upper = Math.min(23, lower + 1);
        float a = values[lower * 3 + key - 80], b = values[upper * 3 + key - 80];
        return a + (b - a) * (z - lower);
    }
}
