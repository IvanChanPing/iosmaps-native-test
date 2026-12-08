package com.iosmaps.renderer.demo;

/** Purpose: backend-independent immutable scene and tile-placement publication.
 * Invocation: NativeMapView captures camera/coverage; labels, navigation, satellite
 * and either GPU backend consume that same snapshot without owning the host.
 * Contract: constructors and required-cohort demand capture are unchanged; arrays
 * are never mutated after publication. Held scenes copy the live camera and demand.
 * No GL objects or integer native handles are stored here.
 * Visual: preserves placements, clipping, palette and world-wrap camera coordinates.
 * Verification: all type callers are parsed and compared together against unchanged HEAD.
 */
final class MapScene {
    private MapScene() {}
    /** Purpose: retain one drawable placement and its immutable coverage-demand provenance.
     * Invocation: existing UI placement construction; GL also makes clipped draw-only copies.
     * Contract: UI captures the thread-local snapshot once; GL copies need no mutable store access.
     * Visual: geometry/clipping is unchanged. Verification: caller review and host Java parsing. */
    static final class Tile {
        final NativeMapGeometry geometry;
        final TileStore.SceneDemand demand;
        final double x, y, span;
        final float left, top, right, bottom;
        Tile(NativeMapGeometry g, double x, double y, double span, float l, float t, float r, float b) {
            geometry = g; this.x = x; this.y = y; this.span = span;
            demand = TileStore.currentSceneDemand();
            left = l; top = t; right = r; bottom = b;
        }
    }
    /** Purpose: preserve required visible members, including missing exact data, independently of fallbacks.
     * Invocation: existing UI Scene constructor; held scenes copy this immutable demand on GL.
     * Contract: required is readiness-only, never drawn; null geometry means data is still absent.
     * UI row-major keys determine membership; nearest world copies are used only for hold diagnostics.
     * Visual: all required tiles promote together. Verification: host parse/source checks, UI untested. */
    static final class Scene {
        final Tile[] tiles;
        final TileStore.SceneDemand demand;
        final Tile[] required;
        final double x, y, unit;
        final float density;
        final float pitch;        // camera pitch, radians (0 = flat top-down), applied by begin() (Claude 2026-12-01)
        final int mode;           // NativeMapView.MODE_MAP / MODE_3D / MODE_FLYOVER (Claude 5zer 2026-12-02)
        final float bearing;      // camera bearing, radians (two-finger twist; Claude 5zer 2026-12-02)
        // Purpose: keep the palette choice coherent with the camera/coverage in this GL snapshot.
        // Invocation: NativeMapView.publishFrame after a palette tap or ordinary camera change.
        // Contract: immutable UI-to-GL value; no preference or View access on the GL thread.
        // Visual: selected polygon, water, road and surface colors; geometry is retained.
        // Verification: source/Java parsing; device pixels remain UNVERIFIED.
        final boolean appleColors;
        final SatelliteTiles.Placement[] satelliteTiles;
        Scene(Tile[] tiles, double x, double y, double unit, float density, float pitch, int mode, float bearing,
                boolean appleColors, SatelliteTiles.Placement[] satelliteTiles) {
            this.tiles = tiles; this.x = x; this.y = y; this.unit = unit; this.density = density;
            this.pitch = pitch; this.mode = mode; this.bearing = bearing; this.appleColors = appleColors;
            this.satelliteTiles = satelliteTiles;
            demand = tiles.length == 0 ? TileStore.currentSceneDemand() : tiles[0].demand;
            required = new Tile[demand == null ? 0 : demand.requested.length];
            for (int i = 0; i < required.length; i++) {
                TileKey key = demand.requested[i];
                double span = Math.scalb(1.0, 12 - key.z);
                double px = key.x * span;
                px += Math.rint((x - px - span / 2) / 4096.0) * 4096.0;
                required[i] = new Tile(demand.exact[i], px, key.y * span, span, 0, 0, 1, 1);
            }
        }
        Scene(Scene camera, Tile[] tiles) {
            this.tiles = tiles; demand = camera.demand; required = camera.required;
            x = camera.x; y = camera.y; unit = camera.unit; density = camera.density;
            pitch = camera.pitch; mode = camera.mode; bearing = camera.bearing;
            appleColors = camera.appleColors; satelliteTiles = camera.satelliteTiles;
        }
    }
}
