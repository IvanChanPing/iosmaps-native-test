package com.iosmaps.renderer.demo;

/**
 * Purpose: gate diagonal road names by available projected segment length, without changing their angle.
 * Invocation: MapRoadLabels candidate admission, using screen-pixel tangent and displayed word width.
 * Contract: pure allocation-free math. Axis-aligned street names retain their previous policy; diagonal
 * names too long for their local segment wait until zoom-in expands that segment. No road-name matching.
 * Live axisDegrees sets the horizontal/vertical exemption; fitRatio <= 0 disables the additional gate.
 * Visual: unsuitable overview diagonal labels are absent rather than averaged or partly flattened.
 * Verification: host axis, reverse-direction, length-boundary and zoom-scale checks; phone UI untested.
 */
final class RoadLabelReadability {
    private RoadLabelReadability() {}

    // Purpose: decide admission, leaving projection, collision and animation to their existing owners.
    // Invocation: once per candidate before any new fade clock starts.
    // Contract: invalid geometry is rejected; malformed live settings use documented defaults.
    // Verification: deterministic pure-Java geometry cases; no exact native parity claim.
    static boolean visible(double dx, double dy, double wordWidth, double axisDegrees, double fitRatio) {
        if (!Double.isFinite(dx) || !Double.isFinite(dy) || !Double.isFinite(wordWidth)
                || wordWidth <= 0 || Math.hypot(dx, dy) == 0) return false;
        if (!Double.isFinite(axisDegrees) || axisDegrees < 0 || axisDegrees > 45) axisDegrees = 10;
        if (!Double.isFinite(fitRatio)) fitRatio = 1;
        if (fitRatio <= 0) return true;
        double angle = Math.abs(Math.toDegrees(Math.atan2(dy, dx))) % 90;
        double distanceFromAxis = Math.min(angle, 90 - angle);
        return distanceFromAxis <= axisDegrees || Math.hypot(dx, dy) >= wordWidth * fitRatio;
    }
}
