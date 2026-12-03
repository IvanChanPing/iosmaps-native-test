# Flyover Android port handoff

## Current state

The single-tile assets and the two-pass renderer sources are staged. This is
**incomplete source work**, not an integrated or compiled app. This turn's
Android compilation gate prohibits Gradle, externalNativeBuild, APK creation,
and device execution. The existing root `CMakeLists.txt` and
`android-demo/app/src/main/java/com/iosmaps/renderer/demo/NativeGpuRenderer.java`
have same-day edits from another session; they were left untouched. The
`MapActivity.java` toggle hook was also withheld because the native file is not
in the library's source list yet.

## New files

- `flyover_layer.cpp`: JNI-owned GLES3 mesh and splat passes, including
  independently indexed position/UV expansion and material20 RGBA expansion.
- `android-demo/app/src/main/java/com/iosmaps/renderer/demo/NativeFlyoverLayer.java`:
  asset loading, HEIC decode, overlay surface, and map-camera snapshot adapter.
- `android-demo/app/src/main/assets/flyover-vegas/`: the sample's nine input files
  (`mesh-xyz-f32le.bin`, `mesh-uv-f32le.bin`,
  `mesh-position-indices-u32le.bin`, `mesh-uv-indices-u32le.bin`,
  `mesh-face-materials-u32le.bin`, `atlas-0.heic`, `splat-xyz-f32le.bin`,
  `splat-material20.bin`, `tile.json`).
- `BUILD_NOTES_FLYOVER.md`.

## Hooks still required after the other session's edits settle

1. In root `CMakeLists.txt`, append `flyover_layer.cpp` to the existing
   `add_library(iosmaps_renderer SHARED ...)` source list.
2. In `MapActivity.java`, create a `Flyover` button. On enable, attach
   `NativeFlyoverLayer(this, map)` to the `FrameLayout` above the map and below
   controls; on disable, remove it. Pair its `onPause()` and `onResume()` with
   the existing `map` lifecycle calls.
3. Before enabling the mode, resolve the camera placement contract. The draft
   layer anchors the verifier's tile-local view at toggle time and maps 2D map
   camera changes with a placeholder 31-metre scale. This is **not proven**
   geographic camera synchronization. The demo seam supplies no general MVP.
   Replace the placeholder with a documented map-world-to-local transform
   derived from the tile georeference and the existing camera. Read `tile.json`
   at runtime, including its counts and atlas dimensions, rather than relying
   only on hardcoded sample dimensions.
4. Confirm the two-surface stacking, touch forwarding, HEIC decode, render
   errors, and GL resource release on a device. These remain unverified.

## Authorized future build command

From `android-demo/`, run `./gradlew :app:externalNativeBuildDebug` once Android
compilation is authorized. Then run the app on an API 28+ GLES3 device, enable
Flyover mode, and check that the Vegas photo-textured 3D mesh appears with soft
vegetation triangles, follows pan/zoom, survives pause/resume, and that the
toggle returns to the native map. Neither native compilation nor the on-screen
check occurred in this turn.
