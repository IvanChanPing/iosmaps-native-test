# Changelog

## 2026-12-04 street names repeat like iOS, once per street not once per block (branch claude/road-label-stitch)
- Phone screenshots of 4625a65: the same name showed 2-4 times close together (97th St Transverse x3, Ed Koch Queensboro Bridge x4): we offered one candidate per tile name record.
- iOS LineLabelPlacer::doUpdatePositions places per joined line: n = length / (repeat distance + label extent), k = highest power of two <= n; k < 3 -> one name at the middle, else at i/k (middle first, then quarters, then eighths). roadMetricsForZ repeat distance = 300 pt default capped by 0.375 * (view width + height).
- New RoadLabelRepeats (pure Java) + MapRoadLabels places each joined street line once per frame at those fractions. Live hooks TESTAPP_LABEL_REPEAT_PT (300) and TESTAPP_LABEL_REPEAT_VIEW_FRAC (0.375). roadLabelDiag adds lines=.
- Not ported / UNVERIFIED: per-style repeat overrides, the start/end-justified extra candidates, dedupePlacements, exact label-extent term (we use text width).
- RoadLabelRepeatsHostTest 8/8. Phone look not yet checked.

## 2026-12-03 street names continue across tile edges (branch claude/road-label-stitch)
- Phone log for 499f67a: placed share 6.6% -> 10.9% after same-name stitching, but chains still stopped at every tile edge.
- iOS joins a street's per-tile lines between tiles inside LabelLineZSet::connectEntries (tile mode, called from LabelLineStore::consumeWorkUnits), matching line ends across the tile edge within 0.001 tile.
- MapRoadLabels.stitchAcrossTiles: when the drawn tile set changes, joins each name's per-tile chains among same-zoom tiles (RoadLabelChains, eps 1e-3 tile) and lays the name on the joined line. Join rule is our dot <= 0 continuation; iOS pairs line END with line START by edge position (equivalence for oppositely stored lines UNVERIFIED).
- RoadLabelChainsHostTest 10/10 (adds tile-edge cases). Phone look not yet checked.

## 2026-12-03 street names use the whole street (branch claude/road-label-stitch)
- Phone log showed only ~1 in 25 name candidates placed: each tile name record points at ONE block-length road piece, so most names were longer than their piece and got hidden.
- New RoadLabelChains joins same-name pieces end-to-end with the iOS VectorKit rules (connectedSegmentInsert / LabelLineStitchSegment::direction / LabelLineZSet::connectEntries): ends at one point join only if they point away from each other (dot <= 0), max 1000 pieces per line. Our pick among several valid partners is the straightest pair; VectorKit's extra attribute/distance tie-break is not ported.
- Real Manhattan z14 tile: median road length a name can use 0.075 -> 0.211 tile; all 227 anchors stay on their mapped chain segment. Host tests RoadLabelChainsHostTest 8/8, RoadLabelPathHostTest 13/13.
- Decoded-tile cache format 9 -> 10 (old caches re-decode once). Phone look not yet checked.

## 2026-12-03 street names laid out like iOS (branch claude/road-label-ios-path)
- Street names are now drawn letter-by-letter along their own road (RoadLabelPath), instead of one straight word turned to a single road segment.
- iOS rules from VectorKit 24B156 (REA/Ghidra): reading direction = normalize(3 tangents over the word + 3 x chord) (findLineLayoutDirection); a name is hidden when it runs off its road, or when neighbouring letters' road directions differ by more than dot 0.8 (<=3 letters) / 0.6 (>=4 letters) (placeGlyphsOnRoadPath). Fixes names tilting across bends when zoomed out and highway names lying across the highway.
- Replaces the hand-made diagonal-fit gate (RoadLabelReadability, live keys TESTAPP_LABEL_AXIS_EPS_DEG / TESTAPP_LABEL_DIAGONAL_FIT). New live keys TESTAPP_LABEL_BEND_SHORT 0.8 / TESTAPP_LABEL_BEND_LONG 0.6 (<=0 disables).
- Decoded-tile cache format 8 -> 9 (labels keep their road polyline); old caches re-decode once. Host test: RoadLabelPathHostTest 13/13. Phone look not yet checked.

