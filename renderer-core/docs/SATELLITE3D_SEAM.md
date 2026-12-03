# Satellite 3D integration seam

## Current renderer

`NativeMapView.publishFrame()` passes `centerX`, `centerY`, and `unit()` to
`NativeGpuRenderer.Scene`; `unit()` is `512 * zoom` pixels per world unit.
`NativeGpuRenderer.onDrawFrame()` calls native `begin()`, draws the selected
2D tiles, then calls `drawBuildingPass()`. The native JNI owner lives in
`tile_gpu_jni.cpp`, which forwards to `TileGpuRenderer` in
`tile_gpu_renderer.hpp`. `native_jni.cpp` handles tile decoding, not frame
submission. `tmesh.cpp` and `dv3d.cpp` decode road and surface geometry; they
do not upload GL resources. `host_egl_context.hpp` supplies a host GLES3 test
context with depth and stencil attachments.

`TileGpuRenderer::add()` stores vertex and optional index bytes in
`RetainedGpuBuffer`; `uploadNow()` sends them to GL. `geometry()` creates a
per-item VAO, binds the VBO and optional EBO, and calls `glDrawElements` or
`glDrawArrays`. `drawBuildings()` uses the same retained item/VAO machinery,
with a dedicated vertex layout and shader. `begin()` clears colour, stencil,
and depth, enables standard alpha blending, and initially disables depth.
`drawBuildings()` enables depth test and writes depth; `endBuildings()`
restores the tile program. The new polygon and splat passes belong after the
base tiles and before any composited UI overlay. Polygon depth writes must
precede splats; splats need depth test on, depth writes off, culling off,
and `SRC_ALPHA, ONE_MINUS_SRC_ALPHA` blending.

## Placement contract

The demo camera uses a 4096-unit, z12 Web Mercator world: world X increases
east and world Y increases south. For longitude `lon` and latitude `lat` in
degrees, the model origin is

```
originX = 4096 * (lon + 180) / 360
originY = 4096 * (1 - asinh(tan(lat * pi / 180)) / pi) / 2
```

At origin latitude `lat0`, local east/up/south metres `(e,u,s)` map to
`worldX = originX + e / metresPerWorldUnit` and
`worldY = originY + s / metresPerWorldUnit`, where
`metresPerWorldUnit = 2*pi*6378137*cos(lat0)/4096`.
Screen coordinates follow the existing scene camera:
`screenX = width/2 + (worldX-centerX)*unit` and
`screenY = height/2 + (worldY-centerY)*unit` (screen Y down).
The existing building shader expresses height with a top-down perspective
lift derived from a Java field of view, not a general view/projection matrix.
A Flyover pass must therefore use that same camera convention or add an
explicit shared matrix; the current engine has no general MVP uniform.

The supplied GLB's `extras.originWGS84` is `[36.1147,-115.1728,0]` and its
frame is east/up/south metres. Its eight polygon primitives are indexed
triangles with float POSITION/TEXCOORD_0 and PNG buffer-view textures; its
seven splat primitives are non-indexed triangles with float POSITION and
normalized unsigned-byte RGBA COLOR_0. The splat material is unlit,
double-sided, and `alphaMode=BLEND`. These are coloured triangles, not 3DGS.

## Integration boundary and verification

The intended loader entry is a worker-side GLB read followed by a GL-thread
upload through a new `TileGpuRenderer` item type and `tile_gpu_jni.cpp` seam.
The demo app currently supplies vector tile coverage and has no satellite
base imagery path or a general textured-mesh pass. The GLB is in the repo,
but is not yet packaged as an Android asset. The actual on-screen look needs
device verification after native compilation is authorized.
