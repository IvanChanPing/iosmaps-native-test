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
#include <cstdint>

namespace iosmaps::core {
// tileCacheDir: folder for built tiles (2026-12-10 build-once disk cache, created if missing); empty = no disk cache.
void start(AAssetManager* assets, const std::string& device, const std::string& diagUrl, const std::string& buildId,
           const std::string& tileCacheDir,const std::function<void()>& initializeText);
void surface(ANativeWindow* window, int width, int height);   // takes ownership of one window reference
void surfaceGone();
// Purpose: Callback2 redraw handshake. Invocation: request on UI, await on background only.
// Contract: subsequent current-generation present, or explicit retirement; no JNI/Activity references retained.
// Verification: Actions immediate toggle/recreation screenshots reject black map pixels.
std::uint64_t requestSurfaceRedraw();
void awaitSurfaceRedraw(std::uint64_t ticket);
std::string status();
std::string awaitStatus(const std::string& previous);   // background only; latest changed snapshot while resumed
void networkChanged();   // the default network became usable: a load waiting to retry tries again now
// Purpose: glyph-worker completion -> existing demanded-frame condition. Invocation: raster worker.
// Contract: release publication precedes wake, no polling/UI/tile work. Verification: Actions still-frame tour.
void textRasterReady();
void setResumed(bool resumed);   // activity onResume/onPause: network retries only start while resumed
// Android onTrimMemory level (20 UI hidden, 40 background): render thread frees tiles/atlas/caches (memory list item 2).
void trimMemory(int level);
// Purpose: immediate persisted UI option -> next demanded frame, no tile work. Invocation: NativeCore switch.
// Contract: atomic display flag and existing bounded uploader; Verification: Actions real UI off/on captures.
void setMarkingsVisible(bool visible);
// Purpose: persisted orthographic3D mode; invocation: Kotlin control, atomic camera update/wake only.
// Contract: no tile rebuild/upload on mode change. Verification: Actions UI/camera/cache/solid draw phases.
void setOblique(bool enabled);
// Slice 3a: map-surface touches (MotionEvent action masked; pointers still down after the event). Moves the camera.
void touch(int action, int count, const int* ids, const float* xs, const float* ys);
}
