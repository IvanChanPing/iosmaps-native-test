#include "tile_wire.hpp"
#include "coverage_plan.hpp"
#include "bldg142.hpp"
#include "dvas.hpp"
#include <cmath>
#include <cstring>
#include <map>
#include <jni.h>
#include <exception>
#include <limits>

// Purpose: one owned byte-array boundary between native decoding and Android view.
// Invocation: NativeTileClient.decode on its worker, never the UI thread.
// Contract: no retained JNI references or pinned arrays; exceptions become IOException.
// Verification: underlying C++ host tests; JNI/Android build not yet authorized.
extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_iosmaps_renderer_demo_NativeTileClient_decode(JNIEnv* env, jclass, jbyteArray input, jint zoom) {
    try {
        if (input == nullptr) return nullptr;
        std::vector<std::uint8_t> bytes(env->GetArrayLength(input));
        env->GetByteArrayRegion(input, 0, static_cast<jsize>(bytes.size()),
                               reinterpret_cast<jbyte*>(bytes.data()));
        if (env->ExceptionCheck()) return nullptr;
        auto decoded = iosmaps::tile_geometry(bytes, zoom < 0 ? 0U : static_cast<unsigned>(zoom));
        auto output = env->NewByteArray(static_cast<jsize>(decoded.size()));
        if (output == nullptr) return nullptr;
        env->SetByteArrayRegion(output, 0, static_cast<jsize>(decoded.size()),
                               reinterpret_cast<const jbyte*>(decoded.data()));
        return output;
    } catch (const std::exception& error) {
        auto type = env->FindClass("java/io/IOException");
        if (type != nullptr) env->ThrowNew(type, error.what());
        return nullptr;
    }
}

// iOS 3D trees from a finer style-58 child tile (Claude 2026-12-04): NXYP/9 tree trailer only (tile_wire.hpp tile_trees).
extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_iosmaps_renderer_demo_NativeTileClient_decodeTrees(JNIEnv* env, jclass, jbyteArray input) {
    try {
        if (input == nullptr) return nullptr;
        std::vector<std::uint8_t> bytes(env->GetArrayLength(input));
        env->GetByteArrayRegion(input, 0, static_cast<jsize>(bytes.size()), reinterpret_cast<jbyte*>(bytes.data()));
        if (env->ExceptionCheck()) return nullptr;
        auto decoded = iosmaps::tile_trees(bytes);
        auto output = env->NewByteArray(static_cast<jsize>(decoded.size()));
        if (output == nullptr) return nullptr;
        env->SetByteArrayRegion(output, 0, static_cast<jsize>(decoded.size()), reinterpret_cast<const jbyte*>(decoded.data()));
        return output;
    } catch (const std::exception& error) {
        auto type = env->FindClass("java/io/IOException");
        if (type != nullptr) env->ThrowNew(type, error.what());
        return nullptr;
    }
}

