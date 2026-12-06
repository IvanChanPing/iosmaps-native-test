package com.iosmaps.renderer.demo;

/** Purpose: exact ground-plane projection shared by UI hit testing and GL navigation.
 * Invocation: NativeMapView.latLngToScreen and NavGlLayer with an explicit Scene camera.
 * Contract: no Android, mutable camera or allocation; z=0, z12 Mercator units, radians,
 * top-left pixels, original single-wrap and horizon behavior. Density is already in unit
 * and in UI-published paint widths; it must not multiply projected coordinates again.
 * Verification: ProjTest compares against an extracted original NativeMapView method.
 */
final class NavProjection {
    static final double FOV_DEG = 30;
    private NavProjection() { }

    static double worldX(double lng) { return (lng + 180.0) / 360.0 * 4096.0; }
    static double worldY(double lat) {
        double s = Math.sin(Math.toRadians(Math.max(-85.0511, Math.min(85.0511, lat))));
        return (0.5 - Math.log((1 + s) / (1 - s)) / (4 * Math.PI)) * 4096.0;
    }

    static boolean project(double lat, double lng, double centerX, double centerY, double unit,
                           float pitch, float bearing, int w, int h, float[] out) {
        if (w <= 0 || h <= 0) return false;
        double dx = worldX(lng) - centerX;
        if (dx > 2048) dx -= 4096; else if (dx < -2048) dx += 4096;
        double mx = dx * unit, myUp = -(worldY(lat) - centerY) * unit;
        double cb = Math.cos(bearing), sb = Math.sin(bearing);
        double x = cb * mx - sb * myUp, yUp = sb * mx + cb * myUp;
        if (pitch == 0f) { out[0] = (float) (x + w / 2.0); out[1] = (float) (-yUp + h / 2.0); return true; }
        double tanH = Math.tan(Math.toRadians(FOV_DEG) / 2), d = (h / 2.0) / tanH;
        double c = Math.cos(pitch), s = Math.sin(pitch);
        double den = d + yUp * s;
        if (den <= 1e-6) return false;
        double ey = yUp * c / den;
        double t = c * d / (c - s * ey);
        double ex = x / t;
        out[0] = (float) ((ex * h / (tanH * w) + 1) * w / 2.0);
        out[1] = (float) ((1 - ey / tanH) * h / 2.0);
        return true;
    }
}
