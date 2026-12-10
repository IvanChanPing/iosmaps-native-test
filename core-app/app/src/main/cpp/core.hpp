#pragma once
// core — the iOS Maps Core engine object (slice 1, 2026-12-10). Two native threads:
//  - load thread: Apple manifest -> one style-1 tile (14/4823/6158: Hudson River + west Manhattan) -> decode -> scene;
//  - render thread: owns the window + VkRenderer, redraws only when something changed (static one-tile map).
// The JNI layer (core_jni.cpp) calls these from the UI thread; every call is short except surfaceGone(), which waits (max 3 s)
// until the render thread has released the window, as Android requires.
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
void networkChanged();   // the default network became usable: a load waiting to retry tries again now
void setResumed(bool resumed);   // activity onResume/onPause: network retries only start while resumed
// Slice 3a: map-surface touches (MotionEvent action masked; pointers still down after the event). Moves the camera.
void touch(int action, int count, const int* ids, const float* xs, const float* ys);
}
