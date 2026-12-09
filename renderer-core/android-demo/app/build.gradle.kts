plugins { id("com.android.application") }

// Private diagnostic builds inject the destination; public builds retain an empty default.
val diagnosticUrl = providers.environmentVariable("NATIVE_TEST_DIAGNOSTIC_URL").orElse("").get()
require(diagnosticUrl.isEmpty() || diagnosticUrl.matches(Regex("https://[A-Za-z0-9._:/-]+/iosmaps-renderer-perf")))
val diagnosticBuildId = providers.environmentVariable("GITHUB_SHA").orElse("local").get().take(40)
// Nav voice relay token (GitHub secret NAV_TTS_TOKEN); empty = Google voice only. The Gemini key itself stays on the box.
val navTtsToken = providers.environmentVariable("NAV_TTS_TOKEN").orElse("").get()
require(navTtsToken.matches(Regex("[0-9a-f]*")))
// Purpose: pair optional validation enablement with the manual CI artifact input.
// Invocation: NATIVE_TEST_VK_VALIDATION=true only in the opt-in workflow. Contract:
// false by default; exact booleans only. Debug UI/native gates still exclude release use.
// Verification: workflow/env/static checks; final APK checks run in the existing CI stage.
val vkValidation = providers.environmentVariable("NATIVE_TEST_VK_VALIDATION").orElse("false").get()
require(vkValidation == "true" || vkValidation == "false")
// CI speed (user 2026-12-10: "APK should build on GitHub faster"): -PnativeAbis=arm64-v8a compiles the C++ engine for one CPU
// type instead of four. Android NDK docs: Gradle builds every non-deprecated ABI unless abiFilters is set; React Native's CI
// uses the same Gradle-property -> abiFilters pattern. Unset = all ABIs, exactly as before.
val nativeAbis = providers.gradleProperty("nativeAbis").orElse("").get().split(',').map { it.trim() }.filter { it.isNotEmpty() }
require(nativeAbis.all { it in setOf("arm64-v8a", "armeabi-v7a", "x86", "x86_64") })

android {
    namespace = "com.iosmaps.renderer.demo"
    compileSdk = 37 // OkHttp 5.5.1 (live Flyover) requires compiling against 37 (AAR metadata); targetSdk unchanged
    defaultConfig {
        applicationId = "com.iosmaps.renderer.demo"
        minSdk = 26
        targetSdk = 36
        versionCode = 3
        versionName = "0.1.2-diagnostics"
        buildConfigField("String", "DIAGNOSTIC_URL", "\"$diagnosticUrl\"")
        buildConfigField("String", "DIAGNOSTIC_BUILD_ID", "\"$diagnosticBuildId\"")
        buildConfigField("String", "NAV_TTS_TOKEN", "\"$navTtsToken\"")
        buildConfigField("boolean", "VULKAN_VALIDATION", vkValidation)
        externalNativeBuild { cmake { cppFlags += "-std=c++17" } }
        if (nativeAbis.isNotEmpty()) ndk { abiFilters += nativeAbis }
    }
    buildFeatures { buildConfig = true }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    externalNativeBuild { cmake { path = file("../../CMakeLists.txt") } }
}

dependencies {
    implementation("com.google.protobuf:protobuf-javalite:3.22.3")
    implementation("androidx.profileinstaller:profileinstaller:1.4.1") // installs src/main/baseline-prof.txt on a sideloaded APK (developer.android.com/baselineprofiles)
    implementation("ch.acra:acra-http:5.14.2")
    // Live iOS Flyover (Claude 5zer 2026-12-02), same versions as the iOSMapsREA app: Apple tiles over HTTP/2 (OkHttp)
    // and the LZMA height index (xz-java) used by com.iosmaps.rea.flyover.AppleFlyoverSource / R3dCodec.
    implementation("com.squareup.okhttp3:okhttp:5.5.1")
    implementation("org.tukaani:xz:1.10")
    // Test probe (2026-12-05): asks whether the on-phone Gemini voice (ML Kit GenAI TTS, alpha) is available. Small library;
    // the voice model itself lives in Google's Speech Recognition & Synthesis app, not in this APK.
    implementation("com.google.mlkit:genai-text-to-speech:1.0.0-alpha1")
}
