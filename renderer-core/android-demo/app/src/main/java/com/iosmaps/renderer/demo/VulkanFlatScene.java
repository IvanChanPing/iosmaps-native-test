package com.iosmaps.renderer.demo;

/** Purpose: retain one real prepared map path for the explicit opaque Vulkan milestone.
 * Invocation: host's Debug fill/stroke buttons, before retiring GLES. Contract: metadata-only
 * selection on UI; JNI copying/validation/allocation run on the render owner. Retain immutable
 * packed arrays from the closest available tile; no triangulation, decoder, style engine or
 * CPU-release claim is replaced. Camera updates keep their original double placement arithmetic.
 * Visual: one blue polygon or rounded blue road on pale land, at the retained map camera.
 * Verification: production TilePath fixture export and real GPU images; Android buttons via CI.
 */
final class VulkanFlatScene {
    private static final long MAX_BYTES = 8L * 1024 * 1024;
    final byte[] vertices, indices;
    final boolean wide, stroke;
    final long identity;
    private final double x, y, span, startX, startY, startUnit;
    private final float startPitch, startBearing, startDensity;
    private final float[] clip;
    private VulkanFlatScene(MapScene.Scene scene, MapScene.Tile tile, TilePath path, boolean stroke) {
        vertices = path.vertexBytes(); indices = path.indexBytes(); wide = path.wideIndices();
        this.stroke = stroke; identity = path.gpuId; x = tile.x; y = tile.y; span = tile.span;
        startX = scene.x; startY = scene.y; startUnit = scene.unit;
        startPitch = scene.pitch; startBearing = scene.bearing; startDensity = scene.density;
        clip = new float[]{tile.left,1-tile.bottom,tile.right,1-tile.top};
    }
    private static boolean eligible(TilePath path, boolean stroke) {
        if (path == null || path.vertexCount() == 0 || path.isStroke() != stroke || (!stroke && !path.isTriangles())) return false;
        byte[] vertices = path.vertexBytes(), indices = path.indexBytes();
        return vertices != null && vertices.length > 0 && (long)vertices.length + (indices == null ? 0 : indices.length) <= MAX_BYTES
                && (!stroke || (indices != null && indices.length > 0));
    }
    static VulkanFlatScene pick(MapScene.Scene scene, boolean stroke) {
        if (scene == null) return null;
        MapScene.Tile selected = null; TilePath path = null; double best = Double.POSITIVE_INFINITY;
        for (MapScene.Tile tile : scene.tiles) {
            if (tile.geometry == null || tile.left >= tile.right || tile.top >= tile.bottom) continue;
            double dx = tile.x+tile.span/2-scene.x, dy = tile.y+tile.span/2-scene.y, distance = dx*dx+dy*dy;
            if (distance >= best) continue;
            NativeMapGeometry geometry = tile.geometry; TilePath candidate = null;
            if (stroke) {
                for (NativeMapGeometry.RoadGroup group : geometry.roads) if (eligible(group.path,true)) { candidate = group.path; break; }
            } else {
                if (eligible(geometry.water,false)) candidate = geometry.water;
                if (candidate == null) for (NativeMapGeometry.PolygonGroup group : geometry.polygons)
                    if (eligible(group.path,false)) { candidate = group.path; break; }
            }
            if (candidate != null) { selected = tile; path = candidate; best = distance; }
        }
        return path == null ? null : new VulkanFlatScene(scene,selected,path,stroke);
    }
    void camera(VulkanClearSession session, MapScene.Scene scene) {
        double centreX = scene == null ? startX : scene.x, centreY = scene == null ? startY : scene.y;
        double cameraUnit = scene == null ? startUnit : scene.unit;
        float density = scene == null ? startDensity : scene.density;
        float unit = (float)(span*cameraUnit);
        session.camera(scene == null ? startPitch : scene.pitch, scene == null ? startBearing : scene.bearing,
                (x-centreX)*cameraUnit,(y+span-centreY)*cameraUnit,unit,clip,stroke ? 1.5f*density/unit : 0,0xff276fc0);
    }
}
