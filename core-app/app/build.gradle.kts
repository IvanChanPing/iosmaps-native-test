import org.jetbrains.kotlin.gradle.dsl.JvmTarget
import org.jetbrains.kotlin.gradle.tasks.KotlinCompile

// iOS Maps Core (com.iosmaps.core): Compose shell + one native library (app/src/main/cpp, libiosmapscore.so) that does the
// networking, decoding and Vulkan drawing. Installs next to the old test app (different applicationId).
plugins {
    alias(libs.plugins.android.application)
    alias(libs.plugins.kotlin.compose)
}

// Log upload: the CI secret NATIVE_TEST_DIAGNOSTIC_URL is the old app's collector address (.../iosmaps-renderer-perf); this app
// posts to the same collector under its own path (.../iosmaps-core). Empty = logcat only.
val diagBase = providers.environmentVariable("NATIVE_TEST_DIAGNOSTIC_URL").orElse("").get()
require(diagBase.isEmpty() || diagBase.matches(Regex("https://[A-Za-z0-9._:/-]+")))
val diagUrl = if (diagBase.isEmpty()) "" else diagBase.substringBeforeLast('/') + "/iosmaps-core"
val buildId = providers.environmentVariable("GITHUB_SHA").orElse("local").get().take(12)
// -PnativeAbis=arm64-v8a,x86_64 limits the C++ build to the phone + the CI emulator (each ABI builds BoringSSL and curl).
val nativeAbis = providers.gradleProperty("nativeAbis").orElse("").get().split(',').map { it.trim() }.filter { it.isNotEmpty() }
require(nativeAbis.all { it in setOf("arm64-v8a", "armeabi-v7a", "x86", "x86_64") })

android {
    namespace = "com.iosmaps.core"
    compileSdk { version = release(37) { minorApiLevel = 2 } }
    ndkVersion = "28.2.13676358"

    defaultConfig {
        applicationId = "com.iosmaps.core"
        minSdk = 31          // Android 12: public per-glyph shaping/drawing; the native engine requires Vulkan 1.1.
        targetSdk = 36
        versionCode = 1
        versionName = "0.1"
        buildConfigField("String", "DIAG_URL", "\"$diagUrl\"")
        buildConfigField("String", "BUILD_ID", "\"$buildId\"")
        // CI scenario 3 drives real pan / pinch gestures through UiAutomator (adb input has no multi-touch).
        testInstrumentationRunner = "androidx.test.runner.AndroidJUnitRunner"
        externalNativeBuild { cmake { arguments += "-DANDROID_STL=c++_static" } }
        if (nativeAbis.isNotEmpty()) ndk { abiFilters += nativeAbis }
    }
    // Native code is always optimised (CMakeLists.txt sets -O2 for Debug too; the old app measured -O0 decode at 7x slower).
    buildTypes { release { isMinifyEnabled = false } }
    buildFeatures { compose = true; buildConfig = true }
    // Purpose: let Android map packaged font data once instead of inflating separate asset buffers.
    // Invocation: APK resource packaging; Font.Builder(AssetManager, path) opens these assets on startup.
    // Contract: retain original font bytes, storing only font extensions uncompressed; no extraction/cache copy.
    // Verification: TextContractTest opens the packaged SF asset FD before boot and checks shared font sources.
    androidResources { noCompress += listOf("ttf", "otf", "ttc") }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    tasks.withType<KotlinCompile>().configureEach { compilerOptions.jvmTarget.set(JvmTarget.JVM_17) }
    externalNativeBuild { cmake { path = file("src/main/cpp/CMakeLists.txt"); version = "3.22.1" } }
}

dependencies {
    implementation(libs.androidx.activity.compose)
    implementation(platform(libs.androidx.compose.bom))
    implementation(libs.androidx.ui)
    implementation(libs.androidx.foundation)
    androidTestImplementation(libs.androidx.test.runner)
    androidTestImplementation(libs.androidx.test.ext.junit)
    androidTestImplementation(libs.androidx.test.uiautomator)
}
