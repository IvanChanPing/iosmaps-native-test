#include "vulkan_probe.hpp"
#include <jni.h>
#include <exception>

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