## 2026-12-01 build 20 (perf20)
- Log uploader: retries on the default network, keeps failed batches, shows the exact upload error once, and reports it when uploads recover (failures were silently dropped).

## 2026-12-01 build 19 (perf19)
- Pinch zoom responds from the first two-finger move (own pinch tracker; Android ScaleGestureDetector had a ~25-27 mm minimum span + slop dead zone during which the map did nothing).

## 2026-12-01 build 18 (perf18)
- Pan glide now uses Apple's MapKit/VectorKit dynamic animation: glide only above 200 pt/s, per-axis decay 0.995 per ms (flat map), stop below 10 pt/s (replaces Android OverScroller).

## 2026-12-01 build 17 (perf17)
- Port Apple GeoServices curve LOD (_createLOD/lineArcSplineFlatten/quadraticBezierFlatten): curved roads/polygons now decode instead of failing with "curve LOD stage not implemented".
- GPU tile cache bounded by 192 MB instead of 64 tiles (fewer re-uploads when panning back).

## 2026-12-01 build 16 (perf16)
- Per-mesh vertex array objects: each draw binds one VAO instead of re-specifying the vertex layout (fewer GL calls per draw).

## 2026-12-01 build 15 (perf15)
- Lower per-draw CPU cost: no glGetError per draw (once per frame instead); stencil/colour-mask/cover-mode state only sent when it changes.

## 2026-12-01 build 14 (perf14)
- Fix: roads missing for ~10 s+ after reopening (road styles were only loaded on the network-decode path; decoded-cache tiles never loaded them).
- Tile cross-fade restored behind NativeGpuRenderer.TILE_FADE (default false).

## 2026-12-01 build 13 (perf13)
- Max zoom raised from 64 to 256*density to match Apple VKCameraController maximumZoomLevel 21 (REA VectorKit); overzooms deepest tile level.

## 2026-11-30 18:35 UTC — Native coverage test APK build

- Parent-verified Android debug build succeeded: Java21; android/gradlew --no-daemon --max-workers=1 -p renderer-core/android-demo :app:assembleDebug. Build log: ../codex-review/coverage-build-20261130.log.
- Canonical APK: ../native-map-debug.apk; demo copy: android-demo/native-map-debug.apk. Size 4273877 bytes; SHA256 fcaea5615d130b8486c1b3d809700d55917daf484fdccd0a00e4b6bfcc1cb9c0. Package com.iosmaps.renderer.demo v1/0.1, min26/target36. Signature verification and NativeCoverage_select JNI export inspection passed for all four packaged ABIs.
- HTTPS delivery returned HTTP200 and identical bytes: https://204-168-163-118.sslip.io/trackers/static/native-map-coverage-20261130.apk. Host verifier passed five actual fixtures. Android UI, installation and performance acceptance remain unperformed; full native per-layer scheduling remains unfinished.
- No source edits this turn. No commit/finalize: shared untracked scaffold is outside this bookkeeping scope; generated APK is over the 1 MB commit limit.


## 2026-11-30 18:55 UTC — Coverage lag source candidate; runtime acceptance pending

- Source-only candidate: android-demo/app/src/main/java/com/iosmaps/renderer/demo/TileStore.java memoizes coverage by requested keys and dataGeneration, invalidating on new data/close; NativeMapView.java merges only adjacent rectangles with matching geometry/key/world-copy. Baselines: ../codex-review/lag-fix-baseline.
- Parent reports eight Java files parsed and exact diff reviewed. These edits have no Android compilation or runtime fix proof; missing-tile cause remains unresolved. No APK produced for this step.
- User correction requires complete command research and box tests before phone UI. No-UI capture/access/SFTP preflight passed with15 hashed payload files and a finite2-second idle Perfetto trace; this is not a map reproduction. Full evidence and next step are in VOLUME_TO_STORAGE_JOURNAL.md,2026-11-30 18:55 entry.


