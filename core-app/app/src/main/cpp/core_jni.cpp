// core_jni.cpp — JNI entry points of NativeCore.kt (iOS Maps Core). Thin: converts arguments and calls core.hpp.
#include "core.hpp"
#include "diag.hpp"
#include "text_engine.hpp"
#include <android/asset_manager_jni.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <string>

namespace {
std::string text(JNIEnv* env, jstring s) {
    if (!s) return {};
    const char* chars = env->GetStringUTFChars(s, nullptr);
    std::string out = chars ? chars : "";
    if (chars) env->ReleaseStringUTFChars(s, chars);
    return out;
}
jobject assetsRef = nullptr;   // keeps the Java AssetManager alive for AAssetManager use (process lifetime)
}  // namespace

extern "C" JNIEXPORT void JNICALL Java_com_iosmaps_core_NativeCore_start(JNIEnv* env, jobject, jobject assets, jstring device,
                                                                          jstring diagUrl, jstring buildId, jstring tileCacheDir) {
    if (!assetsRef) assetsRef = env->NewGlobalRef(assets);
    // Purpose: retain platform text Class/AssetManager once, without an Activity or UI-thread shaping.
    // Invocation: start; workers perform every later platform call. Verification: Actions JNI startup/text counts.
    iosmaps::core::start(AAssetManager_fromJava(env, assetsRef), text(env, device), text(env, diagUrl), text(env, buildId),
                         text(env, tileCacheDir),[env]{iosmaps::core::initTextBridge(env,assetsRef);});
}

extern "C" JNIEXPORT void JNICALL Java_com_iosmaps_core_NativeCore_surface(JNIEnv* env, jobject, jobject surface, jint width, jint height) {
    ANativeWindow* window = ANativeWindow_fromSurface(env, surface);
    if (window) iosmaps::core::surface(window, width, height);
}

extern "C" JNIEXPORT void JNICALL Java_com_iosmaps_core_NativeCore_surfaceGone(JNIEnv*, jobject) { iosmaps::core::surfaceGone(); }

// Purpose: Callback2 scalar ticket bridge. Invocation: UI request then background wait; no JNI objects retained.
// Contract: retirement releases waits; Verification: Actions immediate toggle/recreation pixel gate.
extern "C" JNIEXPORT jlong JNICALL Java_com_iosmaps_core_NativeCore_requestSurfaceRedraw(JNIEnv*, jobject) {
    return static_cast<jlong>(iosmaps::core::requestSurfaceRedraw());
}
extern "C" JNIEXPORT void JNICALL Java_com_iosmaps_core_NativeCore_awaitSurfaceRedraw(JNIEnv*, jobject, jlong ticket) {
    iosmaps::core::awaitSurfaceRedraw(static_cast<std::uint64_t>(ticket));
}

extern "C" JNIEXPORT void JNICALL Java_com_iosmaps_core_NativeCore_networkChanged(JNIEnv*, jobject) {
    iosmaps::core::networkChanged();
}

// Purpose: Android onTrimMemory level -> core (memory list item 2). Contract: records the level only; render thread frees.
extern "C" JNIEXPORT void JNICALL Java_com_iosmaps_core_NativeCore_trimMemory(JNIEnv*, jobject, jint level) {
    iosmaps::core::trimMemory(level);
}

extern "C" JNIEXPORT void JNICALL Java_com_iosmaps_core_NativeCore_setResumed(JNIEnv*, jobject, jboolean resumed) {
    iosmaps::core::setResumed(resumed == JNI_TRUE);
}

// Purpose: pass the UI-owned preference without raster, cache or network work on this caller.
// Invocation: NativeCore.setMarkingsVisible. Contract: boolean only; Verification: Actions switch UI and native log.
extern "C" JNIEXPORT void JNICALL Java_com_iosmaps_core_NativeCore_setMarkingsVisible(JNIEnv*, jobject, jboolean visible) {
    iosmaps::core::setMarkingsVisible(visible == JNI_TRUE);
}
// Same short UI boundary as the markings option; camera owns synchronization and pointer re-anchoring.
extern "C" JNIEXPORT void JNICALL Java_com_iosmaps_core_NativeCore_setOblique(JNIEnv*, jobject, jboolean enabled) {
    iosmaps::core::setOblique(enabled == JNI_TRUE);
}

// touch(action, ids, xs, ys): equal-length arrays (checked; at most 10 pointers used).
extern "C" JNIEXPORT void JNICALL Java_com_iosmaps_core_NativeCore_touch(JNIEnv* env, jobject, jint action, jintArray ids,
                                                                          jfloatArray xs, jfloatArray ys) {
    const jsize n = env->GetArrayLength(ids);
    if (n != env->GetArrayLength(xs) || n != env->GetArrayLength(ys)) return;
    jint id[10]; jfloat x[10], y[10];
    const jsize count = n < 10 ? n : 10;
    env->GetIntArrayRegion(ids, 0, count, id);
    env->GetFloatArrayRegion(xs, 0, count, x);
    env->GetFloatArrayRegion(ys, 0, count, y);
    iosmaps::core::touch(action, count, id, x, y);
}

// log(line): one line into the uploaded log (crash reports read by MainActivity on the next launch).
extern "C" JNIEXPORT void JNICALL Java_com_iosmaps_core_NativeCore_log(JNIEnv* env, jobject, jstring line) {
    iosmaps::core::diag::log("%s", text(env, line).c_str());
}

extern "C" JNIEXPORT jstring JNICALL Java_com_iosmaps_core_NativeCore_status(JNIEnv* env, jobject) {
    return env->NewStringUTF(iosmaps::core::status().c_str());
}

// Purpose: bridge native status notifications to the process-owned Kotlin observer, never the main thread.
// Invocation: NativeCore.observeStatus. Contract: convert previous text before waiting; no retained JNI local references
// cross threads and no Activity is captured. Verification: Actions Kotlin/native linkage plus foreground/resume scenarios.
extern "C" JNIEXPORT jstring JNICALL Java_com_iosmaps_core_NativeCore_awaitStatus(JNIEnv* env, jobject, jstring previous) {
    const auto value = iosmaps::core::awaitStatus(text(env, previous));
    return env->NewStringUTF(value.c_str());
}
