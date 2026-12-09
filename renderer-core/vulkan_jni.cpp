#include "vulkan_probe.hpp"
#include "vulkan_clear.hpp"
#include <jni.h>
#include <exception>
#include <android/native_window_jni.h>
#include <memory>
#include <stdexcept>

// Purpose: lazy optional probe boundary, separate from every existing GLES JNI name.
// Invocation: VulkanProbe worker only after API29/Auto checks. Contract: no native
// exception crosses JNI; Java routes failures through the existing bounded uploader.
// Verification: host JNI syntax, exported symbol and no-libvulkan ELF checks.
extern "C" JNIEXPORT jstring JNICALL
Java_com_iosmaps_renderer_demo_VulkanProbe_probe(JNIEnv* env, jclass) {
    try { return env->NewStringUTF(iosmaps::probe_vulkan().record().c_str()); }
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
    ClearSession(ANativeWindow* value, bool validation) : window(value), renderer(
        [this](VkInstance instance, VkSurfaceKHR* out) {
            VkAndroidSurfaceCreateInfoKHR info{}; info.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
            info.window = window;
            return vkCreateAndroidSurfaceKHR(instance, &info, nullptr, out);
        }, validation) {}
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
Java_com_iosmaps_renderer_demo_VulkanClearSession_create(JNIEnv* env, jclass, jobject surface, jboolean validation) {
    ANativeWindow* window = nullptr;
    try {
#ifndef IOSMAPS_VULKAN_DEBUG
        if (validation) throw std::invalid_argument("Validation is developer-build only");
#endif
        if (!surface) throw std::invalid_argument("Missing Vulkan surface");
        window = ANativeWindow_fromSurface(env, surface);
        if (!window) throw std::invalid_argument("Native window unavailable");
        auto* value = new ClearSession(window, validation);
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