// Apple 3D buildings (Claude 2026-12-01): style-73 VMP4 tiles -> one 12-byte-vertex triangle list (bldg142.hpp).
// tiles[i] is placed by placement[3i..3i+2] = scale, offsetX, offsetY into the map tile's units. Worker thread only.
// iOS raised bridges (Claude 2026-12-04): style-66 tile -> 12-byte building vertices (tile_wire.cpp bridge_mesh).
extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_iosmaps_renderer_demo_NativeTileClient_bridgeMesh(JNIEnv* env, jclass, jbyteArray tile, jfloat halfWidth,
        jfloat deckMetres, jint rgb) {
    try {
        if (tile == nullptr) throw std::invalid_argument("Missing bridge tile");
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(env->GetArrayLength(tile)));
        if (!bytes.empty()) env->GetByteArrayRegion(tile, 0, static_cast<jsize>(bytes.size()), reinterpret_cast<jbyte*>(bytes.data()));
        if (env->ExceptionCheck()) return nullptr;
        std::string diag;
        const auto mesh = iosmaps::bridge_mesh(bytes, halfWidth, deckMetres, static_cast<std::uint32_t>(rgb) & 0xffffffu, &diag);
        auto output = env->NewByteArray(static_cast<jsize>(mesh.size()));
        if (output != nullptr && !mesh.empty())
            env->SetByteArrayRegion(output, 0, static_cast<jsize>(mesh.size()), reinterpret_cast<const jbyte*>(mesh.data()));
        return output;
    } catch (const std::exception& error) {
        auto type = env->FindClass("java/io/IOException");
        if (type != nullptr) env->ThrowNew(type, error.what());
        return nullptr;
    }
}
// Purpose: decode once into legacy MAP bytes and float-Z terrain bytes.
// Invocation: NativeTileClient worker; Contract: MAP, terrain and binding-table arrays, same child placement,
// no retained JNI refs. Verification: host mesh equality and JNI syntax checks.
extern "C" JNIEXPORT jobjectArray JNICALL
Java_com_iosmaps_renderer_demo_NativeTileClient_decodeBuildings(JNIEnv* env, jclass, jobjectArray tiles, jdoubleArray placement) {
    try {
        if (tiles == nullptr || placement == nullptr) throw std::invalid_argument("Missing building tiles");
        const jsize n = env->GetArrayLength(tiles);
        if (env->GetArrayLength(placement) != 3 * n) throw std::invalid_argument("Building placement size");
        std::vector<jdouble> place(static_cast<std::size_t>(3 * n));
        if (n > 0) env->GetDoubleArrayRegion(placement, 0, 3 * n, place.data());
        std::vector<std::uint8_t> mesh, terrain;
        std::vector<iosmaps::BuildingMaterialBinding> bindings;
        for (jsize i = 0; i < n; ++i) {
            auto array = static_cast<jbyteArray>(env->GetObjectArrayElement(tiles, i));
            if (array == nullptr) continue;
            std::vector<std::uint8_t> bytes(static_cast<std::size_t>(env->GetArrayLength(array)));
            env->GetByteArrayRegion(array, 0, static_cast<jsize>(bytes.size()), reinterpret_cast<jbyte*>(bytes.data()));
            env->DeleteLocalRef(array);
            if (env->ExceptionCheck()) return nullptr;
            iosmaps::building_mesh_bound(bytes, {place[3 * i], place[3 * i + 1], place[3 * i + 2]}, mesh, &terrain,&bindings);
        }
        std::vector<std::uint8_t> metadata;
        auto word=[&](std::uint32_t value){for(int shift=24;shift>=0;shift-=8)metadata.push_back(value>>shift);};
        word(bindings.size());
        for(const auto& binding:bindings) {
            word(binding.id>>32);word(binding.id);word(binding.attributes.size());
            for(const auto& attr:binding.attributes){word(attr.first);word(attr.second);}
        }
        auto type = env->FindClass("[B");
        if (!type) return nullptr;
        auto output = env->NewObjectArray(3, type, nullptr); env->DeleteLocalRef(type);
        if (!output) return nullptr;
        const std::vector<std::uint8_t>* streams[] = {&mesh, &terrain,&metadata};
        for (int k = 0; k < 3; ++k) {
            const auto& bytes = *streams[k];
            auto array = env->NewByteArray(static_cast<jsize>(bytes.size()));
            if (!array) return nullptr;
            if (!bytes.empty()) env->SetByteArrayRegion(array, 0, static_cast<jsize>(bytes.size()), reinterpret_cast<const jbyte*>(bytes.data()));
            env->SetObjectArrayElement(output, k, array); env->DeleteLocalRef(array);
            if (env->ExceptionCheck()) return nullptr;
        }
        return output;
    } catch (const std::exception& error) {
        auto type = env->FindClass("java/io/IOException");
        if (type != nullptr) env->ThrowNew(type, error.what());
        return nullptr;
    }
}