## 2026-11-30 19:59 UTC — Tile planning reuse source candidate; Android acceptance pending

- NativeMapView.java coalesces camera/data refreshes into one animation-frame callback; reuses visible placement lists for unchanged XYZ bounds and drawable coverage for the same TileStore coverage plan. Stable row-major coverage keys retain independent center-priority fetch ordering. Attach/detach callback cleanup and provider-change cache invalidation included; TileStore.java unchanged.
- Parent reports ParseJava parsed all eight Java files, actual diff/callers reviewed, drawing/style/gesture tail unchanged and no trailing whitespace. Parsing does not establish Android type correctness, runtime behavior, GPU resource reuse or resolution of the measured 392 ms graphics stall. No APK/Android compilation or Redroid/UI/timing check performed for this candidate; smoothness goal remains incomplete.
- Source SHA256 dbdfebb2d5d99a8755d1c869ddc302b880e41b0a80d8b6297583f2642dff1f2b. Baseline/review patch: ../codex-review/tile-reuse-20261130/NativeMapView.java.before and tile-reuse.patch. No commit/finalize: shared untracked scaffold; source-only acceptance pending.


## 2026-11-30 20:03 UTC — Tile planning reuse Android debug build; runtime pending

- Parent-verified session96277/36b2e7 completed exit0: BUILD SUCCESSFUL40s,43 tasks,12 executed/31 up-to-date, all four ABIs. NativeMapView.java SHA256 dbdfebb2d5d99a8755d1c869ddc302b880e41b0a80d8b6297583f2642dff1f2b; no product source changes this turn.
- Canonical ../native-map-debug.apk and android-demo/native-map-debug.apk copied and hash-verified (fddabc):4273877 bytes, SHA256062f204a61ef13232efd142bb4919a10009fa585b309b3849590a1ff63ee3544. apksigner passed with signer546d860da2ea86704965aedc65fdf95a2e5cdbf6c0ff8aa365a8cbd006910154; package com.iosmaps.renderer.demo, min26/target36, launcher MapActivity.
- Android compilation passed; actual renderer UI, performance, complete tiles and smoothness acceptance remain UNVERIFIED. Runner storage authorization pending; artifact not published/offered for installation. No commit/finalize while runtime acceptance is pending; generated APK exceeds1MB and is not staged.


## 2026-11-30 20:38 UTC — Tile planning candidate tested; smoothness acceptance failed

- Parent exercised baseline and candidate through actual input swipes and personally viewed loaded/panned screenshots on isolated data-volume Redroid15 (2CPU/2GiB/no-swap,1080x2400dpi420,software GPU). Physical phone untouched; source unchanged. Candidate SHA256062f204a61ef13232efd142bb4919a10009fa585b309b3849590a1ff63ee3544 remains installed on owned codex-tile-lag-15.
- Both rendered real map data with normal status; opaque colored rectangles and uncovered post-pan regions remain. Complete tile coverage is unproven. gfxinfo after four real swipes: baseline11/11janky,p50700ms,p901000ms; candidate10/10janky,p50750ms,p901200ms. Both fail smoothness. Single paired run, different final positions/coverage and software GPU/caps do not establish causal regression or physical-phone behavior.
- Initial map crop raw RGBA bytes differ in297channel bytes of8683200; no pixel-identity claim. Earlier PIL getbbox=None identity inference superseded. No app crash observed in captured crash buffers. Source coalescing is insufficient; goal incomplete, not fixed/not ready to ship. Next is three-search investigation of repeated tile drawing/resources within allowed tile-rendering code. No commit/finalize or shipment; runner preserved. Full parent receipts: VOLUME_TO_STORAGE_JOURNAL.md,2026-11-30 20:38 entry.


