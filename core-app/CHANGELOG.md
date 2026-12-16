# iOS Maps Core (core-app/) — changelog

Fresh C++ + Compose map app (applicationId com.iosmaps.core). Branch codex/native-map-build2-vulkan. Task journal:
projects/iosmaps-core/JOURNAL.md on the build box. Times UTC.

## 2026-12-14
- 2026-12-16 04:12 — Fixed a crash while zooming and panning: the app no longer throws away its own copy of each letter after putting it on the graphics chip, because a letter could be needed again after its slot was reused (this undoes one of yesterday's memory savings, about 4.7 MB).
- 2026-12-15 18:51 — Fixed a crash in the automatic test: the threads that prepare map names now connect to Android's Java side once and stay connected, instead of connecting and disconnecting for every tile. Disconnecting while Android was recording a performance profile crashed the app.
- 2026-12-15 16:28 — While streets fade in or out (the half-second fade when zooming), road junctions should no longer turn darker than the rest of the road: where two road pieces overlap, only the top one is drawn, so the whole road fades as one sheet. Base map tiles still appear at once, and nothing changes when no fade is running.
- 2026-12-14 17:00 — Test checks updated for the memory and lettering changes: the app now writes a line for every map piece it drops from graphics memory, so the automatic map-coverage check can follow which pieces are still loaded instead of refusing any run where pieces were dropped; the lettering test now checks small capitals instead of the old plain-capitals rule.
- 2026-12-14 16:24 — Uses less memory: map pieces far from the screen are dropped (they reload from the phone's storage, not the internet), label text is kept only for the current zoom, unused text-image pages and the app's own copies of letter images are freed, the depth-stencil buffer no longer needs its own memory on phones that support that, and the app frees memory when it goes to the background.
- 2026-12-14 16:24 — Map names now use iOS's lettering: street and neighbourhood names are drawn in small capitals (as iOS does) instead of plain capitals, letter spacing follows the text size the way SF is designed for small text, and water names (lakes, rivers, reservoirs) use Apple's italic SF instead of Android's Roboto.
- 2026-12-14 13:41 — Buildings show again in low-lying areas (for example around Norfolk and Virginia Beach). Apple's data gives buildings there a ground height of exactly 0, and the app was treating that as broken data and dropping every building. Now only tiny 1 m stray fragments are dropped. Buildings already saved on the phone are rebuilt once. Android build and tour pending.
- 2026-12-14 11:37 — Detailed street markings (lanes, crosswalks, street surfaces) and buildings now fade in over half a second when they first appear as you zoom in, and fade out the same way when they go away. iOS doesn't do this; it was asked for. Android build and tour pending.
- 2026-12-14 11:37 — The map sends fewer drawing commands per frame: it no longer repeats a setting the graphics chip already has. On the test emulator each command cost a memory allocation in its driver. Android build and tour pending.
- 2026-12-14 05:16 — Less memory held at startup, done the iOS way: the place-icon sheet and the road-shield pictures now stay compressed (about 2.3 MB) instead of being fully unpacked (about 22 MB), and each icon or shield is unpacked only the first time it is drawn, as iOS does with its icon pack. A new check makes sure every icon and shield comes out exactly as before. Android build and tour pending.
- 2026-12-14 04:11 — Place names now get their iOS look for real: the app loads places from Apple's newer place tiles (the ones iOS uses), which carry each place's kind and popularity. With them, place names match the iOS map styles, so the icon-coloured names and two-line wrapping from the previous change finally apply (before, no place name matched any style and all stayed grey on one line). Android build and tour pending.
- 2026-12-14 03:18 — POI names now look like iOS: each place name takes its ink from its icon (orange for food, blue for transit and so on, darkened the way iOS does), street and neighbourhood names are in capitals where the iOS map style says so, and long place names wrap onto two balanced lines ("230 Fifth / Rooftop Bar"). Android build and tour pending.
- 2026-12-14 02:39 — Less memory churn while the map loads, done the iOS way. Map text is now drawn into the same reused buffers every time (like iOS does) instead of fresh ones per letter, using the iOS distance method for letter edges, and roof shapes reuse one memory pool per worker. The last profile showed about 14 GB of throwaway allocations per tour, mostly from these two. Android build and memory re-profile pending.

## 2026-12-13
- 2026-12-13 21:35 — Map tiles now appear at once, the way iOS does it (iOS has no timed tile fade; names, icons and buildings keep their own fades). The full-screen fade copy is gone: up to 22.5 MB of graphics memory and an extra drawing pass while tiles faded. CI now fails if a timed tile fade comes back. Android build and tour pending.
- 2026-12-13 20:51 — Source candidate prepares font variants only for demanded zoom rows while sharing visited shapes, reuses ranked label candidates/interpolation storage, batches compatible name/icon ranges across units without reordering, refines building culling, and shares identical draw/bounds/grid payloads across four retained zoom keys. Actual captured-building host verifier passed41,184cases; candidate visits19,859,040->630,720 and tested draw payload466,752->116,688bytes. Canonical CI includes this real-source check. Android build/UI/phone timing comparison pending; no new APK.

## 2026-12-12
- 2026-12-12 21:12 UTC — Replace repeated road-prefix scans with cumulative-distance upper_bound; preserve exact road layout across6825cases including42captured paths. Long-road host stress262141us to31281.9us; existing content checks pass. Host results only; Android/phone execution awaits build authorization, Build45 unchanged.

## 2026-12-11
- 2026-12-11 23:42 UTC — Source candidate replaces retained word pixels with API31+ real glyph/font identity, bounded frame LRU, fence-safe atlas retirement and pinned EDTAA3 RG8 coverage/SDF; API29-30 keeps bounded MeasuredText whole-run compatibility. Preserve artwork/fonts and minSdk29; compilation and runtime acceptance await owner relay Actions.
- 2026-12-11 23:42 UTC — Review3/5/6 move asset hashes to CI, parse appearance JSON once and apply case inside shared producer shaping. Source-only parsing/size/whitespace checks passed; no new compiled artifact or release.
- 2026-12-11 23:42 UTC — Correct requested-family fallback readiness/drawing to manifest source availability after build34 CI48888732253 failed only gesture coverage; preserve original thresholds. Build34 tour107/352 identities and0still drops are historical results; the corrected glyph/coverage candidate is not runtime-accepted.
- 2026-12-11 22:07 UTC — Source candidate replaces translated label owners with fresh spec-driven shared RG8 text, process word cache and core-load font/asset boot; compilation/render acceptance awaits owner relay and Actions.
- 2026-12-11 22:07 UTC — Integrate original Apple POI/category artwork and shield backgrounds with separate RG8 route captions; retain890shield IDs/761unique crops and explicit unavailable variants, without a worldwide/pixel parity claim.
- 2026-12-11 22:07 UTC — Preserve libtess2 Include paths for CMake and host CI compilation after run48865648673 stopped before APK/tour; no new compiled or runtime result claimed.
- 2026-12-11 20:07 UTC — Candidate after fd9215b: present complete place layers together, retain GPU tiles through Surface recreation, and measure visible-demand waits through actual presentation.
- 2026-12-11 20:07 UTC — Add a remembered Kotlin “Lanes & crosswalks” switch that changes draw visibility immediately; port app text helpers to Kotlin and correct road-name visibility and per-building raster bounds.
- 2026-12-11 20:07 UTC — Add source73 compact3D roofs, courtyard walls and upper tiers with a remembered3D view control; reuse libtess2 and meshoptimizer, keeping flat and solid geometry in one cached tile buffer.
- 2026-12-11 20:07 UTC — Extend Actions with real option/recreation/3D captures and submitted-content gates; correct valid-empty buffers, asynchronous offline setup and stale gesture nodes. Candidate awaits compilation and tour acceptance; CI32 failed runtime checks after publishing build32.
- 2026-12-11 17:28 UTC — Candidate retains source road/place labels, text/locales/attributes/rank/minimum zoom with shared compact paths and atomic cache persistence; adds source/CI fixtures and corrects the tour's scroll-event wait while preserving the exact physical gestures, phases, still checks and thresholds. Adds bounded native wall-stage timing through the existing uploader. Candidate awaits Actions; visible label drawing and2D/3D buildings remain unfinished. The preceding build30 CI failed at the900s tour timeout; no new candidate release or green CI is claimed.

## 2026-12-10
- 2026-12-10 22:13 UTC — CI now reaches exact tour zooms and distinguishes new Apple tile generations from unnecessary same-version downloads; Home/resume also checks built-tile reuse.
- 2026-12-10 21:38 UTC — CI now measures long map sessions and keeps all scenario results even when one fails.
- 21:30 — Each map tile is now built once and kept: it is stored on the phone in a compact form, about a third of the
  previous size, so coming back to an area or zooming back out shows it again straight from storage, with no new download
  and no rebuild. Zooming no longer rebuilds tiles (only their colours and widths are recomputed, in the background), and a
  tile stays on screen until its replacement is ready. Fixed: while the map was held still, a newly arrived tile in one
  corner could make the tiles covering the other corners disappear. Loading from storage no longer waits behind downloads.
  The app now also reports, once a second, how many tiles were dropped from the screen, blank areas, memory, CPU and phone
  temperature status, so problems can be found from its log.
- 20:40 — Fixed a bug that could crash the app while you move or zoom the map quickly (the list of tiles waiting to load could be read past its end once some of them were no longer needed).
- 20:05 — If the app closes unexpectedly, the next time you open it it quietly sends the crash report to the developer, so crashes can be found and fixed without you doing anything. CI now also hammers the map with fast pinches and flings to catch crashes before a build reaches you. The app's log is also much smaller (repeated lines are now counted instead of sent one by one).
- 19:30 — Every new build of the new app now shows up on the GitHub Releases page as its own download ("iOS Maps Core (new app) build N"), next to the old test app's releases.
- 19:40 — Slice 3a: the map moves. Drag with one finger to pan and pinch with two to zoom; the app works out which
  Apple tiles cover the screen (Apple's own tile size, zoom and coverage rules), fetches them on three background
  workers, and draws every visible tile, showing a nearby bigger or smaller tile until the right one arrives. Frame
  times are logged once a second. CI now runs a real pan and pinch on the emulator and checks the camera, the new tiles
  and the frame-time lines. Not yet: rotation, tilt, fling, fractional style zoom, prefetching.
- 18:25 — CI times stylesheet parsing and scene building for the previous (a71475c) and current style/scene code on the same runner, to tell a real slowdown from a slow emulator.
- 17:58 — Astra stage review #3 fixes for slice 2: see-through roads and borders no longer get darker where their
  segments overlap (each one is masked first, then coloured once); separate areas are no longer merged into one fill, so
  overlapping areas keep their own holes and transparency; Apple's client attributes replace the tile's own values
  instead of being added twice; a road with no extra casing width still gets its casing; a new manifest that names a
  different stylesheet loads that stylesheet; the stylesheet reader now has size and work limits so a broken file is
  rejected instead of exhausting memory. CI now runs a small hand-built stylesheet through the real style and scene code
  and checks every built scene's style log separately.
- 18:10 — Slice 2: the map takes its look from Apple's own stylesheet. The app downloads the stylesheet the manifest names
  (SHA-1 checked), matches every area and road to Apple's style for it, and draws Apple's fill colours, road casing and widths
  in Apple's order. Roads now come from Apple's road tiles (style 20). Still flat, one tile, no camera yet.
- 17:20 — Astra stage review #2 fixes: decoded vertices are freed once on the GPU (only the raw tile bytes are kept; a new
  screen surface rebuilds them); repeated server refusals fetch a fresh manifest and token instead of retrying forever;
  curve expansion has a point budget; a broken first base-tileset record is an error; upload time, buffer count, memory kept
  after upload and time to the tile's first frame are logged and checked in CI; the CI tile check must compare every tile.
- 17:00 — Network requests now ask for and decode gzip: an Apple map server sent a tile compressed without being asked
  (CI run 48589646118), which the app could not have read. The CI tile check decodes the same way and counts such responses.
- 16:30 — Slice 1's copied files rewritten fresh (user rule: old app = facts only, never code). `engine/apple_client|crypto|url`
  and `native_tile` removed; `apple_tiles.cpp` (manifest -> base tileset, auth, tile request; BoringSSL for SHA-512/HMAC/Base64)
  and `vertex_pool.cpp` (tag-20 vertex chapter + Apple's curve flattening) written from the journal's FACTS SPEC. Dropped
  because no slice uses them yet: satellite signing, per-style server pause, disk-cache naming, Java URL/UTF-8 parity.
  New CI step "Check the fresh tile code against the facts and slice 1": Python rebuilds the request from the facts and
  compares; the new decoder must match slice 1's copy (ceeb5a3, fetched only inside the check) byte for byte on 9 real
  Apple tiles (styles 1 and 20) and on a synthetic curve tile (no real tile carries curves today).
- 15:52 bc1387f — CI also runs when `.github/scripts/core_*.py` changes.
- 15:40 ceeb5a3 / 5cd0a78 — single admission gate for network retries (resumed + ordered seq in the log); CI recovery
  scenario (Airplane mode via Settings UI, screen off, back to app); wait for first-boot setup before pressing Home.
- 15:29 d6c62d4 — retries only while the activity is resumed (onResume/onPause).
- 15:26 18f9d17 / 9f0e61a — transient failures retried until they succeed (back-off 1,2,4,8,15 s, woken by network
  changes); typed retryable curl errors.
- 15:10 62f91c8 — CI acceptance check from the app's own log (tile frame before and after resume, no errors).
- 15:05 a2d7041..b16e57a — slice 1: one Apple tile (14/4823/6158) fetched with libcurl/BoringSSL, decoded, drawn with Vulkan
  in a Compose SurfaceView; logs auto-upload to the box.

- 2026-12-11 18:17 UTC — Candidate draws road names and place labels using the maintained Android text platform and reused Apple-specific appearance, road-chain and collision helpers. Shared bounded text storage keeps shaping off the UI thread; new Actions compilation and rendered acceptance are pending.
- 2026-12-11 18:17 UTC — Candidate adds Apple2D building roofs and outlines from existing topology, preserving courtyard holes with compact geometry and independent source/cache coverage. Prior build31 passed CI; these candidate changes are not a released or rendered result.

## 2026-12-12
- 2026-12-12 00:35 UTC — Source candidate raises minSdk to31, removes29–30 compatibility and managed whole-run text, and keeps one glyph/colour path with typed thermal release. Existing assets, fonts, signing and workflow remain unchanged.
- 2026-12-12 00:35 UTC — Source candidate adds SurfaceHolder.Callback2 redraw tickets completed only by subsequent current-generation native presentation; supersession, detach and errors release waits. Add four immediate physical-toggle captures and original-pixel acceptance rejecting more than99% black, retaining moving/recreation/still coverage and actual build35 bad-PNG provenance.15source owners parsed and diff checks passed; compilation and rendered correction await owner relay Actions. Prior build35 passed CI but contains two black recreation captures; no new APK or release is claimed.

- 2026-12-12 01:23 UTC — Build36/9e6103c attempt2 compiled production/instrumentation and passed every CI step with unchanged Compose2.4.0 and minSdk31; actual3D moving PNG remains flat RGB48, so green CI is not visual closure. Prepare attach-scoped window pre-draw ordering after Android transparent-region update, stale-generation guards and background framework completion; retain2D footprints when oblique tiles lack solid chunks. Add any-colour>99% flat-frame acceptance for all toggle/moving/still dense-street controls and original build36 grey-PNG provenance, preserving black regressions/full tour. Six source owners parse clean; current correction compilation/rendered acceptance await owner relay Actions. No new candidate APK, dependency/version/SDK/font/asset/workflow/manifest change, local build/test/install, commit/push or finalize.

- 2026-12-12 02:40 UTC — Source candidate adds joint tile-family fades over the existing map in both zoom directions; current compile/render acceptance awaits relay Actions.
- 2026-12-12 02:40 UTC — Source candidate adds unit name/icon/shield show/hide fades with retained geometry; current fade/runtime acceptance awaits relay Actions.
- 2026-12-12 02:40 UTC — Source candidate gives POIs their own matched styles instead of city sizing; the full typography request remains partial.
- 2026-12-12 02:40 UTC — Source candidate uses source halo widths beneath label fill in physical pixels; current compile/render acceptance is pending.
- 2026-12-12 02:40 UTC — Source candidate corrects Android compact/heavy/black system-face mapping; noSF fonts added and case/tracking remain unresolved.

- 2026-12-12 03:12 UTC — Snap completed label fades to their native progress endpoints so later reversals start from the completed state.
- 2026-12-12 03:12 UTC — Apply Apple's published SF Pro tracking by source point size using Android system fonts and shared glyph images.
- 2026-12-12 03:12 UTC — Preserve source-authored U+001E caption paragraphs through shaping and rendering.
- 2026-12-12 03:12 UTC — Correct the fade reversal fixture and add source-byte-checked caption-order and locale-break policies; automatic caption placement and wrapping remain in progress.

- 2026-12-12 03:57 UTC — Source candidate gates the first Activity/recreation frame before asynchronous preferences, releasing through the existing map/UI-ready callback so map and controls can appear together; compilation and rendered correction await owner relay Actions.
- 2026-12-12 03:57 UTC — Reporter accepts existing fade/appearance receipts for the exact tour PID by correcting the string/integer boundary; native tag and all acceptance gates remain unchanged.
- 2026-12-12 03:57 UTC — Add a main-entry integration fixture covering the PID/tag boundary and missing receipts; source syntax/whitespace checks passed, fixture execution awaits Actions. Existing CI39 release core-48923856099-1-f5be1fb remains the only artifact.

- 2026-12-12 04:48 UTC — Source candidate groups adjacent same-material label quads into indexed draws within each label, preserving geometry, painter order and fades; adds actual command counters and ordered equivalence fixtures.
- 2026-12-12 04:48 UTC — Compilation and full-tour budget acceptance await owner Actions; existing thresholds, TourTest and 900s deadline remain unchanged. No new FPS or completed deadline correction claimed.

- 2026-12-12 12:11 UTC — Source candidate adds four correlated renderer stage timings from the same worst-record frame through the existing bounded automatic uploader. Source parse/interval/whitespace checks pass; compilation, APK and runtime delivery are unperformed, and zoom-lag correction remains incomplete. Scoped finalization withheld because the launcher requires root-filesystem writes and local merge.

- 2026-12-12 12:15 UTC — Renderer timing source committed as 5f6613de31f3823d7008780ff85a5c18611512ff through supported scoped finalize with mounted storage and local merge disabled; supersedes the earlier withheld-finalization note. Only two renderer source paths committed; existing dirty changelog remains outside that commit. No build or runtime result claimed.

- 2026-12-12 12:26 UTC — Build42 released from renderer timing commit5f6613de31f3823d7008780ff85a5c18611512ff in Actions48973046191: build, native host checks and publication passed; full emulator suite still in progress at12:26. Release core-48973046191-1-5f6613d APK downloaded and signature-checked by parent; SHA256 2f5d095449585b0f3c9bbc04ac2db05e47b2d6c83e668a742581ab7625f74df8,37991932 bytes; canonical top-level copy byte-identical. Automatic correlated timing delivery observed from emulator only. Phone pinch/zoom performance untested; lag correction incomplete. Generated APK is not committed because it exceeds user1MB generated-data limit.

- 2026-12-12 13:07 UTC — Geographic label source correction committed as59afb23a7bbfa61657e477976bf418e4e6379888: retain matched style sizes/colours and attributes, with Android appearance cases4961/6632 added. Parent source parsing, asset fixture and whitespace checks passed; Android compile/tests and rendered correction unperformed. Road clarification and lag optimization remain incomplete. Bookkeeping finalize unexpectedly included preexisting dirty changelog because edited-list creation failed; no push.

- 2026-12-12 13:17 UTC — Source candidate separates detailed land cover from the road pass and draws it before footprints/roads within each fade cohort, preventing green cover from painting over roads in the exact style58 tile17/38676/49274 host regression. Regression failed before and passed at style zoom16–19 after correction; existing detail suite, C++ parsing, YAML/source-order and whitespace checks passed. Host-only compilation; Android build and phone zoom-transition acceptance pending authorization. Lag optimization remains incomplete.

- 2026-12-12 13:20 UTC — Source candidate positions POI captions from the existing visible-badge diameter instead of shadow-padded bitmap width, preserving the3pt gap, original shadow and shield handling. Parent source parsing,365 actual icon metrics across five densities and whitespace checks passed; Android build and phone-rendered correction await authorization. Lag optimization remains incomplete.

- 2026-12-12 13:33 UTC — Build43 released from44187e08f076d79194fd1bf304c8dd7633687e36 with geographic text sizing, land-cover road occlusion and icon-caption gap corrections. Actions48979392537 passed native host checks including --road-cover, APK build, publication and KVM; full emulator suite and phone appearance/acceptance remain pending. Release core-48979392537-1-44187e0 APK is37992316 bytes; parent verified SHA25628a1a1db86abad401884cc9509fe58a41d64aa3df8aaddb1198964509689321c, fixed signing certificate and canonical top-level byte equality. Build43 evidence retained at /mnt/HC_Volume_105518598/tmp/core-build43-20261212/; generated APK is not committed under user1MB limit. Original lag optimization remains incomplete.

- 2026-12-12 13:46 UTC — Source candidate uses retained raw SF UI variable font axes for upright default map labels instead of Android substitute horizontal scaling; other named/italic/rounded routes remain unchanged. Axis probe/source parsing passed; Android TextRunShaper width60/weight600 regression and rendered acceptance await authorized Actions build. Raw source asset SHA256 c90833e656f07657d970145962608d3f96d8ac69287ca536daab17f38d614e00,7872452bytes; no new APK or full iOS fidelity claim.
- 2026-12-12 13:46 UTC — Source candidate replaces repeated4096-slot label-quad scans with a fixed16KiB lowest-free-slot min-heap. Host regression passed20000 transitions with exact slot-index parity plus existing glyph/SDF suite under -Wall -Wextra -Werror. Phone frame gain unmeasured; original lag correction and map recording cost remain incomplete. Android build/runtime acceptance pending authorization.

- 2026-12-12 14:11 — Building visibility uses the iOS4x4 spatial selection before detailed batch preparation; exact visible order passed3072 real-tile cases and3072 synthetic cases. Source grid/header/renderer/content_check changed. No Android/APK build or phone speedup measured.

- 2026-12-12 16:14 UTC — Build44 APK delivered from e1ad801f00e1afe574abb230ce14e11af4b6d637 (grid ad517792971146821d2c526711062db590c3103a; font48c80f2a2c7b299407c803b1572d2b4a303c5f5b; heap e1ad801). Actions48995378602 attempt1 passed native/host checks, APK build, publication and KVM; full emulator outcome and phone visual/smoothness acceptance remain pending. Parent verified public HTTP200,41790299bytes, SHA256 db7c02263506ae0ac50cddc840a9adf7bcc598525fc6ff80fc5c08b2ea56f2fa, CI/GitHub digest equality, fixed signer, bundled SFUI.ttf source hash and both native ABIs; canonical top-level APK byte-identical. Release: https://github.com/IvanChanPing/iosmaps-native-test/releases/download/core-48995378602-1-e1ad801/iosmaps-core-debug.apk . Evidence: /mnt/HC_Volume_105518598/tmp/core-font-grid-build-20261212. Original lag correction remains incomplete; no local Android compile or TextContractTest/tour success claim. Generated APK excluded under1MB limit; this delivery entry is pending on-box only, without another source commit/build trigger.

- 2026-12-12 16:25 UTC — Build44 failed user loading acceptance. Source correction stores ttf/otf/ttc assets uncompressed, derives exact upright axis variants from one base Font and reuses resolved weight/width faces, preserving fallback and other font routes. Packaged font-FD and shared-source/axis/advance assertions added to existing Android contract; startup exception stack uses existing bounded automatic logging then rethrows. Parent Kotlin/KTS parsers and diff checks pass (exec1fcb3c), full diff/owner review completed (exec88fcf8); Android compilation, font tests and startup recovery await authorized Actions. No phone loading or smoothness correction accepted yet.

- 2026-12-12 16:58 UTC — Build45 verified loading recovery from source36144b9cf49c63368288b76e6dc23191dc610b27: Build44 emulator stack proved Font.Builder.createBuffer allocation OOM at192MiB heap; shared mapped Font clones and12uncompressed font assets remove that accepted regression. Actions48997520191 passed native/platform checks, Android font contract OK(1test), and all four actual UI scenarios; parent inspected map captures. Public APK46091803bytes, SHA25625bc42b1108bf1ca91191c1b5234a3e3845e55f3631110f4ed591404e620ea57, fixed signature and canonical top-level byte equality verified. Release: https://github.com/IvanChanPing/iosmaps-native-test/releases/download/core-48997520191-1-36144b9/iosmaps-core-debug.apk . Evidence: /mnt/HC_Volume_105518598/tmp/core-font-load-20261212 . Phone CPH2583 loading/smoothness awaits ordinary use and automatic uploads; no phone FPS/full iOS pixel-parity claim. Generated APK excluded under1MB limit; no new build/push or administrative commit in this bookkeeping pass.

- 2026-12-12 18:30 UTC — Reuse five label placement scratch vectors within each layout in core-app/app/src/main/cpp/label_gpu.cpp, clearing before each candidate and releasing at layout exit. Parent parser signatures and diff check pass; host glyph suite passes20000slot transitions/9692830reference visits and glyph policy/SDF checks. Helpers do not execute full Vulkan prepare; Android compilation, UI acceptance and phone performance remain pending. Build45 delivered APK unchanged; overall phone smoothness ACTIVE / INCOMPLETE.

- 2026-12-13 01:34 UTC — Build46 acceptance and APK delivery from0d338617d197151cdd2333be4c2c8af2adb08e72: Actions49048977673 all steps success (27m41s); TextContractTest OK(1 test,0.651s), TourTest OK(1 test,766.413s), all4actual UI scenarios and startup/recovery/gestures/cache checks success. Parent inspected rendered map captures. Public HTTP200/46092187bytes/SHA256 c958700e0cf4fc2593ea53e83624abeca00fd6053faaf968416418024aac8ece, release checksum/asset digest, fixed signer,12uncompressed fonts/both ABIs and canonical top-level equality passed. Release: https://github.com/IvanChanPing/iosmaps-native-test/releases/download/core-49048977673-1-0d33861/iosmaps-core-debug.apk . Evidence: /mnt/HC_Volume_105518598/tmp/core-build46-20261213 . Host6825exact road cases passed; host stress figures are not phone measurements. CPH2583 loading/smoothness awaits ordinary use and automatic uploads; overall phone smoothness INCOMPLETE. No source code change; generated APK excluded under1MB Git limit.
