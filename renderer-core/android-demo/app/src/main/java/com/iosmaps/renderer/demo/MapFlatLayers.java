package com.iosmaps.renderer.demo;

import com.iosmaps.renderer.demo.MapScene.Scene;
import com.iosmaps.renderer.demo.MapScene.Tile;

/** Purpose: one canonical ordered stream of existing flat map layers for both APIs.
 * Invocation: prepared resident tile, after the backend's detailed-ground decision.
 * Contract: caller prepares MapLayerOrder and footprints; shared code evaluates the same
 * style/width/stripe expressions and invokes a typed sink without a second command list.
 * No uploads, GL/Vulkan handles, worker jobs, readiness decisions or fade clocks live here.
 * Ground/detailed suppression, placement and reusable width scratch come from the caller.
 * Visual: base ground, landcover, water, footprints, road casings/fills, surfaces, lanes,
 * crosswalks, then points in their original order and colours.
 * Verification: source-move equivalence and Java type-delta; real Android pixels via CI.
 */
final class MapFlatLayers {
    private MapFlatLayers() {}
    /** Purpose: typed submission boundary retaining API-specific path ownership.
     * Invocation: each ordered layer. Contract: synchronous render-owner calls with immutable
     * path/source placement; sink retains its own original LOD/upload/direct-stencil behavior.
     * Verification: GLES uses one method reference to its unchanged path implementation. */
    interface PathSink<C extends MapLayerOrder> {
        void path(C item, TilePath path, Tile tile, float tx, float ty, float unit,
                  float radius, int color, float a, float b, float c, float stripe);
    }
    /** Purpose: evaluate the complete existing 2D stack without duplicating style logic.
     * Invocation: NativeGpuRenderer.drawPrepared and future Vulkan frame planner.
     * Contract: exact original expressions; prepared data only, no readiness promotion.
     * Visual: same flat layers, clipping/stripe arguments and detailed replacements.
     * Verification: byte-normalized extraction audit and all-source Java checks. */
    static <C extends MapLayerOrder> void draw(Tile tile, Scene s, IosRoadStyles styles, float z,
            NativeMapGeometry g, C item, BuildingFootprints footprints, float tx, float ty, float unit,
            boolean groundUnder, boolean detailed3d, float[] widths, PathSink<C> sink) {
        // Purpose: draw matched Apple landcover from full feature attrs before higher-order water.
        // Invocation: one resident tile in Apple-colors mode; current-colors mode omits these new fills.
        // Contract: reuse stable PID104 index order; paths and tile geometry remain immutable.
        // Visual: parks, sand and other native polygon colors use conditional PID92.
        // Verification: real-tile/STYL host comparison; Android pixels pending.
        // Flat ground first (Claude 2026-12-07, user: Map mode cemetery beige when zoomed in): the style-58 ground surface
        // (100=3 PINETerrain, style 7263) covers the whole tile and is #e7e1dc from z16; drawn after the land fills it
        // painted over every park/cemetery green (host: s58 14/4828/6161 -> SURF 7263 z14 f9f5ed, z16 e7e1dc). Like 3D,
        // the ground goes under the land fills; the surfaces loop below skips it.
        if (!detailed3d && !groundUnder && styles != null) {
            for (int i = 0; i < g.surfaces.length; i++) {
                NativeMapGeometry.SurfaceGroup surface = g.surfaces[s.appleColors ? item.surfaces[i] : i];
                if (!Integer.valueOf(3).equals(surface.attrs.get(100))) continue;
                int color = s.appleColors ? styles.appleFill(surface.style, surface.variant, z) : styles.fill(surface.style, z);
                if ((color >>> 24) != 0) sink.path(item, surface.path, tile, tx, ty, unit, 0, color, 0, 0, 0, 0);
            }
        }
        // Close-up 3D outlines (Claude 2026-12-07, user: park edges by the sidewalk jagged/wavy when zoomed in). Apple ships
        // the ground raster (~1-2 m squares) only at z14/z15; a closer tile borrows its ancestor's (span > 1), so a straight
        // park edge becomes a magnified staircase (host: s58 14/4828/6161 raster vs our 4-tap blend, /tmp/cem/park-cmp.png).
        // iOS has no raster there and draws exact shapes. So over a borrowed raster, draw the land fills from their real
        // outlines (the Map-mode set, mapVariant) on top of the ground; water, roads and paths still draw after them.
        // Gate on the view zoom, not only span (95ad6d4 phone test still wavy): base style-1 tiles stop at z14 (manifest
        // zoom ranges ... 12, 14), so close up the app draws z14 tiles with their OWN raster (log: every upload cell=1/0/0)
        // magnified 32-64x. iOS stops using the raster from z16 (ch155 only at z14/z15), so switch to outlines there.
        boolean outlinesOverGround = groundUnder && (g.ground.span > 1 || z >= 16f);
        if (s.appleColors && styles != null && g.polygons.length > 0 && (!groundUnder || outlinesOverGround)) {
            for (int index : item.polygons) {
                NativeMapGeometry.PolygonGroup polygon = g.polygons[index];
                // GROUND-RASTER REWORK (user 2026-12-07): mapVariant keeps Kittyhawk parks/cemeteries green in Map mode only
                // by UN-HIDING the fills iOS hides, until Map mode draws the iOS ground raster; then undo the un-hide:
                // go back to polygon.variant here (see PolygonGroup). The close-up 3D outlines use it too.
                boolean unhide = s.mode == NativeMapView.MODE_MAP || outlinesOverGround;
                int color = styles.appleFill(polygon.style, unhide ? polygon.mapVariant : polygon.variant, z);
                if ((color >>> 24) != 0) sink.path(item, polygon.path, tile, tx, ty, unit, 0, color, 0, 0, 0, 0);
            }
        }
        // Purpose: sample Apple's WaterPolygon PID92 at the existing map zoom; off restores the exact old fill.
        // Invocation: each GL tile draw from the palette-bearing immutable Scene.
        // Contract: reuse the loaded style asset; before it loads, retain the previous water color.
        // Visual: Apple blue varies with zoom; Current colors keeps #A2DAF2.
        // Verification: real-tile/STYL host values; on-device frame remains UNVERIFIED.
        int waterColor = s.appleColors && styles != null ? styles.waterFill(z) : 0xffa2daf2;
        sink.path(item, g.water, tile, tx, ty, unit, 0, waterColor, 0, 0, 0, 0);
        // Purpose: draw worker-packed iOS footprints through the retained TilePath engine.
        // Invocation: regular Map mode, after water and before roads; existing 3D/Flyover passes stay intact.
        // Contract: immutable palette and geometry only; no decoding or allocation on the GL thread.
        // Visual: pale building roof fills with a thin zoom-scaled outline. Device pixels pending.
        IosBuildingAppearance buildings = IosBuildingAppearance.loaded();
        // Footprints were made ready by the caller (the tile is not drawn without them in Map mode + iOS look).
        if (footprints != null && buildings != null) {
            sink.path(item, footprints.fill, tile, tx, ty, unit, 0, buildings.fill(z), 0, 0, 0, 0);
            sink.path(item, footprints.outline, tile, tx, ty, unit,
                    buildings.width(z) * s.density / (2 * unit), buildings.outline(z), 0, 0, 0, 0);
        }
        if (styles != null) {
            // Apple mode uses native conditional color/order for each full road attribute set.
            // Current mode retains feature-group order and the prior base IRS2 color sampler.
            for (int pass = 0; pass < 2; pass++) for (int i = 0; i < g.roads.length; i++) {
                NativeMapGeometry.RoadGroup road = g.roads[s.appleColors ? item.roads[i] : i];
                // Purpose: use the existing group's worker-resolved widths in Apple appearance mode.
                // Invocation: both road casing/fill passes; other engines and lane units are unchanged.
                // Contract: no GL-thread matching/IO/allocation; Current colors keeps its prior base widths.
                // Verification: source/data checks; Actions compilation and real-screen checks are separate.
                if (!(s.appleColors ? styles.widths(road.style, road.variant, z, widths)
                        : styles.widths(road.style, z, widths))) continue;
                float w = pass == 0 ? widths[1] : widths[0];
                int color = s.appleColors
                        ? (pass == 0 ? styles.appleCasing(road.style, road.variant, z)
                                : styles.appleFill(road.style, road.variant, z))
                        : (pass == 0 ? styles.casing(road.style, z) : styles.fill(road.style, z));
                if (w > 0 && (color >>> 24) != 0) sink.path(item, road.path, tile, tx, ty, unit,
                        w * s.density / (2 * unit), color, 0, 0, 0, 0);
            }
            for (int i = 0; i < g.surfaces.length; i++) {
                NativeMapGeometry.SurfaceGroup surface = g.surfaces[s.appleColors ? item.surfaces[i] : i];
                if (detailed3d || Integer.valueOf(3).equals(surface.attrs.get(100))) continue;   // ground: drawn first above
                int color = s.appleColors ? styles.appleFill(surface.style, surface.variant, z)
                        : styles.fill(surface.style, z);
                if ((color >>> 24) != 0) sink.path(item, surface.path, tile, tx, ty, unit, 0, color, 0, 0, 0, 0);
            }
            double yc = tile.y + tile.span / 2;
            double lat = Math.atan(Math.sinh(Math.PI * (1 - 2 * yc / 4096.0)));
            double metres = tile.span * 40075016.686 / 4096.0 * Math.cos(lat);
            for (NativeMapGeometry.LaneGroup lane : g.lanes) {
                if (detailed3d) continue;
                if (styles.widths(lane.style, z, widths)) sink.path(item, lane.path, tile, tx, ty, unit,
                        (float) (widths[0] / (2 * metres)), lane.color, 0, 0, 0, 0);
            }
        }
        for (NativeMapGeometry.Crosswalk crosswalk : g.crosswalks) {
            if (detailed3d) continue;
            float len = crosswalk.dirX * crosswalk.dirX + crosswalk.dirY * crosswalk.dirY;
            boolean stripe = crosswalk.mapped && len > 0;
            float a = stripe ? crosswalk.dirX / len : 0, b = stripe ? crosswalk.dirY / len : 0;
            sink.path(item, crosswalk.path, tile, tx, ty, unit, 0, 0xffffffff, a, b,
                    -(a * crosswalk.originX + b * crosswalk.originY), stripe ? 1 : 0);
        }
        sink.path(item, g.pointPath, tile, tx, ty, unit, 3f / unit, 0xff276fc0, 0, 0, 0, 0);
    }
}