## 2026-11-30 21:01 UTC — Host static retained GLES buffer unit; app integration incomplete

- Added retained_gpu_buffer.hpp and verify_retained_gpu_buffer.cpp: static CPU byte ownership, retained GL buffer, explicit dirty-range uploads, clean reuse, context-loss/release ownership. Parent strict C++17 syntax/warnings and native Linux EGL/GLES executable checks passed.
- Parent-tested all three real captured vertex pools: 51+841+14001=14893 vertices, byte-exact mapped readback, 60 clean zero-upload reuses per pool, 8-byte dirty update, context destruction/recreation, eviction/recreate and invalid-range rejection. Driver: OpenGL ES3.2 Mesa25.2.8 llvmpipeLLVM20.1.2 software. Evidence: ../codex-review/tile-gpu-probe/result.txt and provenance.json.
- Host buffer correctness only: no actual draw/UI/performance proof, Android integration/build/install or phone testing. NativeMapView unchanged; Canvas drawing remains. Smoothness incomplete. Next integrate drawing with existing styles/clips and dynamic camera data, then authorized APK/Redroid acceptance. Current-turn Android/APK compile gate preserved; no finalize or commit.


## 2026-11-30 21:27 UTC — Retained tile GPU source integrated; Android acceptance pending

- Source integration routes worker-prepared immutable contour vertices through GLSurfaceView NativeGpuRenderer and six JNI methods to TileGpuRenderer retained buffers. Camera/style/clip uniforms remain separate; existing layers/formulas retained. GL-thread resources use LRU32 plus current pins and confirmed-context-loss abandon. This does not claim exact Apple shader equivalence.
- Parent reports all10 Java files parsed only, actual JNI strict host C++ syntax passed, manifest XML/whitespace and exact diff reviewed. Same app TilePath exporter and native renderer ran on Mesa llvmpipe for all3 real captured pools14893vertices:16px pan,0pixel mismatches,0vertex upload bytes on second draw. Visible pixels310/7934/122833; initial uploads6120/193800/738660bytes. Evidence: ../codex-review/tile-gpu-integration-test/results.txt, provenance.json and three diagnostic PPMs, not app screenshots.
- Parent reports retained-buffer regression passed all3pools,60clean reuses,8byte update, invalid-range rejection, context recreation, eviction and readback. No Android compile/link/install/EGL-window/UI/seam/lifecycle/performance proof; smoothness incomplete. Previous installed APK jank results do not describe this unbuilt source. Next authorized APK build then same Redroid pan comparison; no physical-phone tests/new decompile. No commit/finalize while Android verification remains incomplete.


## 2026-11-30 22:08 UTC — Retained GPU APK compiled and delivered; smoothness incomplete

- Parent build session8526/result9b8439 passed: BUILD SUCCESSFUL36s,43tasks,18executed/25up-to-date, all4ABIs. Canonical ../native-map-debug.apk and android-demo/native-map-debug.apk:5096574bytes, SHA25675034dd8f9754845ac2fad0e051527d7fc3b901266f31c3206209b0410ced245. apksigner passed; packagecom.iosmaps.renderer.demo version1/0.1 min26target36 GLES3 launcherMapActivity. No source edits this turn.
- Parent installed and cold-launched on owned mounted Redroid15, viewed actual map, and exercised four real pan swipes with changed screenshots and empty before/after crash buffers. Preexisting yellow/green rectangles remain. Zoom tap does not establish zoom behavior. SurfaceFlinger15Hz active/render rate and separate SurfaceView mean old HWUI gfxinfo cannot establish new GL smoothness; smoothness/complete coverage remain UNVERIFIED.
- HTTP200 download matches canonical SHA: https://204-168-163-118.sslip.io/trackers/static/native-map-gpu-20261130.apk. Correct static directory is /root/agent-work/projects/tracker-bridge/static; no server configuration changed. Next measure separate GL surface frame timing under controlled Redroid pan; no physical-phone tests/new decompile. Full receipts in VOLUME_TO_STORAGE_JOURNAL.md2026-11-30 22:08. No finalize/commit while acceptance incomplete; APK exceeds1MB and is not staged.


