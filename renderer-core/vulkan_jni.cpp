#include "vulkan_probe.hpp"
#include "vulkan_clear.hpp"
#include "vulkan_map.hpp"
#include <jni.h>
#include <exception>
#include <android/native_window_jni.h>
#include <algorithm>
#include <cmath>
#include <memory>
#include <stdexcept>

// Purpose: lazy optional probe boundary, separate from every existing GLES JNI name.
// Invocation: VulkanProbe worker only after API29/Auto checks. Contract: no native
// exception crosses JNI; Java routes failures through the existing bounded uploader.
// Verification: host JNI syntax, exported symbol and no-libvulkan ELF checks.
extern "C" JNIEXPORT jstring JNICALL
Java_com_iosmaps_renderer_demo_VulkanProbe_probe(JNIEnv* env, jclass, jboolean allowCpu) {
    try { return env->NewStringUTF(iosmaps::probe_vulkan(allowCpu).record().c_str()); }
    catch (const std::exception& error) {
        auto type = env->FindClass("java/lang/IllegalStateException");
        if (type) env->ThrowNew(type, error.what());
        return nullptr;
    }
}

namespace {
// Purpose: pair exactly one acquired native-window reference with one serial WSI owner.
// Invocation: VulkanClearSession on its render thread, never the UI or GLES thread.
// Contract: retain failed/partially initialized sessions until shutdown acknowledges all
// readers. Close releases Vulkan surface first, then this reference. JNI exceptions never
// escape into C++; no Java object/global reference is retained by the native owner.
// Verification: host JNI syntax/export checks plus WSI ownership matrix; Android via CI.
struct ClearSession {
    ANativeWindow* window;
    iosmaps::VulkanClearRenderer renderer;
    std::string last;
    ClearSession(ANativeWindow* value, bool validation, bool allowCpu) : window(value), renderer(
        [this](VkInstance instance, VkSurfaceKHR* out) {
            VkAndroidSurfaceCreateInfoKHR info{}; info.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
            info.window = window;
            return vkCreateAndroidSurfaceKHR(instance, &info, nullptr, out);
        }, validation, allowCpu) {}
    ~ClearSession() { ANativeWindow_release(window); }
    jint accept(iosmaps::WsiResult result) {
        last = "vk.frame " + result.record(); return static_cast<jint>(result.action);
    }
};
void throwJni(JNIEnv* env, const char* message) {
    auto type = env->FindClass("java/lang/IllegalStateException");
    if (type) env->ThrowNew(type, message);
}
ClearSession& session(jlong handle) {
    if (!handle) throw std::invalid_argument("Vulkan session closed");
    return *reinterpret_cast<ClearSession*>(handle);
}
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_create(JNIEnv* env, jclass, jobject surface, jboolean validation,
        jboolean allowCpu) {
    ANativeWindow* window = nullptr;
    try {
#ifndef IOSMAPS_VULKAN_DEBUG
        if (validation) throw std::invalid_argument("Validation is developer-build only");
#endif
        if (!surface) throw std::invalid_argument("Missing Vulkan surface");
        window = ANativeWindow_fromSurface(env, surface);
        if (!window) throw std::invalid_argument("Native window unavailable");
        auto* value = new ClearSession(window, validation, allowCpu);
        return reinterpret_cast<jlong>(value);
    } catch (const std::exception& error) {
        if (window) ANativeWindow_release(window);
        throwJni(env, error.what()); return 0;
    }
}
extern "C" JNIEXPORT jint JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_initialize(JNIEnv* env, jclass, jlong handle,
        jint width, jint height, jboolean forceFailure) {
    try {
#ifndef IOSMAPS_VULKAN_DEBUG
        if (forceFailure) throw std::invalid_argument("Fault injection is developer-build only");
#endif
        return session(handle).accept(session(handle).renderer.initialize(std::max(0, width), std::max(0, height), forceFailure));
    } catch (const std::exception& error) { throwJni(env, error.what()); return 4; }
}
extern "C" JNIEXPORT jint JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_draw(JNIEnv* env, jclass, jlong handle, jint width, jint height) {
    try { return session(handle).accept(session(handle).renderer.draw(std::max(0, width), std::max(0, height))); }
    catch (const std::exception& error) { throwJni(env, error.what()); return 4; }
}
extern "C" JNIEXPORT jstring JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_records(JNIEnv* env, jclass, jlong handle) {
    try {
        auto& value = session(handle);
        std::string text = value.last;
        for (const auto& line : value.renderer.takeRecords()) text += "\n" + line;
        value.last.clear();
        return env->NewStringUTF(text.c_str());
    } catch (const std::exception& error) { throwJni(env, error.what()); return nullptr; }
}
extern "C" JNIEXPORT jint JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_destroy(JNIEnv* env, jclass, jlong handle) {
    try {
        auto& value = session(handle);
        // Retirement does not delete the handle: UI observation must not wait on a GPU
        // fence/idle call. Java pins only the later short release and observation calls.
        auto result = value.renderer.shutdown();
        jint action = value.accept(result);
        return action;
    } catch (const std::exception& error) { throwJni(env, error.what()); return 4; }
}
// Purpose: release an acknowledged retired handle without any Vulkan driver call.
// Invocation: Java render owner after successful destroy, under its handle monitor.
// Contract: no surface/device children remain; observation cannot race deletion.
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_release(JNIEnv* env, jclass, jlong handle) {
    try { delete &session(handle); }
    catch (const std::exception& error) { throwJni(env, error.what()); }
}
// Purpose: lock-free presentation observation; Java's session monitor pins handle lifetime.
// Invocation: unsolicited SurfaceHolder destruction. Contract: no dispatch lock or GPU wait.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_presenting(JNIEnv* env, jclass, jlong handle) {
    try { return session(handle).renderer.presentInFlight() ? JNI_TRUE : JNI_FALSE; }
    catch (const std::exception& error) { throwJni(env, error.what()); return JNI_FALSE; }
}
// Purpose: copy one existing immutable TilePath payload into the diagnostic session.
// Invocation: its adopted render-owner start, before initialize. Contract: bounded arrays,
// checked compact/index ABI; no pinned Java critical region spans allocation/driver calls.
// Verification: same native geometry validator and real-data index16/32 GPU readbacks.
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_flatGeometry(JNIEnv* env, jclass, jlong handle,
        jbyteArray vertexBytes, jbyteArray indexBytes, jboolean wide, jboolean stroke) {
    try {
        if (!vertexBytes) throw std::invalid_argument("flat_vertices_missing");
        jsize vertices = env->GetArrayLength(vertexBytes), indices = indexBytes ? env->GetArrayLength(indexBytes) : 0;
        if (vertices <= 0 || static_cast<uint64_t>(vertices) + static_cast<uint64_t>(indices) > iosmaps::VulkanFlatGeometry::maxBytes)
            throw std::invalid_argument("flat_payload_ceiling");
        iosmaps::VulkanFlatGeometry geometry;
        geometry.vertices.resize(vertices); geometry.indices.resize(indices); geometry.wide = wide; geometry.stroke = stroke;
        env->GetByteArrayRegion(vertexBytes, 0, vertices, reinterpret_cast<jbyte*>(geometry.vertices.data()));
        if (env->ExceptionCheck()) return;
        if (indices) env->GetByteArrayRegion(indexBytes, 0, indices, reinterpret_cast<jbyte*>(geometry.indices.data()));
        if (env->ExceptionCheck()) return;
        // VulkanFlatPass is the canonical validator; setFlat constructs it before GPU initialization.
        session(handle).renderer.setFlat(std::move(geometry));
    } catch (const std::exception& error) { throwJni(env, error.what()); }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_flatCamera(JNIEnv* env, jclass, jlong handle,
        jfloat pitch, jfloat bearing, jdouble x, jdouble y, jfloat unit, jfloatArray clip, jfloat radius, jint colour) {
    try {
        if (!clip || env->GetArrayLength(clip) != 4) throw std::invalid_argument("flat_clip_count");
        iosmaps::VulkanFlatView camera;
        camera.pitch = pitch; camera.bearing = bearing; camera.relativeX = x; camera.relativeY = y;
        camera.unit = unit; camera.radius = radius; camera.colour = static_cast<uint32_t>(colour);
        env->GetFloatArrayRegion(clip, 0, 4, camera.clip.data());
        if (env->ExceptionCheck()) return;
        session(handle).renderer.setFlatView(camera);
    } catch (const std::exception& error) { throwJni(env, error.what()); }
}

// Purpose: Step 6a map mode (VulkanMapPass) — the full ordered flat map instead of one diagnostic path.
// Invocation: VulkanMapPlanner through VulkanClearSession on its render owner: mapCreate once before
// initialize, then per frame mapOffer/mapRetire/mapFrame and mapEvents after draw.
// Contract: no Java reference retained natively; bounded array copies outside critical regions.
// Bad/oversize geometry is NOT a Java exception: it reaches the queue validator and mapOffer returns -1
// so the planner marks that path failed (never retried). Back-pressure = 0, accepted = 1.
// Verification: host strict syntax (clang + NDK headers); Android behaviour via the emulator CI gate.
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_mapCreate(JNIEnv* env, jclass, jlong handle, jlong generation, jint physicalMb,
        jint logicalMb, jint entries, jint cacheMb, jint maxPaths) {
    try {
        if (generation <= 0 || physicalMb < 8 || physicalMb > 512 || logicalMb < 16 || logicalMb > 1024 || entries < 8 ||
                cacheMb < 1 || maxPaths < 1)
            throw std::invalid_argument("map_create_arguments");
        iosmaps::VulkanQueueLimits limits;   // VulkanMapPass validates the whole set (entries <= 65536, cache inside queue)
        limits.logicalBytes = static_cast<size_t>(logicalMb) << 20; limits.entries = static_cast<size_t>(entries);
        limits.jobs = std::min(limits.jobs, limits.entries);   // no count cap beyond the entry table (live key may lower it)
        iosmaps::VulkanMapBudget budget;
        budget.cacheBytes = static_cast<size_t>(cacheMb) << 20; budget.maxPaths = static_cast<size_t>(maxPaths);
        session(handle).renderer.setMap(std::make_unique<iosmaps::VulkanMapPass>(static_cast<uint64_t>(generation),
            static_cast<VkDeviceSize>(physicalMb) << 20, limits, budget));
    } catch (const std::exception& error) { throwJni(env, error.what()); }
}
extern "C" JNIEXPORT jint JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_mapOffer(JNIEnv* env, jclass, jlong handle, jlong tile, jlong id,
        jbyteArray vertexBytes, jbyteArray indexBytes, jboolean wide, jboolean stroke, jboolean triangles) {
    try {
        if (id <= 0 || tile <= 0) throw std::invalid_argument("map_offer_id");
        jsize vertices = vertexBytes ? env->GetArrayLength(vertexBytes) : 0, indices = indexBytes ? env->GetArrayLength(indexBytes) : 0;
        iosmaps::VulkanFlatGeometry geometry; geometry.wide = wide; geometry.stroke = stroke;
        // Over the ceiling: offer empty geometry so the canonical validator reports -id (no huge copy).
        if (vertices > 0 && static_cast<uint64_t>(vertices) + static_cast<uint64_t>(indices) <= iosmaps::VulkanFlatGeometry::maxBytes) {
            geometry.vertices.resize(vertices); geometry.indices.resize(indices);
            env->GetByteArrayRegion(vertexBytes, 0, vertices, reinterpret_cast<jbyte*>(geometry.vertices.data()));
            if (env->ExceptionCheck()) return 0;
            if (indices) env->GetByteArrayRegion(indexBytes, 0, indices, reinterpret_cast<jbyte*>(geometry.indices.data()));
            if (env->ExceptionCheck()) return 0;
        }
        return session(handle).renderer.mapOffer(static_cast<uint64_t>(tile), static_cast<uint64_t>(id), std::move(geometry), triangles);
    } catch (const std::exception& error) { throwJni(env, error.what()); return 0; }
}
// values: 12 floats per draw (tx, ty, unit, radius, clip[4], stripe[4]); colours: straight ARGB per draw.
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_mapFrame(JNIEnv* env, jclass, jlong handle, jfloat pitch,
        jfloat bearing, jint background, jlongArray ids, jfloatArray values, jintArray colours, jint layerKind,
        jlongArray layerIds, jfloatArray layerValues, jintArray layerColours, jfloatArray composites, jlong uploadBudgetNs) {
    try {
        // One ordered draw list: 12 floats per draw (tx, ty, unit, radius, clip[4], stripe[4]); id <= 0 = ground cover (id 0).
        auto drawList = [&](jlongArray ids, jfloatArray values, jintArray colours, std::vector<iosmaps::VulkanMapDraw>& draws) {
            if (!ids || !values || !colours) throw std::invalid_argument("map_frame_arrays");
            jsize n = env->GetArrayLength(ids);
            if (n < 0 || n > 65536 || env->GetArrayLength(values) != n * 12 || env->GetArrayLength(colours) != n)
                throw std::invalid_argument("map_frame_counts");
            std::vector<jlong> id(n); std::vector<jfloat> value(static_cast<size_t>(n) * 12); std::vector<jint> colour(n);
            if (n) {
                env->GetLongArrayRegion(ids, 0, n, id.data());
                env->GetFloatArrayRegion(values, 0, n * 12, value.data());
                env->GetIntArrayRegion(colours, 0, n, colour.data());
                if (env->ExceptionCheck()) return false;
            }
            draws.resize(n);
            for (jsize i = 0; i < n; ++i) {
                const jfloat* v = value.data() + static_cast<size_t>(i) * 12;
                auto& d = draws[i];
                d.id = id[i] > 0 ? static_cast<uint64_t>(id[i]) : 0;
                d.tx = v[0]; d.ty = v[1]; d.unit = v[2]; d.radius = v[3];
                for (int k = 0; k < 4; ++k) { d.clip[k] = v[4 + k]; d.stripe[k] = v[8 + k]; }
                d.colour = static_cast<uint32_t>(colour[i]);
            }
            return true;
        };
        std::vector<iosmaps::VulkanMapDraw> draws, layer;
        if (!drawList(ids, values, colours, draws) || !drawList(layerIds, layerValues, layerColours, layer)) return;
        // Blends: 9 floats each (alpha, tx, ty, unit, clip[4], full>0.5 = whole screen).
        if (!composites) throw std::invalid_argument("map_fade_arrays");
        jsize c = env->GetArrayLength(composites);
        if (c < 0 || c % 9 != 0 || c > 4096 * 9) throw std::invalid_argument("map_fade_counts");
        std::vector<jfloat> raw(c);
        if (c) { env->GetFloatArrayRegion(composites, 0, c, raw.data()); if (env->ExceptionCheck()) return; }
        std::vector<iosmaps::VulkanMapComposite> blends(c / 9);
        for (size_t i = 0; i < blends.size(); ++i) {
            const jfloat* v = raw.data() + i * 9;
            auto& b = blends[i];
            b.alpha = v[0]; b.tx = v[1]; b.ty = v[2]; b.unit = v[3];
            for (int k = 0; k < 4; ++k) b.clip[k] = v[4 + k];
            b.full = v[8] > 0.5f;
        }
        auto& renderer = session(handle).renderer;
        renderer.mapFrame(pitch, bearing, static_cast<uint32_t>(background), std::move(draws),
            uploadBudgetNs < 0 ? 0 : static_cast<uint64_t>(uploadBudgetNs));
        renderer.mapFades(layerKind, std::move(layer), std::move(blends));
    } catch (const std::exception& error) { throwJni(env, error.what()); }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_mapRetire(JNIEnv* env, jclass, jlong handle, jlongArray ids) {
    try {
        if (!ids) return;
        jsize n = env->GetArrayLength(ids);
        if (n <= 0) return;
        if (n > 65536) throw std::invalid_argument("map_retire_count");
        std::vector<jlong> raw(n); env->GetLongArrayRegion(ids, 0, n, raw.data());
        if (env->ExceptionCheck()) return;
        std::vector<uint64_t> out; out.reserve(n);
        for (jlong value : raw) if (value > 0) out.push_back(static_cast<uint64_t>(value));
        session(handle).renderer.mapRetire(out);
    } catch (const std::exception& error) { throwJni(env, error.what()); }
}
// Native residency (since 2026-12-09, Codex F2-F4): mapBegin at the start of each planned frame, mapTouch(tile) for every tile
// the planner prepares, mapEvicted = tile keys the native cache dropped (Java forgets them), mapPending bits
// (1 = something published since last call, 2 = uploads still queued/filling) decide whether another frame is needed.
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_mapBegin(JNIEnv* env, jclass, jlong handle) {
    try { session(handle).renderer.mapBegin(); } catch (const std::exception& error) { throwJni(env, error.what()); }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_mapTouch(JNIEnv* env, jclass, jlong handle, jlong tile) {
    try { if (tile > 0) session(handle).renderer.mapTouch(static_cast<uint64_t>(tile)); }
    catch (const std::exception& error) { throwJni(env, error.what()); }
}
extern "C" JNIEXPORT jlongArray JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_mapEvicted(JNIEnv* env, jclass, jlong handle) {
    try {
        auto keys = session(handle).renderer.mapEvicted();
        jlongArray out = env->NewLongArray(static_cast<jsize>(keys.size()));
        if (!out) return nullptr;
        if (!keys.empty()) env->SetLongArrayRegion(out, 0, static_cast<jsize>(keys.size()), reinterpret_cast<const jlong*>(keys.data()));
        return out;
    } catch (const std::exception& error) { throwJni(env, error.what()); return nullptr; }
}
extern "C" JNIEXPORT jint JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_mapPending(JNIEnv* env, jclass, jlong handle) {
    try { return session(handle).renderer.mapPending(); } catch (const std::exception& error) { throwJni(env, error.what()); return 0; }
}
// onTrimMemory: native evicts every tile not used this frame or the previous one (keys follow through mapEvicted).
extern "C" JNIEXPORT jint JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_mapTrim(JNIEnv* env, jclass, jlong handle) {
    try { return static_cast<jint>(session(handle).renderer.mapTrim()); }
    catch (const std::exception& error) { throwJni(env, error.what()); return 0; }
}
// Purpose: Step 9 Satellite mode on the Vulkan map (2026-12-10) — VulkanSatelliteGpu through VulkanClearSession, render owner.
// Contract: satUpload reads the worker-packed DIRECT buffers in place (RGB5551 native-order shorts, RGBA8 bytes; capacity =
// width*height*bpp, position 0) and returns the image's full mip-chain bytes; bad input or a Vulkan failure is an
// IllegalStateException, which SatelliteTiles logs and retries like a GLES upload failure. satFrame: 7 floats per quad
// (x, y, span, u, v, du, dv) after mapFrame. No Java reference is retained.
// Verification: host strict syntax; verify_vulkan_satellite (pass + map wiring) on llvmpipe; Android via CI/phone.
extern "C" JNIEXPORT jlong JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_satUpload(JNIEnv* env, jclass, jlong handle, jlong id, jint width, jint height,
        jobject rgb5551, jobject rgba8) {
    try {
        if (id <= 0 || width <= 0 || height <= 0) throw std::invalid_argument("sat_upload_arguments");
        auto direct = [&](jobject buffer, const uint8_t*& data, size_t& size) {
            data = nullptr; size = 0;
            if (!buffer) return;
            data = static_cast<const uint8_t*>(env->GetDirectBufferAddress(buffer));
            jlong capacity = env->GetDirectBufferCapacity(buffer);
            if (!data || capacity < 0) throw std::invalid_argument("sat_upload_not_direct");
            size = static_cast<size_t>(capacity);
        };
        const uint8_t* rgb = nullptr; const uint8_t* rgba = nullptr; size_t rgbBytes = 0, rgbaBytes = 0;
        direct(rgb5551, rgb, rgbBytes); direct(rgba8, rgba, rgbaBytes);
        return static_cast<jlong>(session(handle).renderer.satUpload(static_cast<uint64_t>(id), static_cast<uint32_t>(width),
            static_cast<uint32_t>(height), rgb, rgbBytes, rgba, rgbaBytes));
    } catch (const std::exception& error) { throwJni(env, error.what()); return 0; }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_satDelete(JNIEnv* env, jclass, jlong handle, jlong id) {
    try { if (id > 0) session(handle).renderer.satDelete(static_cast<uint64_t>(id)); }
    catch (const std::exception& error) { throwJni(env, error.what()); }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_satFrame(JNIEnv* env, jclass, jlong handle, jlongArray ids, jfloatArray values) {
    try {
        if (!ids || !values) throw std::invalid_argument("sat_frame_arrays");
        jsize n = env->GetArrayLength(ids);
        if (n < 0 || n > 65536 || env->GetArrayLength(values) != n * 7) throw std::invalid_argument("sat_frame_counts");
        std::vector<jlong> id(n); std::vector<jfloat> value(static_cast<size_t>(n) * 7);
        if (n) {
            env->GetLongArrayRegion(ids, 0, n, id.data());
            env->GetFloatArrayRegion(values, 0, n * 7, value.data());
            if (env->ExceptionCheck()) return;
        }
        std::vector<iosmaps::VulkanSatelliteDraw> quads(n);
        for (jsize i = 0; i < n; ++i) {
            const jfloat* v = value.data() + static_cast<size_t>(i) * 7;
            auto& q = quads[i];
            q.texture = id[i] > 0 ? static_cast<uint64_t>(id[i]) : 0;   // 0 never names a texture: skipped and counted
            q.x = v[0]; q.y = v[1]; q.span = v[2]; q.u = v[3]; q.v = v[4]; q.du = v[5]; q.dv = v[6];
        }
        session(handle).renderer.satFrame(std::move(quads));
    } catch (const std::exception& error) { throwJni(env, error.what()); }
}
// Purpose: Step 7b 3D buildings on the Vulkan map (2026-12-10) — the GLES NativeGpuRenderer upload3d/drawBuildingPass
// calls (addBuildings, setDaVinciLighting, drawBuildings) for VulkanMapPass, on the render owner.
// Invocation: VulkanMapPlanner in MODE_3D: mapOfferBuildings once per tile mesh (id = building id space, tile = tile key),
// mapBuildings once per frame AFTER mapFrame (which clears the previous frame's buildings).
// Contract: mesh = NativeMapGeometry.buildings (legacy 12 B/vertex) or terrainBuildings (32 B/vertex) bytes, copied; over
// VulkanQueueLimits.pendingBytes it is offered empty so the queue's validator answers -1 without a huge copy (as mapOffer).
// lighting = the GLES setDaVinciLighting uniform array (12/15/16 floats, same parse as tile_gpu_jni.cpp). Draws: 5 floats
// each (tx, ty, unit, lift, aoRadius; exactly -1 = the frame lighting's, any other negative or non-finite value is rejected by
// VulkanBuildingPass::draw as building_draw_ao_radius; Codex review 2026-12-10) + paletteCounts[i] ARGB colours taken in order
// from palette (0 colours = vertex colours; a 0 colour = vertex colour for that material, VulkanBuildingPass::draw).
// Verification: host strict JNI syntax; native pass/map checks verify_vulkan_building + verify_vulkan_map_buildings.
namespace {
iosmaps::DaVinciLighting daVinciUniforms(JNIEnv* env, jfloatArray values) {
    const jsize count = values ? env->GetArrayLength(values) : 0;
    if (count != 12 && count != 15 && count != 16) throw std::invalid_argument("map_buildings_lighting_count");
    float v[16] = {}; env->GetFloatArrayRegion(values, 0, count, v);
    if (env->ExceptionCheck()) throw std::invalid_argument("map_buildings_lighting_read");
    for (float f : v) if (!std::isfinite(f)) throw std::invalid_argument("map_buildings_lighting_nonfinite");
    iosmaps::DaVinciLighting light;   // tile_gpu_jni.cpp setDaVinciLighting, unchanged
    light.azimuth = v[0]; light.altitude = v[1];
    for (int k = 0; k < 3; ++k) { light.direct[k] = v[2 + k]; light.ambient[k] = v[5 + k]; }
    light.aoRadius = std::max(0.f, v[8]); light.aoIntensity = std::clamp(v[9], 0.f, 1.f);
    light.enabled = v[10] > 0; light.aoEnabled = v[11] > 0;
    if (count == 15) { light.flatLook = v[12] > 0; light.flatAmbient = std::clamp(v[13], 0.f, 2.f); light.flatSun = std::clamp(v[14], 0.f, 2.f); }
    if (count == 16) light.groundRelative = v[15] > 0.5f;
    return light;
}
bool buildingDraws(JNIEnv* env, jlongArray ids, jfloatArray values, jintArray counts, jintArray palette,
                   std::vector<iosmaps::VulkanMapBuildingDraw>& out) {
    if (!ids || !values || !counts || !palette) throw std::invalid_argument("map_buildings_arrays");
    jsize n = env->GetArrayLength(ids), colours = env->GetArrayLength(palette);
    if (n < 0 || n > 65536 || env->GetArrayLength(values) != n * 5 || env->GetArrayLength(counts) != n || colours > 1 << 20)
        throw std::invalid_argument("map_buildings_counts");
    std::vector<jlong> id(n); std::vector<jfloat> value(static_cast<size_t>(n) * 5); std::vector<jint> count(n), colour(colours);
    if (n) {
        env->GetLongArrayRegion(ids, 0, n, id.data()); env->GetFloatArrayRegion(values, 0, n * 5, value.data());
        env->GetIntArrayRegion(counts, 0, n, count.data());
    }
    if (colours) env->GetIntArrayRegion(palette, 0, colours, colour.data());
    if (env->ExceptionCheck()) return false;
    out.resize(n);
    size_t next = 0;
    for (jsize i = 0; i < n; ++i) {
        if (id[i] <= 0 || count[i] < 0 || next + static_cast<size_t>(count[i]) > colour.size())
            throw std::invalid_argument("map_buildings_draw");
        const jfloat* v = value.data() + static_cast<size_t>(i) * 5;
        auto& d = out[i];
        d.id = static_cast<uint64_t>(id[i]); d.tx = v[0]; d.ty = v[1]; d.unit = v[2]; d.lift = v[3]; d.aoRadius = v[4];
        d.palette.assign(colour.begin() + next, colour.begin() + next + count[i]);
        next += static_cast<size_t>(count[i]);
    }
    if (next != colour.size()) throw std::invalid_argument("map_buildings_palette_left");
    return true;
}
}
extern "C" JNIEXPORT jint JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_mapOfferBuildings(JNIEnv* env, jclass, jlong handle, jlong tile, jlong id,
        jbyteArray mesh, jboolean terrain) {
    try {
        if (id <= 0 || tile <= 0) throw std::invalid_argument("map_offer_buildings_id");
        jsize size = mesh ? env->GetArrayLength(mesh) : 0;
        std::vector<uint8_t> bytes;
        if (size > 0 && static_cast<size_t>(size) <= iosmaps::VulkanQueueLimits{}.pendingBytes) {
            bytes.resize(static_cast<size_t>(size));
            env->GetByteArrayRegion(mesh, 0, size, reinterpret_cast<jbyte*>(bytes.data()));
            if (env->ExceptionCheck()) return 0;
        }
        return session(handle).renderer.mapOfferBuildings(static_cast<uint64_t>(tile), static_cast<uint64_t>(id),
            std::move(bytes), terrain == JNI_TRUE);
    } catch (const std::exception& error) { throwJni(env, error.what()); return 0; }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_mapBuildings(JNIEnv* env, jclass, jlong handle, jfloatArray lighting,
        jlongArray ids, jfloatArray values, jintArray paletteCounts, jintArray palette, jlongArray layerIds,
        jfloatArray layerValues, jintArray layerPaletteCounts, jintArray layerPalette) {
    try {
        iosmaps::DaVinciLighting light = daVinciUniforms(env, lighting);
        std::vector<iosmaps::VulkanMapBuildingDraw> main, layer;
        if (!buildingDraws(env, ids, values, paletteCounts, palette, main) ||
            !buildingDraws(env, layerIds, layerValues, layerPaletteCounts, layerPalette, layer)) return;
        session(handle).renderer.mapBuildings(std::move(main), std::move(layer), light);
    } catch (const std::exception& error) { throwJni(env, error.what()); }
}
// Material ids of an offered building mesh in palette order (GLES NativeGpuRenderer.buildingMaterials after addBuildings).
extern "C" JNIEXPORT jlongArray JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_mapBuildingMaterials(JNIEnv* env, jclass, jlong handle, jlong id) {
    try {
        auto ids = id > 0 ? session(handle).renderer.mapBuildingMaterials(static_cast<uint64_t>(id)) : std::vector<uint64_t>{};
        jlongArray out = env->NewLongArray(static_cast<jsize>(ids.size()));
        if (out && !ids.empty()) env->SetLongArrayRegion(out, 0, static_cast<jsize>(ids.size()), reinterpret_cast<const jlong*>(ids.data()));
        return out;
    } catch (const std::exception& error) { throwJni(env, error.what()); return nullptr; }
}
// Step 7d trees (Claude 2026-12-10): GLES addTreeMesh(bytes, atlas) / addTreeInstances(bytes, elevated) / drawTrees for
// VulkanMapPass, on the render owner. Contract: mesh / atlas / instances are copied; one over VulkanQueueLimits.pendingBytes is
// passed empty (mesh/instances: the queue validator rejects it, -1; atlas: untextured). Draws: 6 floats each (tx, ty, unit,
// lift, ambient, sun) + flags (bits 0-1 height mode 0..2 = GLES uTerrain, bit 2 textured) + before (index of the building
// draw it precedes, non-decreasing). Verification: host strict JNI syntax; map host check verify_vulkan_map_buildings.
namespace {
std::vector<uint8_t> boundedBytes(JNIEnv* env, jbyteArray array) {
    std::vector<uint8_t> bytes;
    const jsize size = array ? env->GetArrayLength(array) : 0;
    if (size > 0 && static_cast<size_t>(size) <= iosmaps::VulkanQueueLimits{}.pendingBytes) {
        bytes.resize(static_cast<size_t>(size));
        env->GetByteArrayRegion(array, 0, size, reinterpret_cast<jbyte*>(bytes.data()));
    }
    return bytes;
}
bool treeDraws(JNIEnv* env, jlongArray meshes, jlongArray instances, jfloatArray values, jintArray flags, jintArray before,
               std::vector<iosmaps::VulkanMapTreeDraw>& out) {
    if (!meshes || !instances || !values || !flags || !before) throw std::invalid_argument("map_trees_arrays");
    const jsize n = env->GetArrayLength(meshes);
    if (n < 0 || n > 65536 || env->GetArrayLength(instances) != n || env->GetArrayLength(values) != n * 6 ||
            env->GetArrayLength(flags) != n || env->GetArrayLength(before) != n) throw std::invalid_argument("map_trees_counts");
    std::vector<jlong> mesh(n), inst(n); std::vector<jfloat> value(static_cast<size_t>(n) * 6); std::vector<jint> flag(n), at(n);
    if (n) {
        env->GetLongArrayRegion(meshes, 0, n, mesh.data()); env->GetLongArrayRegion(instances, 0, n, inst.data());
        env->GetFloatArrayRegion(values, 0, n * 6, value.data()); env->GetIntArrayRegion(flags, 0, n, flag.data());
        env->GetIntArrayRegion(before, 0, n, at.data());
    }
    if (env->ExceptionCheck()) return false;
    out.resize(static_cast<size_t>(n));
    for (jsize i = 0; i < n; ++i) {
        const int mode = flag[i] & 3;
        if (mesh[i] <= 0 || inst[i] <= 0 || mode > 2 || (flag[i] & ~7) || at[i] < 0) throw std::invalid_argument("map_trees_draw");
        const jfloat* v = value.data() + static_cast<size_t>(i) * 6;
        auto& d = out[static_cast<size_t>(i)];
        d.mesh = static_cast<uint64_t>(mesh[i]); d.instances = static_cast<uint64_t>(inst[i]);
        d.tx = v[0]; d.ty = v[1]; d.unit = v[2]; d.lift = v[3]; d.ambient = v[4]; d.sun = v[5];
        d.heightMode = mode; d.textured = (flag[i] & 4) != 0; d.before = static_cast<uint32_t>(at[i]);
    }
    return true;
}
}
extern "C" JNIEXPORT jint JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_mapOfferTreeMesh(JNIEnv* env, jclass, jlong handle, jlong tile, jlong id,
        jbyteArray mesh, jbyteArray atlas) {
    try {
        if (id <= 0 || tile <= 0) throw std::invalid_argument("map_offer_tree_id");
        auto bytes = boundedBytes(env, mesh);
        auto astc = boundedBytes(env, atlas);
        if (env->ExceptionCheck()) return 0;
        return session(handle).renderer.mapOfferTreeMesh(static_cast<uint64_t>(tile), static_cast<uint64_t>(id),
            std::move(bytes), std::move(astc));
    } catch (const std::exception& error) { throwJni(env, error.what()); return 0; }
}
extern "C" JNIEXPORT jint JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_mapOfferTreeInstances(JNIEnv* env, jclass, jlong handle, jlong tile, jlong id,
        jbyteArray instances) {
    try {
        if (id <= 0 || tile <= 0) throw std::invalid_argument("map_offer_tree_id");
        auto bytes = boundedBytes(env, instances);
        if (env->ExceptionCheck()) return 0;
        return session(handle).renderer.mapOfferTreeInstances(static_cast<uint64_t>(tile), static_cast<uint64_t>(id), std::move(bytes));
    } catch (const std::exception& error) { throwJni(env, error.what()); return 0; }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_mapTrees(JNIEnv* env, jclass, jlong handle, jlongArray meshes,
        jlongArray instances, jfloatArray values, jintArray flags, jintArray before, jlongArray layerMeshes,
        jlongArray layerInstances, jfloatArray layerValues, jintArray layerFlags, jintArray layerBefore) {
    try {
        std::vector<iosmaps::VulkanMapTreeDraw> main, layer;
        if (!treeDraws(env, meshes, instances, values, flags, before, main) ||
            !treeDraws(env, layerMeshes, layerInstances, layerValues, layerFlags, layerBefore, layer)) return;
        session(handle).renderer.mapTrees(std::move(main), std::move(layer));
    } catch (const std::exception& error) { throwJni(env, error.what()); }
}
// Returns +id (published, drawable) / -id (failed before publication), each reported once.
extern "C" JNIEXPORT jlongArray JNICALL
Java_com_iosmaps_renderer_demo_VulkanClearSession_mapEvents(JNIEnv* env, jclass, jlong handle) {
    try {
        auto events = session(handle).renderer.mapEvents();
        jlongArray out = env->NewLongArray(static_cast<jsize>(events.size()));
        if (!out) return nullptr;
        if (!events.empty()) env->SetLongArrayRegion(out, 0, static_cast<jsize>(events.size()),
            reinterpret_cast<const jlong*>(events.data()));
        return out;
    } catch (const std::exception& error) { throwJni(env, error.what()); return nullptr; }
}