// Purpose: connect the test viewport to the host-tested native coverage adapter.
// Invocation: NativeCoverage.select on UI scene updates, never during drawing.
// Contract: bounded by caller snapshot sizes; copies only XYZ/clip integers. No I/O
// or retained Java references; invalid input throws, allocation failures propagate.
// Verification: adapter host tests; Android linking/runtime awaits build permission.
extern "C" JNIEXPORT jintArray JNICALL
Java_com_iosmaps_renderer_demo_NativeCoverage_select(JNIEnv* env, jclass,
                                                     jintArray requested, jintArray resident) {
    try {
        auto read = [&](jintArray input) {
            if (input == nullptr) throw std::invalid_argument("Missing coverage keys");
            const jsize size = env->GetArrayLength(input);
            if (size % 3 != 0) throw std::invalid_argument("Coverage keys require XYZ triples");
            std::vector<jint> words(size);
            if (size != 0) env->GetIntArrayRegion(input, 0, size, words.data());
            std::vector<iosmaps::CoverageKey> keys;
            if (env->ExceptionCheck()) return keys;
            for (jsize i = 0; i < size; i += 3) {
                if (words[i] < 0 || words[i + 1] < 0 || words[i + 2] < 0)
                    throw std::invalid_argument("Negative coverage coordinate");
                keys.push_back({static_cast<unsigned>(words[i]),
                                static_cast<std::uint32_t>(words[i + 1]),
                                static_cast<std::uint32_t>(words[i + 2])});
            }
            return keys;
        };
        const auto wanted = read(requested);
        if (env->ExceptionCheck()) return nullptr;
        const auto ready = read(resident);
        if (env->ExceptionCheck()) return nullptr;
        const auto plan = iosmaps::coverage_plan(wanted, ready);
        if (plan.size() > static_cast<std::size_t>(std::numeric_limits<jsize>::max()))
            throw std::length_error("Coverage plan exceeds Java array range");
        auto output = env->NewIntArray(static_cast<jsize>(plan.size()));
        if (output != nullptr && !plan.empty())
            env->SetIntArrayRegion(output, 0, static_cast<jsize>(plan.size()), plan.data());
        return output;
    } catch (const std::exception& error) {
        auto type = env->FindClass("java/lang/IllegalArgumentException");
        if (type != nullptr) env->ThrowNew(type, error.what());
        return nullptr;
    }
}