## 2026-11-30 22:46 UTC — Yellow material partition source correction and bounded neighbour prefetch

- Parent host evidence: preserve native triangle-order logical submesh groups and resolve material ranges/polyline bases. Same raw style58 tile12/1205/1539 changes sand coverage from153triangles/area1.0 to16triangles/area0.0000315345823764801; all prior material multiplicities preserved/recovered. Total decoded bytes increase7201440→7906272. Host app TilePath/native renderer diagnostic coverage253952→10pixels, pan0mismatches/0reuploads; this is not Android/full-map visual proof. Evidence/baselines: ../codex-review/tile-yellow-diagnosis.
- Visible-first one-tile border uses spare capacity within existing32-slot cache; serial fetch retained and offscreen arrivals/failures suppress status/frame callbacks. Parent planner probe:15visible32requested, eastneighbours0/5→5/5, priority/uniqueness/budget checks passed. No measured device arrival/FPS claim.
- Parent reports strict C++ syntax, all11Java parse, Java planner probe, realz15/z17 decode and diff checks passed; standard/road outputs and z15surface byte-identical. No Android/APK build this turn; installed/public75034dd8APK unchanged. Next authorized compile and actual Redroid yellow/pan/new-tile test; smoothness goal incomplete. No finalize/commit while APK/runtime acceptance remains pending. Full receipts: VOLUME_TO_STORAGE_JOURNAL.md,2026-11-30 22:46.


## 2026-11-30 22:55 UTC — Material partition/prefetch APK compiled, published and smoke checked

- 2026-11-30 22:55 — Parent build e06dfc passed assembleDebug: BUILD SUCCESSFUL38s,43tasks,14executed/29up-to-date. Canonical ../native-map-debug.apk and android-demo/native-map-debug.apk are5110974bytes, SHA256bd0f76eb515136b8e4190fc93a077bf4d459bc186b0b5f6e69a5d308ff66b179. fde81f signature passed, signer546d860da2ea86704965aedc65fdf95a2e5cdbf6c0ff8aa365a8cbd006910154; packagecom.iosmaps.renderer.demo min26target36. No source edits this turn.
- 2026-11-30 22:55 — Parent installed and cold-launched on owned Redroid15(Status ok1257ms), exercised two real opposite pan swipes and viewed prefetch-loaded.png/prefetch-pan.png. Yellow whole-tile rectangle absent in observed area; initial corners empty and pan frame filled. Both captured crash-buffer reads empty. No physical-phone actions; retained codex-tile-lag-15 runner, no REA changes.
- 2026-11-30 22:55 — HTTPS200 download matches canonical hash: https://204-168-163-118.sslip.io/trackers/static/native-map-prefetch-20261130.apk. Smoothness/frame timing/new-tile arrival speed remain UNVERIFIED. Next measure actual GLSurfaceView timing and tile arrival; HWUI does not establish map FPS. Full receipts in VOLUME_TO_STORAGE_JOURNAL.md2026-11-30 22:55. No finalize/commit: no source unit changed and APK exceeds1MB.

## 2026-12-01 01:15 UTC — Smooth pan/zoom + fast tile loading (MapLibre-style), instrumented perf build (Claude)

