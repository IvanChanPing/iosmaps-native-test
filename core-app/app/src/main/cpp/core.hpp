#pragma once
// core — iOS Maps Core engine: manifest/network/local workers prepare immutable tiles; the render thread owns Vulkan.
// Purpose: JNI lifecycle, input and status boundary. Invocation: NativeCore.kt.
// Contract: surfaceGone waits for actual surface release as Android requires (no overall timeout); awaitStatus blocks
// only the process-owned background observer. UI input/lifecycle calls do not perform network/decode work.
// Verification: Actions host, surface recovery and gesture/tour checks.
#include <android/asset_manager.h>
#include <android/native_window.h>
#include <string>

namespace iosmaps::core {
// tileCacheDir: folder for built tiles (2026-12-10 build-once disk cache, created if missing); empty = no disk cache.
void start(AAssetManager* assets, const std::string& device, const std::string& diagUrl, const std::string& buildId,
           const std::string& tileCacheDir);
void surface(ANativeWindow* window, int width, int height);   // takes ownership of one window reference
void surfaceGone();
std::string status();
std::string awaitStatus(const std::string& previous);   // background only; latest changed snapshot while resumed
void networkChanged();   // the default network became usable: a load waiting to retry tries again now
void setResumed(bool resumed);   // activity onResume/onPause: network retries only start while resumed
// Slice 3a: map-surface touches (MotionEvent action masked; pointers still down after the event). Moves the camera.
void touch(int action, int count, const int* ids, const float* xs, const float* ys);
}
