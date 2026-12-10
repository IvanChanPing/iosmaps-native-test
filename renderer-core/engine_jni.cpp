// engine_jni.cpp — JNI boundary for the new native engine (renderer-core/engine), stage W2 (Claude 2026-12-10).
// Purpose: the geod manifest is parsed and every tileset's Maps-Auth-Token computed in C++ (engine/apple_client),
// satellite URLs are CDN-signed in C++ (buildSatelliteRequest). Java keeps only the HTTP transport and the small
// per-tileset strings it needs for cache names, zoom choice and diagnostics.
// Invocation: NativeTileClient.refresh / fetchSatellite on tile/satellite workers, never the UI thread.
// Contract: no retained JNI references; every C++ exception becomes java.io.IOException (message has no secrets).
// Verification: host JNI harness (cx-impl-b2/engine-keep/w2) runs the old Java refresh() code verbatim and this
// boundary on the same real manifest and compares every field.
#include "engine/apple_asset.hpp"
#include "engine/apple_client.hpp"
#include "engine/dvmt.hpp"
#include <jni.h>
#include <cstring>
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
std::vector<std::uint8_t> bytesOf(JNIEnv* env, jbyteArray input) {
    if (input == nullptr) throw std::invalid_argument("null byte array");
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(env->GetArrayLength(input)));
    env->GetByteArrayRegion(input, 0, static_cast<jsize>(bytes.size()), reinterpret_cast<jbyte*>(bytes.data()));
    if (env->ExceptionCheck()) throw std::runtime_error("byte array unreadable");
    return bytes;
}
jbyteArray byteArray(JNIEnv* env, const std::vector<std::uint8_t>& bytes) {
    auto out = env->NewByteArray(static_cast<jsize>(bytes.size()));
    if (out != nullptr) env->SetByteArrayRegion(out, 0, static_cast<jsize>(bytes.size()), reinterpret_cast<const jbyte*>(bytes.data()));
    return out;
}
jintArray intArray(JNIEnv* env, const std::int32_t* values, std::size_t count) {
    auto out = env->NewIntArray(static_cast<jsize>(count));
    if (out != nullptr) env->SetIntArrayRegion(out, 0, static_cast<jsize>(count), reinterpret_cast<const jint*>(values));
    return out;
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

// ---- Stage W3: TreeAssets (3D tree models, building/crosswalk/ground materials) -------------------------------------
// Purpose: asset URL signing, gzip unwrap and every DvMt question move to C++ (engine/apple_asset + engine/dvmt).
// Java keeps the HTTP call, the disk cache, the worker thread and the result caches. One parse per material file
// (the Java re-parsed per zoom: 27x for colours and ground). Host check: cx-impl-b2/engine-keep/w3 (old Java methods
// verbatim vs these functions on 20 real DvMt files).

// Signed GET URL for one asset: kind 0 = model (DVas, style 59), 1 = material (DvMt, style 60). One random 40-digit
// sid per process (Java: per TreeAssets singleton), fresh nonce and expiry per call.
extern "C" JNIEXPORT jstring JNICALL
Java_com_iosmaps_renderer_demo_TreeAssets_engineAssetUrl(JNIEnv* env, jclass, jint kind, jlong id, jstring version,
                                                       jstring token) {
    try {
        static const iosmaps::apple::AssetSigner signer;
        const auto assetKind = kind == 0 ? iosmaps::apple::AssetKind::Model : iosmaps::apple::AssetKind::Material;
        const auto url = iosmaps::apple::assetUrl(assetKind, static_cast<std::uint64_t>(id), utf(env, version));
        return env->NewStringUTF(signer.sign(url, utf(env, token)).c_str());
    } catch (const std::exception& error) { throwIo(env, error.what()); return nullptr; }
}

// Response body -> asset bytes (gzip inflated, 16 MiB cap; anything else unchanged).
extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_iosmaps_renderer_demo_TreeAssets_engineUnwrapAsset(JNIEnv* env, jclass, jbyteArray body) {
    try {
        const auto bytes = bytesOf(env, body);
        return byteArray(env, iosmaps::apple::unwrapAssetBody(bytes.data(), bytes.size()));
    } catch (const std::exception& error) { throwIo(env, error.what()); return nullptr; }
}

// Ground material, zooms 0..26: [0..26] rgb ARGB, [27..53] alpha float bits, [54..80] z index.
extern "C" JNIEXPORT jintArray JNICALL
Java_com_iosmaps_renderer_demo_TreeAssets_engineGround(JNIEnv* env, jclass, jbyteArray dvmt) {
    try {
        const auto bytes = bytesOf(env, dvmt);
        const auto g = iosmaps::dvmt::nativeGround(iosmaps::dvmt::parse(bytes.data(), bytes.size()));
        std::int32_t out[81];
        for (int z = 0; z < 27; ++z) {
            out[z] = static_cast<std::int32_t>(g.rgb[z]);
            std::memcpy(&out[27 + z], &g.alpha[z], 4);
            out[54 + z] = g.z[z];
        }
        return intArray(env, out, 81);
    } catch (const std::exception& error) { throwIo(env, error.what()); return nullptr; }
}

// Building / crosswalk albedo ARGB for integer zooms 0..26 from one parse.
extern "C" JNIEXPORT jintArray JNICALL
Java_com_iosmaps_renderer_demo_TreeAssets_engineColours(JNIEnv* env, jclass, jbyteArray dvmt) {
    try {
        const auto bytes = bytesOf(env, dvmt);
        const auto sheet = iosmaps::dvmt::parse(bytes.data(), bytes.size());
        std::int32_t out[27];
        for (int z = 0; z < 27; ++z) out[z] = static_cast<std::int32_t>(iosmaps::dvmt::nativeColour(sheet, z));
        return intArray(env, out, 27);
    } catch (const std::exception& error) { throwIo(env, error.what()); return nullptr; }
}

// One model's materials -> per-material base colours (argbOut) and texture rects (rectsOut, 4 per material) plus the
// stacked ASTC atlas (null = no textures). Textured materials fall back to white, untextured to grey (Java build()).
extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_iosmaps_renderer_demo_TreeAssets_engineTreeMaterials(JNIEnv* env, jclass, jobjectArray materials, jint variant,
                                                            jint zoom, jintArray argbOut, jfloatArray rectsOut) {
    try {
        if (materials == nullptr || argbOut == nullptr || rectsOut == nullptr) throw std::invalid_argument("null argument");
        const jsize n = env->GetArrayLength(materials);
        if (env->GetArrayLength(argbOut) != n || env->GetArrayLength(rectsOut) != n * 4)
            throw std::invalid_argument("output array sizes");
        std::vector<std::vector<std::uint8_t>> textures(static_cast<std::size_t>(n));
        std::vector<std::int32_t> argb(static_cast<std::size_t>(n));
        for (jsize i = 0; i < n; ++i) {
            auto item = static_cast<jbyteArray>(env->GetObjectArrayElement(materials, i));
            const auto bytes = bytesOf(env, item);
            env->DeleteLocalRef(item);
            textures[i] = iosmaps::dvmt::firstTexture(bytes.data(), bytes.size());
            const std::uint32_t fallback = textures[i].empty() ? 0xff808080u : 0xffffffffu;
            argb[i] = static_cast<std::int32_t>(iosmaps::dvmt::baseColour(
                iosmaps::dvmt::parse(bytes.data(), bytes.size()), variant, zoom, fallback));
        }
        const auto atlas = iosmaps::dvmt::atlas(textures);
        env->SetIntArrayRegion(argbOut, 0, n, reinterpret_cast<const jint*>(argb.data()));
        env->SetFloatArrayRegion(rectsOut, 0, n * 4, atlas.rects.data());
        if (env->ExceptionCheck()) return nullptr;
        return atlas.astc.empty() ? nullptr : byteArray(env, atlas.astc);
    } catch (const std::exception& error) { throwIo(env, error.what()); return nullptr; }
}
