package com.iosmaps.renderer.demo;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/** Purpose: immutable scene/day-driven shadow, AO, SSAO and sky values for 3D.
 * Invocation: existing style worker publishes ISL2; GL samples without parsing or IO.
 * Contract: generator resolves native integer applyStyle first; adjacent samples are
 * interpolated with the upper integer capped at 23. Explicit zero is never absence.
 * Verification: real scene-1152 fixture and SceneLightingHostTest; phone UI separate. */
final class IosSceneLighting {
    private static volatile IosSceneLighting instance;
    private final float[] values = new float[72];
    private final float[] day = new float[288];
    final boolean hasDay;

    static IosSceneLighting loaded() { return instance; }
    static void publish(byte[] bytes) throws IOException { instance = new IosSceneLighting(bytes); }

    IosSceneLighting(byte[] bytes) throws IOException {
        if (bytes.length != 324 && bytes.length != 1508) throw new IOException("Invalid lighting asset length");
        ByteBuffer in = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN);
        int magic = in.getInt();
        hasDay = magic == 0x324c5349 && bytes.length == 1508;
        if (!hasDay && (magic != 0x314c5349 || bytes.length != 324)) throw new IOException("Invalid lighting asset header");
        in.position(36); // source digest retained in asset for provenance, not a value sentinel
        for (int i = 0; i < values.length; i++) {
            float value = in.getFloat();
            if (!Float.isFinite(value) || value < 0 || value > 1)
                throw new IOException("Invalid normalized scene value");
            values[i] = value;
        }
        if (hasDay) {
            in.position(356);
            for (int i = 0; i < day.length; i++) {
                float value = in.getFloat();
                if (!Float.isFinite(value) || value < 0 || (i % 12 != 0 && value > 1))
                    throw new IOException("Invalid daytime lighting value");
                day[i] = value;
            }
        }
    }

    /** Purpose: sample the generated ordinary-day SSAO/sky values, never a table
     * in source. Invocation: 3D GL uniforms. Contract: columns intensity, top-down,
     * radius, tint RGB, sky top RGB, sky bottom RGB; integer interpolation/cap23.
     * Verification: native STYL host test; an ISL1 caller cannot request day values. */
    float day(int column, float zoom) {
        if (!hasDay || column < 0 || column >= 12 || !Float.isFinite(zoom))
            throw new IllegalArgumentException("Invalid daytime sample");
        float z = Math.max(0, Math.min(23, zoom));
        int lo = (int) z, hi = Math.min(23, lo + 1);
        return day[lo*12+column] + (day[hi*12+column]-day[lo*12+column])*(z-lo);
    }

    /** Purpose: use the actual planar camera for ground AO. Invocation: 3D only.
     * Contract: pixels per normalized Mercator world and the paired native K0
     * yield Mercator-equivalent metres; range is forward distance, not altitude.
     * Q uses horizontal span plus the full viewport reference width, never AO size.
     * Verification: camera host equations and live override caller checks. */
    static double cameraRange(double height, double verticalFov, double pixelsPerWorld) {
        return height / (2 * Math.tan(verticalFov/2) * pixelsPerWorld * 2.495320214087495e-8);
    }
    /** Purpose: pair SSAO reciprocal frustum Z with the native latitude conversion.
     * Invocation: planar producer uniforms. Contract: pixel-space projection becomes
     * physical metres here; Q/C keep their separate fixed-K0 source-camera convention.
     * Verification: sol.md native ellipsoid expression and host finite/range checks. */
    static double metresPerPixel(double latitude, double pixelsPerWorld) {
        double p=Math.max(-1.4835298641951802,Math.min(1.4835298641951802,latitude));
        double metres=111132.92-559.82*Math.cos(2*p)+1.175*Math.cos(4*p)-.0023*Math.cos(6*p);
        double k=Math.abs(Math.log(Math.tan(p/2+.789761486527434))-Math.log(Math.tan(p/2+.7810348402674625)))
                *.15915494309189535/metres;
        return 1/(pixelsPerWorld*k);
    }
    static double cameraQ(double range, double verticalFov, double width, double height,
                          double renderScale, double referenceWidth) {
        double span = 2*range*2.495320214087495e-8*(width/height)*Math.tan(verticalFov/2);
        float display = (float) Math.max(1, Math.min(25, -Math.log(span)/Math.log(2)));
        float adjustment = width > 0 && height > 0 ? (float) (Math.log(width*renderScale/referenceWidth)/Math.log(2)) : 0;
        return Math.max(1, display + adjustment);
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
