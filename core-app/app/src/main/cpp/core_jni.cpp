// core_jni.cpp — JNI entry points of NativeCore.kt (iOS Maps Core). Thin: converts arguments and calls core.hpp.
#include "core.hpp"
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
                                                                          jstring diagUrl, jstring buildId) {
    if (!assetsRef) assetsRef = env->NewGlobalRef(assets);
    iosmaps::core::start(AAssetManager_fromJava(env, assetsRef), text(env, device), text(env, diagUrl), text(env, buildId));
}

extern "C" JNIEXPORT void JNICALL Java_com_iosmaps_core_NativeCore_surface(JNIEnv* env, jobject, jobject surface, jint width, jint height) {
    ANativeWindow* window = ANativeWindow_fromSurface(env, surface);
    if (window) iosmaps::core::surface(window, width, height);
}

extern "C" JNIEXPORT void JNICALL Java_com_iosmaps_core_NativeCore_surfaceGone(JNIEnv*, jobject) { iosmaps::core::surfaceGone(); }

extern "C" JNIEXPORT void JNICALL Java_com_iosmaps_core_NativeCore_networkChanged(JNIEnv*, jobject) {
    iosmaps::core::networkChanged();
}

extern "C" JNIEXPORT void JNICALL Java_com_iosmaps_core_NativeCore_setResumed(JNIEnv*, jobject, jboolean resumed) {
    iosmaps::core::setResumed(resumed == JNI_TRUE);
}

extern "C" JNIEXPORT jstring JNICALL Java_com_iosmaps_core_NativeCore_status(JNIEnv* env, jobject) {
    return env->NewStringUTF(iosmaps::core::status().c_str());
}