// iOS 3D trees (Claude 2026-12-04): DVas library model -> drawable mesh for one tile material map.
// modelMaterials: the DvMt material ids the parts bound to mapKey use (all LODs), so Java can fetch their colours.
// buildMesh: non-indexed triangle list of LOD `lod` (clamped; 0 = most detailed), only the parts whose group the map binds
// (dvas.hpp), 28 B/vertex = f32 x,y,z, snorm8 normal x,y,z + textured flag (127/0), unorm8 r,g,b,255, f32 atlas u,v;
// colour = argb[i] of materialIds[i] for the part's material (0xff808080 grey if Java has no colour). rects[4i..4i+3] =
// that material's atlas rect (u0, v0, du, dv; du <= 0 = no texture): atlas uv = rect.xy + clamp(uv, 0, 1) * rect.zw
// (Apple UVs measured -0.08..1.01, so clamp-to-edge). Returns null if the map binds nothing. Worker thread only.
namespace {
std::vector<std::uint8_t> javaBytes(JNIEnv* env, jbyteArray a) {
    std::vector<std::uint8_t> v(static_cast<std::size_t>(env->GetArrayLength(a)));
    if (!v.empty()) env->GetByteArrayRegion(a, 0, static_cast<jsize>(v.size()), reinterpret_cast<jbyte*>(v.data()));
    return v;
}
int mapIndexOf(const iosmaps::DvasModel& m, std::uint64_t key) {
    for (std::size_t i = 0; i < m.mapIds.size(); ++i) if (m.mapIds[i] == key) return static_cast<int>(i);
    return -1;
}
void throwIo(JNIEnv* env, const std::exception& error) {
    auto type = env->FindClass("java/io/IOException");
    if (type != nullptr) env->ThrowNew(type, error.what());
}
}  // namespace
extern "C" JNIEXPORT jlongArray JNICALL
Java_com_iosmaps_renderer_demo_TreeAssets_modelMaterials(JNIEnv* env, jclass, jbyteArray dvas, jlong mapKey) {
    try {
        if (dvas == nullptr) throw std::invalid_argument("Missing model");
        const auto bytes = javaBytes(env, dvas);
        if (env->ExceptionCheck()) return nullptr;
        const auto m = iosmaps::decode_dvas(bytes.data(), bytes.size());
        const int mi = mapIndexOf(m, static_cast<std::uint64_t>(mapKey));
        std::vector<jlong> ids;
        if (mi >= 0)
            for (const auto& lod : m.lods) for (const auto& p : lod.parts) for (const auto& b : p.materials)
                if (b.first == mi) {
                    const auto id = static_cast<jlong>(m.materialIds[b.second]);
                    bool seen = false; for (auto x : ids) seen |= x == id;
                    if (!seen) ids.push_back(id);
                }
        auto out = env->NewLongArray(static_cast<jsize>(ids.size()));
        if (out != nullptr && !ids.empty()) env->SetLongArrayRegion(out, 0, static_cast<jsize>(ids.size()), ids.data());
        return out;
    } catch (const std::exception& error) { throwIo(env, error); return nullptr; }
}
extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_iosmaps_renderer_demo_TreeAssets_buildMesh(JNIEnv* env, jclass, jbyteArray dvas, jlong mapKey, jint lod,
        jlongArray materialIds, jintArray argb, jfloatArray rects) {
    try {
        if (dvas == nullptr || materialIds == nullptr || argb == nullptr || rects == nullptr) throw std::invalid_argument("Missing tree mesh input");
        const auto bytes = javaBytes(env, dvas);
        const jsize nm = env->GetArrayLength(materialIds);
        if (env->GetArrayLength(argb) != nm || env->GetArrayLength(rects) != nm * 4) throw std::invalid_argument("Tree colour count");
        std::vector<jlong> ids(static_cast<std::size_t>(nm)); std::vector<jint> cols(static_cast<std::size_t>(nm));
        std::vector<jfloat> rc(static_cast<std::size_t>(nm) * 4);
        if (nm > 0) { env->GetLongArrayRegion(materialIds, 0, nm, ids.data()); env->GetIntArrayRegion(argb, 0, nm, cols.data()); env->GetFloatArrayRegion(rects, 0, nm * 4, rc.data()); }
        if (env->ExceptionCheck()) return nullptr;
        const auto m = iosmaps::decode_dvas(bytes.data(), bytes.size());
        const int mi = mapIndexOf(m, static_cast<std::uint64_t>(mapKey));
        if (mi < 0) return nullptr;
        const auto& L = m.lods[static_cast<std::size_t>(std::max(0, std::min<int>(lod, static_cast<int>(m.lods.size()) - 1)))];
        std::vector<std::uint8_t> out;
        for (const auto& p : L.parts) {
            int mat = -1;
            for (const auto& b : p.materials) if (b.first == mi) mat = b.second;
            if (mat < 0) continue;
            std::uint32_t colour = 0xff808080u; const float* rect = nullptr;
            for (jsize i = 0; i < nm; ++i) if (static_cast<std::uint64_t>(ids[i]) == m.materialIds[static_cast<std::size_t>(mat)]) {
                colour = static_cast<std::uint32_t>(cols[i]);
                if (rc[i * 4 + 2] > 0.f && p.uvs.size() == p.positions.size() / 3 * 2) rect = &rc[i * 4];
            }
            for (auto vi : p.indices) {
                const std::size_t v = vi;
                for (int k = 0; k < 3; ++k) { float f = p.positions[v * 3 + k]; std::uint8_t raw[4]; std::memcpy(raw, &f, 4); out.insert(out.end(), raw, raw + 4); }
                for (int k = 0; k < 3; ++k) out.push_back(static_cast<std::uint8_t>(static_cast<std::int8_t>(std::lround(std::max(-1.f, std::min(1.f, p.normals[v * 3 + k])) * 127.f))));
                out.push_back(rect ? 127 : 0);
                out.push_back(static_cast<std::uint8_t>(colour >> 16)); out.push_back(static_cast<std::uint8_t>(colour >> 8));
                out.push_back(static_cast<std::uint8_t>(colour)); out.push_back(255);
                for (int k = 0; k < 2; ++k) {
                    const float f = rect ? rect[k] + std::max(0.f, std::min(1.f, p.uvs[v * 2 + k])) * rect[k + 2] : 0.f;
                    std::uint8_t raw[4]; std::memcpy(raw, &f, 4); out.insert(out.end(), raw, raw + 4);
                }
            }
        }
        if (out.empty()) return nullptr;
        auto result = env->NewByteArray(static_cast<jsize>(out.size()));
        if (result != nullptr) env->SetByteArrayRegion(result, 0, static_cast<jsize>(out.size()), reinterpret_cast<const jbyte*>(out.data()));
        return result;
    } catch (const std::exception& error) { throwIo(env, error); return nullptr; }
}
