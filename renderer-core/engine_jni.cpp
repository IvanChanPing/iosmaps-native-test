// engine_jni.cpp — JNI boundary for the new native engine (renderer-core/engine), stage W2 (Claude 2026-12-10).
// Purpose: the geod manifest is parsed and every tileset's Maps-Auth-Token computed in C++ (engine/apple_client),
// satellite URLs are CDN-signed in C++ (buildSatelliteRequest). Java keeps only the HTTP transport and the small
// per-tileset strings it needs for cache names, zoom choice and diagnostics.
// Invocation: NativeTileClient.refresh / fetchSatellite on tile/satellite workers, never the UI thread.
// Contract: no retained JNI references; every C++ exception becomes java.io.IOException (message has no secrets).
// Verification: host JNI harness (cx-impl-b2/engine-keep/w2) runs the old Java refresh() code verbatim and this
// boundary on the same real manifest and compares every field.
#include "engine/apple_client.hpp"
#include <jni.h>
#include <exception>
#include <string>
#include <vector>

namespace {
void throwIo(JNIEnv* env, const char* message) {
    if (env->ExceptionCheck()) return;
    auto type = env->FindClass("java/io/IOException");
    if (type != nullptr) env->ThrowNew(type, message);
}
std::string utf(JNIEnv* env, jstring value) {
    if (value == nullptr) throw std::invalid_argument("null string");
    const char* chars = env->GetStringUTFChars(value, nullptr);
    if (chars == nullptr) throw std::runtime_error("string unavailable");
    std::string out(chars);
    env->ReleaseStringUTFChars(value, chars);
    return out;
}
// Purpose: one Java string per field. Contract: values are ASCII/valid UTF-8 (parseManifest validated them).
jobjectArray strings(JNIEnv* env, const std::vector<std::string>& values) {
    auto type = env->FindClass("java/lang/String");
    if (type == nullptr) return nullptr;
    auto array = env->NewObjectArray(static_cast<jsize>(values.size()), type, nullptr);
    if (array == nullptr) return nullptr;
    for (std::size_t i = 0; i < values.size(); ++i) {
        auto item = env->NewStringUTF(values[i].c_str());
        if (item == nullptr) return nullptr;
        env->SetObjectArrayElement(array, static_cast<jsize>(i), item);
        env->DeleteLocalRef(item);
    }
    return array;
}
void addTileset(std::vector<std::string>& out, const iosmaps::apple::Tileset& t) {
    std::string zooms;
    for (int z : t.zooms) zooms += (zooms.empty() ? "" : ",") + std::to_string(z);
    out.insert(out.end(), {std::to_string(t.style), std::to_string(t.scale), t.url, t.version, t.auth, zooms});
}
}  // namespace

// Returns [token, treeModelsVersion, treeMaterialsVersion, then 6 per tileset: style, scale, url, version, auth,
// zooms "a,b,c"]. Tilesets: base (1), roads (20), surface (58), buildings (73), elevated (66) when present, then
// satellite (7) by ascending scale. Tree versions are "" when absent. Satellite auth is "" (CDN-signed per request).
extern "C" JNIEXPORT jobjectArray JNICALL
Java_com_iosmaps_renderer_demo_NativeTileClient_engineManifest(JNIEnv* env, jclass, jbyteArray input) {
    try {
        if (input == nullptr) { throwIo(env, "manifest bytes missing"); return nullptr; }
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(env->GetArrayLength(input)));
        env->GetByteArrayRegion(input, 0, static_cast<jsize>(bytes.size()), reinterpret_cast<jbyte*>(bytes.data()));
        if (env->ExceptionCheck()) return nullptr;
        const auto m = iosmaps::apple::parseManifest(bytes.data(), bytes.size());
        std::vector<std::string> out{m.token, m.treeModelsVersion, m.treeMaterialsVersion};
        for (const auto* t : {&m.base, &m.roads, &m.surface, &m.buildings, &m.elevated})
            if (t->style >= 0) addTileset(out, *t);
        for (const auto& [scale, t] : m.satellite) addTileset(out, t);
        return strings(env, out);
    } catch (const std::exception& error) {
        throwIo(env, error.what());
        return nullptr;
    }
}

// Returns the signed style-7 URL: base + ("&" if base has '?' else "?") + style=7&size=2&scale&v&z&x&y + accessKey.
// Same bytes as the old fetchSatellite + AppleFlyoverSource.Cdn.sign (fresh random nonce, wall clock + 4200 s).
extern "C" JNIEXPORT jstring JNICALL
Java_com_iosmaps_renderer_demo_NativeTileClient_engineSatelliteUrl(JNIEnv* env, jclass, jstring base, jstring version,
                                                                   jstring token, jint scale, jint z, jint x, jint y) {
    try {
        iosmaps::apple::Manifest m;
        m.token = utf(env, token);
        iosmaps::apple::Tileset t;
        t.style = 7; t.scale = scale; t.size = 2;
        t.url = utf(env, base);
        t.version = utf(env, version);
        m.satellite.emplace(scale, t);
        const auto request = iosmaps::apple::buildSatelliteRequest(m, scale, z, x, y);
        return env->NewStringUTF(request.url.c_str());
    } catch (const std::exception& error) {
        throwIo(env, error.what());
        return nullptr;
    }
}
