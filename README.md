# iOS Maps Native Test

Standalone Android native map test application (`com.iosmaps.renderer.demo`).
The application uses the existing native renderer, label atlas and raster worker, tile cache, and Flyover implementation.

## Build

Run `./gradlew -p renderer-core/android-demo :app:assembleDebug`, or use the **Build native test APK** GitHub Actions workflow.

The Android project is in `renderer-core/android-demo`; native renderer and host checks are in `renderer-core`. Diagnostic analysis tools are in `renderer-core/tools/diagnostics`.

Diagnostic uploads are opt-in at build time. Public source has an empty destination; the workflow takes its destination from the repository Actions secret.

This repository is the destination for native test-app work. The separate `iosmaps-map` repository remains the web application.
