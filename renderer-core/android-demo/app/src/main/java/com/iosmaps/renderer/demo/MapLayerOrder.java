package com.iosmaps.renderer.demo;

/** Purpose: canonical stable style ordering shared by the GPU backends.
 * Invocation: resident tile planning before flat or detailed drawing.
 * Contract: original exact zoom/style/detailed-identity invalidation and primitive arrays;
 * no tile/path or GPU handles retained. Ties keep source order through TileDrawOrder.
 * Visual: preserves every existing layer's draw order. Verification: exact source-move audit
 * and complete Java type-delta checks; phone rendering is the later CI test.
 */
class MapLayerOrder {
    IosRoadStyles orderStyles;
    float orderZoom = Float.NaN;
    Object orderDetailed;
    int[] polygons, roads, surfaces, detailed;

    // Purpose: reuse style-sorted index arrays across camera-only redraws.
    // Invocation: resident Apple-color tile before draw; exact zoom/style identity invalidates.
    // Contract: stable original tie order, primitive indices only; never retain tile/path arrays.
    // Visual: identical draw order and zoom-dependent styles. Verification: host stable-sort check.
    void prepareOrder(NativeMapGeometry g, IosRoadStyles styles, float z) {
        if (orderStyles == styles && Float.floatToIntBits(orderZoom) == Float.floatToIntBits(z) && orderDetailed == g.detailed) return;
        orderDetailed = g.detailed;   // a tile's 3D copy (same gpuId) brings a different detailed array
        polygons = TileDrawOrder.sorted(g.polygons.length, i -> styles.appleOrder(g.polygons[i].style, g.polygons[i].variant, z));
        roads = TileDrawOrder.sorted(g.roads.length, i -> styles.appleOrder(g.roads[i].style, g.roads[i].variant, z));
        surfaces = TileDrawOrder.sorted(g.surfaces.length, i -> styles.appleOrder(g.surfaces[i].style, g.surfaces[i].variant, z));
        detailed = TileDrawOrder.sorted(g.detailed.length, i -> g.detailed[i].style < 0 ? -1
                : styles.appleOrder(g.detailed[i].style, g.detailed[i].variant, z));
        orderStyles = styles; orderZoom = z;
    }
}