- Loader: TileStore runs 6 tile workers in priority order (visible centre-first, then zoomed-out z-4 prefetch, then border), byte-sized cache; NativeTileClient is thread-safe and keeps a 200 MB raw-tile disk cache. Box reproduction with real tiles: 4.03 s → 0.18 s to fill 20 keys (iosmaps-perf/loadbench.py).
- Gestures: fling after swipe; 300 ms eased zoom (MapLibre default curve) for double tap and +/−.
- Renderer: opaque strokes and triangle meshes draw directly (no per-draw full-screen stencil clear/cover quad); host GL check pixel-identical; GPU cache 64.
- DEBUG trace (to strip after diagnosis): DiagLog → imelog path /imelog/iosmaps-renderer-perf.
- APK SHA256 9c71c4688c9d05101991520fca03ef9b897333119ddbee97a3b9c32e19e03c21, signer 546d86…, https://204-168-163-118.sslip.io/trackers/static/native-map-perf-20261201.apk. Gradle build passed; device run NOT done. Journal: ../docs/RENDERER_PERF_JOURNAL.md.

## 2026-12-01 01:25 UTC — Perf build 2 from the phone trace (Claude)

- Trace (OnePlus CPH2583): connection reuse already works (first requests ~220 ms, then ~25 ms); decoding was the bottleneck (avg 223 ms, max 1323 ms/tile); frame spikes 40–144 ms on new-tile uploads.
- NativeMapGeometry bulk float reads (box: s58 read 78 → 11 ms, identical output); decode skipped for tiles the camera left; workers at background priority; z-2 and z-4 prefetch; no fling after a pinch; one less JNI copy; 2 MB/frame GPU upload budget.
- APK SHA256 19b6befe3b22a982ee6ed9591940c23964ab56044b8f3b57f8d85b3c410d6123 (signer 546d86…), https://204-168-163-118.sslip.io/trackers/static/native-map-perf2-20261201.apk. Gradle build passed; device run pending.

## 2026-12-01 01:28 UTC — Perf build 3: compact indexed GPU geometry + MSAA cap (Claude)

- MapLibre-style vertex packing: 12-byte vertices (was 20) and index buffers for strokes (4 shared corners per quad instead of 6 copies). Real road tile 4.24 MB → 2.12 MB; host GL render of the real biggest road group: 0 pixels different.
- MSAA capped at 4x (was the maximum the phone offers); choice logged ("egl msaa chosen=").
- APK SHA256 7a133f53d8ed3fcbcf284d0c07736249d073739f5ee83ae409022d7698aaee29 (signer 546d86…), https://204-168-163-118.sslip.io/trackers/static/native-map-perf3-20261201.apk. Gradle build passed; device run pending.

## 2026-12-01 01:40 UTC — Perf build 4: optimised native decoder + permanent cache (Claude)

- Root cause of slow decoding: debug build compiled the native decoder at -O0. Now -O2 for the iosmaps_renderer target (box: 700-800 ms -> ~100 ms on a real tile, identical output).
- Permanent cache in filesDir: raw tiles (256 MB) + decoded GPU-ready tiles (512 MB, NMG1 format, host round trip identical); camera restored on cold start; manifest zoom levels persisted.
- Stencil draws clear only their own screen rectangle (host GL: 0 px diff). Trace adds nativeMs/javaMs split and UI-thread ms.
- APK SHA256 aad9eb2fe3de6becc673b4e894d6d8eb9ac63293b61b0f03ce3ccdf9c46ebce3 (signer 546d86…), https://204-168-163-118.sslip.io/trackers/static/native-map-perf4-20261201.apk. Device run pending.

## 2026-12-01 01:55 UTC — build 5 (native-map-perf5-20261201.apk, sha256 b5eb1dd9…)
- Failed tiles log the exception class + origin; auth rejections carry HTTP status/style/tile (was "Tile unavailable: null").
- 10 s retry back-off no longer erased when the wanted set changes.
- Closed fill contours skip the duplicate closing point (no zero-area triangle; ~10% less vertex data on a real tile).
- Tiles reach the screen before their disk-cache write; fallback tiles arriving offscreen trigger a redraw.

