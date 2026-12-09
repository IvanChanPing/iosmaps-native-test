# iOS Maps Native Test

A standalone Android test app (`com.iosmaps.renderer.demo`) that recreates iOS Maps on Android.

**Sources**
- Apple's map servers: the same map tiles iOS Maps downloads
- Decompiled iOS Maps (reference build 24B156), from [IvanChanPing/ios-maps-research](https://github.com/IvanChanPing/ios-maps-research)

**Features**
- Street map with street names, place labels and house numbers
- 3D buildings, landmarks, trees, raised bridges and ramps
- 3D lighting and shadows
- Satellite mode
- Turn-by-turn navigation with voice (real GPS or simulated)

**Help decompile iOS Maps:** open that repository with your coding AI and tell it: *Read this README and follow it.* It checks the open pull requests so it doesn't repeat work already done, picks an unclaimed task, decompiles it against the reference build (24B156), and submits the evidence as a pull request. The maintainer reviews and merges accepted findings, and they are then ported into this app.

## Build

Run `./gradlew -p renderer-core/android-demo :app:assembleDebug`, or use the **Build native test APK** GitHub Actions workflow.

The Android project is in `renderer-core/android-demo`; native renderer and host checks are in `renderer-core`. Diagnostic analysis tools are in `renderer-core/tools/diagnostics`.

Diagnostic uploads are opt-in at build time. Public source has an empty destination; the workflow takes its destination from the repository Actions secret.

This repository is the destination for native test-app work. The separate `iosmaps-map` repository remains the web application.
