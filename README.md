# iOS Maps Native Test

A standalone Android test app (`com.iosmaps.renderer.demo`) for trying out our iOS-style map engine on a real phone.
It runs the same native code as the main project: drawing the map and its labels, loading map images in the background, saving tiles so they don't download again, and the 3D Flyover view.

The iOS Maps behaviour it reproduces comes from the decompiled iOS Maps research in [IvanChanPing/ios-maps-research](https://github.com/IvanChanPing/ios-maps-research).

**Help decompile iOS Maps:** open that repository with your coding AI and tell it: *Read this README and follow it.* It checks the open pull requests so it doesn't repeat work already done, picks an unclaimed task, decompiles it against the reference build (24B156), and submits the evidence as a pull request. The maintainer reviews and merges accepted findings, and they are then ported into this app.

## Build

Run `./gradlew -p renderer-core/android-demo :app:assembleDebug`, or use the **Build native test APK** GitHub Actions workflow.

The Android project is in `renderer-core/android-demo`; native renderer and host checks are in `renderer-core`. Diagnostic analysis tools are in `renderer-core/tools/diagnostics`.

Diagnostic uploads are opt-in at build time. Public source has an empty destination; the workflow takes its destination from the repository Actions secret.

This repository is the destination for native test-app work. The separate `iosmaps-map` repository remains the web application.