## 2026-12-01 02:05 UTC — build 6 (native-map-perf6-20261201.apk, sha256 7e1e6f1b…)
- New tiles are uploaded to the GPU path by path, at most ~2 MB per frame across all tiles (was a whole tile, up to 5.4 MB, in one frame).

## 2026-12-01 ~01:58 UTC — build 7 (native-map-perf7-20261201.apk, sha256 f1048805…)
- Fix: GPU upload now happens when a piece is added (inside the per-frame budget), not on its first draw; pieces first
  drawn at a later zoom no longer upload in the middle of an already-loaded tile's frame.
- Debug: one-time GPU upload benchmark (256 KB-8 MB), per-frame upload / masked / direct draw time, late-upload and
  eviction counters, build number in the log.

## 2026-12-01 02:03 UTC — build 8 (native-map-perf8-20261201.apk, sha256 64c2eb1b…)
- Phone GPU test (build 7) showed 8 MB uploads take under 1 ms, so the per-frame upload limit is now 4 ms of measured
  time instead of 2 MB of data. Log adds pieces and KB uploaded per frame.

## 2026-12-01 02:16 UTC — build 9 (native-map-perf9-20261201.apk)
- New tiles that replace visible map (zoom detail changes, fallback swaps) cross-fade in over 300 ms instead of popping.
  Drawn opaque offscreen then blended, so road casings never show through. Tiles panning in from off-screen are instant.

## 2026-12-01 ~02:30 UTC — build 11 (native-map-perf11-20261201.apk)
- Removed the tile cross-fade (builds 9-10): phone log showed up to 108 ms extra per frame while zooming.

## 2026-12-01 ~02:35 UTC — build 12 (native-map-perf12-20261201.apk)
- No flash on tile switch: while a newly chosen tile is still uploading, the tiles that were on screen there keep drawing.

## 2026-12-01 — Flyover satellite-3D slice 1 (textured mesh, host-verified)
- Added `verify_flyover_render.cpp`: standalone host-EGL verifier that renders one decoded authentic iOS-27 Apple
  Flyover tile's textured mesh (de-indexed mesh-xyz/uv + atlas RGBA) top-down to a PPM. Proves the textured-mesh GL
  pass + atlas sampling + local-metre placement before on-device/TileGpuRenderer integration.
- Verified: tile s98_z20_x188822_y411346_h0 (2543 tris) renders the real Vegas photo plate, correct orientation.
- Atlas RGBA under flyover-assets/s1/ (HEIC->RGBA via /tmp/iosmaps-claude/s1_prep.py). Status: host-verified; on-device UNVERIFIED.
- 2026-12-01 Flyover slice 2 (triangle-splat pass): verify_flyover_render.cpp now also draws splat-xyz + splat-material20
  RGBA as alpha-blended vertex-colour tris over the mesh. Verified: 1086 splats align with the mesh (green canopy on the
  tree median). Flat-shaded (per-splat size/orientation floats unused). Host-verified; on-device UNVERIFIED.
- 2026-12-01 Flyover tilt (makes 3D visible): verify_flyover_render.cpp gained a tilted perspective camera
  (perspectiveMat/lookAtMat/mul4, world up=(0,0,-1) proven from geography.py, default 40 deg elevation argv[6], depth test).
  Verified on building tile x188823_y411348_h0: the Apple building stands up, photo-textured + storefront signage + palm splats.
  Host-verified; on-device UNVERIFIED. Roof edge spiky (flat splats, later refine).
- 2026-12-01 Flyover slice 3 (multi-tile scene): build_scene.py places all 8 decoded tiles into one ENU frame via the
  reference geography.world_positions, groups mesh by atlas. New verify_flyover_scene.cpp renders the whole tilted Vegas
  block (8 atlases, 27256 tris + 14838 splats). Verified: HORSESHOE tower + Paris-LV rooftop pool, coherent block. Host-verified.
