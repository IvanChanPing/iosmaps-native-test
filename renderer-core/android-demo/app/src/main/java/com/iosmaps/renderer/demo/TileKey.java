package com.iosmaps.renderer.demo;

/** Purpose: stable native XYZ tile identity for viewport requests and caching.
 * Invocation: NativeMapView creates canonical wrapped X / bounded Y keys.
 * Contract: immutable; dataset/version lifetime belongs to NativeTileClient/TileStore.
 * Verification: value equality used by the coalescing queue; Android runtime pending.
 */
public final class TileKey {
    public final int z, x, y;
    public TileKey(int z, int x, int y) { this.z = z; this.x = x; this.y = y; }
    @Override public boolean equals(Object other) {
        if (!(other instanceof TileKey)) return false;
        TileKey key = (TileKey) other;
        return z == key.z && x == key.x && y == key.y;
    }
    @Override public int hashCode() { return ((z * 31) + x) * 31 + y; }
}
