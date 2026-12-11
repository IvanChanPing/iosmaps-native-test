#pragma once
// core — iOS Maps Core engine: manifest/network/local workers prepare immutable tiles; the render thread owns Vulkan.
// Purpose: JNI lifecycle, input and status boundary. Invocation: NativeCore.kt.
// Contract: surfaceGone waits for actual surface release as Android requires (no overall timeout); awaitStatus blocks
// only the process-owned background observer. UI input/lifecycle calls do not perform network/decode work.
// Verification: Actions host, surface recovery and gesture/tour checks.
#include <android/asset_manager.h>
#include <android/native_window.h>
#include <string>
#include <functional>

namespace iosmaps::core {
// tileCacheDir: folder for built tiles (2026-12-10 build-once disk cache, created if missing); empty = no disk cache.
void start(AAssetManager* assets, const std::string& device, const std::string& diagUrl, const std::string& buildId,
           const std::string& tileCacheDir,const std::function<void()>& initializeText);
void surface(ANativeWindow* window, int width, int height);   // takes ownership of one window reference
void surfaceGone();
std::string status();
std::string awaitStatus(const std::string& previous);   // background only; latest changed snapshot while resumed
void networkChanged();   // the default network became usable: a load waiting to retry tries again now
void setResumed(bool resumed);   // activity onResume/onPause: network retries only start while resumed
// Purpose: immediate persisted UI option -> next demanded frame, no tile work. Invocation: NativeCore switch.
// Contract: atomic display flag and existing bounded uploader; Verification: Actions real UI off/on captures.
void setMarkingsVisible(bool visible);
// Purpose: persisted orthographic3D mode; invocation: Kotlin control, atomic camera update/wake only.
// Contract: no tile rebuild/upload on mode change. Verification: Actions UI/camera/cache/solid draw phases.
void setOblique(bool enabled);
// Purpose: wake actual frame demand after background word raster completion, without a timer or UI callback.
// Invocation: process-owned text worker; same lock/condition as tile arrivals. Verification: Actions label captures.
void textReady();
// Slice 3a: map-surface touches (MotionEvent action masked; pointers still down after the event). Moves the camera.
void touch(int action, int count, const int* ids, const float* xs, const float* ys);
}
