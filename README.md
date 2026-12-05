# iOS Maps Native Test

An Android app that recreates the look and behaviour of iOS Maps.

The project is based on research into how iOS Maps works, documented in [ios-maps-research](https://github.com/IvanChanPing/ios-maps-research).

**Want to help?** Open the research repository with an AI coding assistant and ask: *Read this README and follow it.*

Your assistant checks existing contributions, chooses an available research task, studies that part of iOS Maps, and submits its findings for review. Accepted findings help improve this app.

## Build

Run `./gradlew -p renderer-core/android-demo :app:assembleDebug`, or use the **Build native test APK** GitHub Actions workflow.

The Android app's source is in `renderer-core/android-demo`. Map code and development checks are in `renderer-core`, and diagnostic tools are in `renderer-core/tools/diagnostics`.

Diagnostic uploads are optional and can be enabled when building the app. The public source leaves the upload destination empty; GitHub Actions reads it from a repository secret.

Native Android development happens in this repository. The web app is maintained separately in `iosmaps-map`.
