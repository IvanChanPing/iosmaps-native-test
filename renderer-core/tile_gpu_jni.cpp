#include "tile_gpu_renderer.hpp"
#include "geometry_probe.hpp"
#include <jni.h>
#include <chrono>

namespace {
// Purpose: surface renderer failures through the existing Java/UI error route.
// Invocation: all JNI entry points below; no native exception crosses JNI.
// Contract: missing handles are errors; JNI allocation/copy exceptions stay pending.
// Verification: host syntax/signature review; Android linking is not yet compiled.
void fail(JNIEnv* env, const std::exception& error) {
    auto type = env->FindClass("java/lang/IllegalStateException");
    if (type) env->ThrowNew(type, error.what());
}
iosmaps::TileGpuRenderer& owner(jlong handle) {
    if (!handle) throw std::invalid_argument("Missing GPU renderer");
    return *reinterpret_cast<iosmaps::TileGpuRenderer*>(handle);
}

// Purpose: wake WHEN_DIRTY after CPU publication through the existing view callback.
// Invocation: one renderer-owned Runnable; writer invokes it outside all native locks.
// Contract: only JavaVM/global reference cross threads. Each worker obtains its own
// JNIEnv and detaches on exit; destroy joins first, then releases the global on its
// calling Java thread. Callback failure increments guPool wakeErrors, never disappears.
// Verification: JNI signatures/syntax and shutdown ownership review; Android callback
// delivery is part of the later CI phone phase.
struct GeometryWake {
    JavaVM* vm = nullptr;
    jobject runnable = nullptr;
    jmethodID run = nullptr;
    explicit GeometryWake(JNIEnv* env, jobject value) {
        env->GetJavaVM(&vm);
        auto type = env->GetObjectClass(value);
        if (type) { run = env->GetMethodID(type, "run", "()V"); env->DeleteLocalRef(type); }
        if (run) runnable = env->NewGlobalRef(value);
        if (!runnable) throw std::runtime_error("Geometry wake callback unavailable");
    }
    ~GeometryWake() {
        JNIEnv* env = nullptr;
        if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_OK) env->DeleteGlobalRef(runnable);
    }
    bool operator()() {
        struct Attachment {
            JavaVM* vm; JNIEnv* env = nullptr; bool attached = false;
            explicit Attachment(JavaVM* value) : vm(value) {
                if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_EDETACHED)
#if defined(__ANDROID__)
                    // Android NDK jni.h declares AttachCurrentThread(JNIEnv**, void*); desktop JDK uses void**.
                    attached = vm->AttachCurrentThread(&env, nullptr) == JNI_OK;
#else
                    attached = vm->AttachCurrentThread(reinterpret_cast<void**>(&env), nullptr) == JNI_OK;
#endif
            }
            ~Attachment() { if (attached) vm->DetachCurrentThread(); }
        };
        thread_local Attachment thread(vm);
        if (!thread.env) return false;
        thread.env->CallVoidMethod(runnable, run);
        if (thread.env->ExceptionCheck()) { thread.env->ExceptionClear(); return false; }
        return true;
    }
};
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_create(JNIEnv* env, jclass, jobject runnable) {
    try {
        auto wake = std::make_shared<GeometryWake>(env, runnable);
        auto renderer = std::make_unique<iosmaps::TileGpuRenderer>();
        renderer->setGeometryWake([wake] { return (*wake)(); });
        return reinterpret_cast<jlong>(renderer.release());
    }
    catch (const std::exception& error) { fail(env, error); return 0; }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_destroy(JNIEnv* env, jclass, jlong handle, jboolean current) {
    try { auto& value = owner(handle); value.release(current); delete &value; }
    catch (const std::exception& error) { fail(env, error); }
}
// Purpose: qualify ordinary storage in the actual context and expose one physical ledger.
// Invocation: onSurfaceCreated probe; per-job captured method; outer callback finally.
// Contract: probes restore state, names stay with their original backend, fences seal
// after every consumer. Capacity is a defer signal, never an empty adopted resource.
// Verification: native probe/pool tests, JNI syntax and Java declarations.
extern "C" JNIEXPORT jstring JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_probeGeometry(JNIEnv* env, jclass, jlong handle, jint method) {
    try { owner(handle); return env->NewStringUTF(iosmaps::probeGeometry(static_cast<unsigned>(method)).c_str()); }
    catch (const std::exception& error) { return env->NewStringUTF(error.what()); }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_setGeometryMethod(JNIEnv* env, jclass, jlong handle, jint method) {
    try { owner(handle).setGeometryMethod(static_cast<unsigned>(method)); }
    catch (const std::exception& error) { fail(env, error); }
}
// Purpose: revoke/join CPU writers before the platform destroys mapped storage.
// Invocation: EGLContextFactory.destroyContext, where no context may be current.
// Contract: CPU-only, no JNI refs or GL calls; normal uploads never join.
// Verification: teardown-during-fill host test and Java factory source review.
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_stopGeometryWriters(JNIEnv* env, jclass, jlong handle) {
    try { owner(handle).stopGeometryWriters(); }
    catch (const std::exception& error) { fail(env, error); }
}
extern "C" JNIEXPORT jlongArray JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_finishGeometryFrame(JNIEnv* env, jclass, jlong handle) {
    // Purpose: append physical shortage to the existing memory descriptor.
    // Invocation: callback finally, after every map/fade consumer.
    // Contract: fields0..14 unchanged; field15 consumes this callback's maximum
    // shortage. Queue-pending alone is not physical pressure. No GPU wait here.
    // Verification: host C++ syntax and native recovery/JVM admission cases.
    try {
        auto& renderer = owner(handle);
        const bool pending = renderer.finishGeometryFrame();
        const auto& s = renderer.geometryStats();
        const jlong values[] = {static_cast<jlong>(s.committed), static_cast<jlong>(s.live), static_cast<jlong>(s.retired),
            static_cast<jlong>(s.allocations), static_cast<jlong>(s.updates), static_cast<jlong>(s.maps),
            static_cast<jlong>(s.unmaps), static_cast<jlong>(s.reuses), pending, s.waitError,
            static_cast<jlong>(s.copiedBytes), static_cast<jlong>(s.workerNanos), static_cast<jlong>(s.submitted),
            static_cast<jlong>(renderer.geometryWakeErrors()), static_cast<jlong>(s.capacityDefers),
            static_cast<jlong>(renderer.takeGeometryShortfall()),
            // fields 16..19: method 3 submitted/adopted/failed, method 4 AHB slabs created
            static_cast<jlong>(s.sharedSubmitted), static_cast<jlong>(s.sharedAdopted),
            static_cast<jlong>(s.sharedFailures), static_cast<jlong>(s.hardwareSlabs)};
        auto result = env->NewLongArray(20);
        if (result) env->SetLongArrayRegion(result, 0, 20, values);
        return result;
    } catch (const std::exception& error) { fail(env, error); return nullptr; }
}
extern "C" JNIEXPORT jlong JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_add(JNIEnv* env, jclass, jlong handle, jbyteArray vertices,
        jbyteArray indices, jboolean wide, jboolean stroke) {
    try {
        // Compact layout from TilePath (Claude 2026-12-01): one copy each straight into the upload buffers.
        if (!vertices) throw std::invalid_argument("Missing tile vertices");
        jsize size = env->GetArrayLength(vertices);
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
        if (size > 0) env->GetByteArrayRegion(vertices, 0, size, reinterpret_cast<jbyte*>(bytes.data()));
        std::vector<std::uint8_t> index;
        if (indices) {
            jsize count = env->GetArrayLength(indices);
            index.resize(static_cast<std::size_t>(count));
            if (count > 0) env->GetByteArrayRegion(indices, 0, count, reinterpret_cast<jbyte*>(index.data()));
        }
        if (env->ExceptionCheck()) return 0;
        auto& value = owner(handle);
        const auto id = value.add(std::move(bytes), std::move(index), wide == JNI_TRUE, stroke == JNI_TRUE);
        value.tryUpload(id);   // pending CPU fill keeps this ID private until descriptor readiness
        return static_cast<jlong>(id);
    } catch (const std::exception& error) { fail(env, error); return 0; }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_remove(JNIEnv* env, jclass, jlong handle, jlong item) {
    try { owner(handle).remove(static_cast<std::uint64_t>(item)); }
    catch (const std::exception& error) { fail(env, error); }
}
// Purpose: immutable ready-allocation descriptor for the central Java job owner.
// Invocation: immediately after any successful geometry add; never for textures.
// Contract: v1 = id, backend, vertex name/base/bytes, index name/base/bytes,
// vertex revision, index revision. Context/content/selection live in the Java job.
// Descriptor allocation failure rolls back the native candidate before returning.
// Verification: JNI signature/syntax and native allocation host tests.
extern "C" JNIEXPORT jlongArray JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_describeAllocation(JNIEnv* env, jclass, jlong handle, jlong item) {
    try {
        auto& value = owner(handle);
        if (!value.tryUpload(static_cast<std::uint64_t>(item))) return nullptr;
        const auto a = value.allocation(static_cast<std::uint64_t>(item));
        const jlong fields[] = {static_cast<jlong>(a.id), a.vertices.backend, a.vertices.name,
            static_cast<jlong>(a.vertices.offset), static_cast<jlong>(a.vertices.length), a.indices.name,
            static_cast<jlong>(a.indices.offset), static_cast<jlong>(a.indices.length),
            static_cast<jlong>(a.vertices.revision), static_cast<jlong>(a.indices.revision)};
        auto result = env->NewLongArray(10);
        if (result) env->SetLongArrayRegion(result, 0, 10, fields);
        if (env->ExceptionCheck()) { value.remove(item); return nullptr; }
        return result;
    } catch (const std::exception& error) { fail(env, error); return nullptr; }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_begin(JNIEnv* env, jclass, jlong handle, jint width, jint height) {
    try { owner(handle).begin(width, height); }
    catch (const std::exception& error) { fail(env, error); }
}
// Purpose: give the final label probes the exact camera that produced shared scene depth.
// Invocation: GL thread after begin/draw; copies 16 column-major floats, never rebuilds projection.
// Contract: caller owns the destination; failures use the existing map status/uploader path.
// Verification: JNI signature/source check; host and APK linking establish their separate boundaries.
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_copyCamera(JNIEnv* env, jclass, jlong handle, jfloatArray matrix) {
    try {
        if (!matrix || env->GetArrayLength(matrix) != 16) throw std::invalid_argument("Camera matrix length");
        env->SetFloatArrayRegion(matrix, 0, 16, owner(handle).cameraPx());
    } catch (const std::exception& error) { fail(env, error); }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_beginLayer(JNIEnv* env, jclass, jlong handle, jint width, jint height) {
    try { owner(handle).beginLayer(width, height); }
    catch (const std::exception& error) { fail(env, error); }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_endLayer(JNIEnv* env, jclass, jlong handle) {
    try { owner(handle).endLayer(); }
    catch (const std::exception& error) { fail(env, error); }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_composite(JNIEnv* env, jclass, jlong handle, jfloat alpha,
        jfloat tx, jfloat ty, jfloat unit, jfloat left, jfloat bottom, jfloat right, jfloat top) {
    try { const float clip[] = {left, bottom, right, top}; owner(handle).composite(alpha, tx, ty, unit, clip); }
    catch (const std::exception& error) { fail(env, error); }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_groundTile(JNIEnv* env, jclass, jlong handle,
        jfloat tx, jfloat ty, jfloat unit, jfloat left, jfloat bottom, jfloat right, jfloat top, jint color) {
    try {
        const float clip[] = {left, bottom, right, top};
        owner(handle).groundTile(tx, ty, unit, clip, static_cast<std::uint32_t>(color));
    } catch (const std::exception& error) { fail(env, error); }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_draw(JNIEnv* env, jclass, jlong handle, jlong item,
        jfloat tx, jfloat ty, jfloat unit, jfloat left, jfloat bottom, jfloat right, jfloat top,
        jfloat radius, jint color, jfloat a, jfloat b, jfloat c, jfloat stripes, jboolean direct) {
    try {
        const float clip[] = {left, bottom, right, top}, stripe[] = {a, b, c, stripes};
        owner(handle).draw(static_cast<std::uint64_t>(item), tx, ty, unit, clip, radius,
                           static_cast<std::uint32_t>(color), stripe, direct == JNI_TRUE);
    } catch (const std::exception& error) { fail(env, error); }
}
// Purpose: minimal detailed-surface JNI: immutable six-float triangle vertices in,
// retained resource ID out; drawing changes uniforms only. Invocation: 3D pass.
// Contract: float tile XYZ never enters the decimetre building format. Exceptions
// use the existing renderer failure route; Java LRU owns remove/context-loss.
// Verification: host native/JNI syntax and real-data GLES checks; Android UI separate.
extern "C" JNIEXPORT jlong JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_addDetailed(JNIEnv* env, jclass, jlong handle, jbyteArray vertices) {
    try {
        if (!vertices) throw std::invalid_argument("Missing detailed vertices");
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(env->GetArrayLength(vertices)));
        if (!bytes.empty()) env->GetByteArrayRegion(vertices, 0, static_cast<jsize>(bytes.size()), reinterpret_cast<jbyte*>(bytes.data()));
        if (env->ExceptionCheck()) return 0;
        auto& value = owner(handle);
        const auto id = value.addDetailed(std::move(bytes)); value.tryUpload(id);
        return static_cast<jlong>(id);
    } catch (const std::exception& error) { fail(env, error); return 0; }
}
// Purpose: iOS ground material raster upload (Claude 2026-12-07): decoded style-58 tag-155 chapter bytes in,
// retained GL_R8 index-texture resource ID out. Invocation: Java upload budget, GL thread. Contract: decode errors use
// the existing renderer failure route; Java LRU owns remove/context loss. Verification: decoder host-exact; GL on device.
extern "C" JNIEXPORT jlong JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_addGround(JNIEnv* env, jclass, jlong handle, jbyteArray chapter) {
    try {
        if (!chapter) throw std::invalid_argument("Missing ground chapter");
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(env->GetArrayLength(chapter)));
        if (!bytes.empty()) env->GetByteArrayRegion(chapter, 0, static_cast<jsize>(bytes.size()), reinterpret_cast<jbyte*>(bytes.data()));
        if (env->ExceptionCheck()) return 0;
        return static_cast<jlong>(owner(handle).addGround(bytes));
    } catch (const std::exception& error) { fail(env, error); return 0; }
}
// ground = 0 keeps the flat stylesheet colour; otherwise colours holds 4 floats (r, g, b, a) per material stack.
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_drawDetailed(JNIEnv* env, jclass, jlong handle, jlong item,
        jfloat tx, jfloat ty, jfloat unit, jfloat left, jfloat bottom, jfloat right, jfloat top,
        jfloat radius, jint color, jfloat a, jfloat b, jfloat c, jfloat stripe,
        jfloat factor, jfloat minimum, jfloat maximum, jlong ground, jfloatArray colours,
        jfloat groundSpan, jfloat groundCol, jfloat groundRow) {
    try {
        const float clip[] = {left,bottom,right,top}, mapping[] = {a,b,c,stripe}, steep[] = {factor,minimum,maximum};
        const float cell[] = {groundSpan, groundCol, groundRow};   // GroundRaster span/col/row (ancestor raster cell)
        if (ground != 0 && (groundSpan < 1 || groundCol < 0 || groundRow < 0 || groundCol >= groundSpan || groundRow >= groundSpan))
            throw std::invalid_argument("Ground raster cell");
        std::vector<float> table;
        if (ground != 0) {
            if (!colours) throw std::invalid_argument("Missing ground colours");
            table.resize(static_cast<std::size_t>(env->GetArrayLength(colours)));
            if (table.empty() || table.size() % 4 != 0) throw std::invalid_argument("Ground colour table");
            env->GetFloatArrayRegion(colours, 0, static_cast<jsize>(table.size()), table.data());
            if (env->ExceptionCheck()) return;
        }
        owner(handle).drawDetailed(static_cast<std::uint64_t>(item),tx,ty,unit,clip,radius,color,mapping,steep,
                                   static_cast<std::uint64_t>(ground), table.empty() ? nullptr : table.data(),
                                   static_cast<int>(table.size() / 4), cell);
    } catch (const std::exception& error) { fail(env,error); }
}
// 3D buildings (Claude 2026-12-01): retain/upload one building mesh, draw it, close the building pass.
extern "C" JNIEXPORT jlong JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_addBuildings(JNIEnv* env, jclass, jlong handle, jbyteArray vertices, jboolean terrain) {
    try {
        if (!vertices) throw std::invalid_argument("Missing building vertices");
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(env->GetArrayLength(vertices)));
        if (!bytes.empty()) env->GetByteArrayRegion(vertices, 0, static_cast<jsize>(bytes.size()), reinterpret_cast<jbyte*>(bytes.data()));
        if (env->ExceptionCheck()) return 0;
        auto& value = owner(handle);
        const auto id = value.addBuildings(std::move(bytes), terrain == JNI_TRUE);
        value.tryUpload(id);
        return static_cast<jlong>(id);
    } catch (const std::exception& error) { fail(env, error); return 0; }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_drawBuildings(JNIEnv* env, jclass, jlong handle, jlong item,
        jfloat tx, jfloat ty, jfloat unit, jfloat lift, jintArray colours) {
    // Purpose: material uniforms only, never vertex mutation. Invocation: 3D GL pass.
    // Contract: null palette preserves old colour; copied JNI arrays have no retained refs.
    // Verification: host native/JNI syntax and exact fixture colour checks.
    try {
        std::vector<jint> values(colours ? env->GetArrayLength(colours) : 0);
        if (!values.empty()) env->GetIntArrayRegion(colours, 0, values.size(), values.data());
        if (env->ExceptionCheck()) return;
        owner(handle).drawBuildings(static_cast<std::uint64_t>(item), tx, ty, unit, lift,
                                    std::vector<std::uint32_t>(values.begin(), values.end()));
    }
    catch (const std::exception& error) { fail(env, error); }
}
extern "C" JNIEXPORT jlongArray JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_buildingMaterials(JNIEnv* env, jclass, jlong handle, jlong item) {
    try {
        const auto& ids = owner(handle).buildingMaterials(item);
        std::vector<jlong> values(ids.begin(), ids.end());
        auto out = env->NewLongArray(values.size());
        if (out && !values.empty()) env->SetLongArrayRegion(out, 0, values.size(), values.data());
        return out;
    } catch (const std::exception& error) { fail(env, error); return nullptr; }
}
// Purpose: one live diffuse/AO uniform contract for both 3D geometry programs.
// Invocation: GL thread before a tile's detailed/building draws. Contract: twelve
// finite scalars, no retained Java references; invalid input uses renderer error path.
// Verification: host JNI syntax and common GLES shader tests.
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_setDaVinciLighting(JNIEnv* env, jclass, jlong handle, jfloatArray values) {
    try {
        const jsize count = values ? env->GetArrayLength(values) : 0;
        if (count != 12 && count != 15 && count != 16) throw std::invalid_argument("DaVinci uniform count");
        float v[16] = {}; env->GetFloatArrayRegion(values,0,count,v);
        if (env->ExceptionCheck()) return;
        for (float f : v) if (!std::isfinite(f)) throw std::invalid_argument("Nonfinite DaVinci uniform");
        iosmaps::DaVinciLighting light;
        light.azimuth=v[0]; light.altitude=v[1];
        for(int k=0;k<3;++k){light.direct[k]=v[2+k];light.ambient[k]=v[5+k];}
        light.aoRadius=std::max(0.f,v[8]);light.aoIntensity=std::clamp(v[9],0.f,1.f);
        light.enabled=v[10]>0;light.aoEnabled=v[11]>0;
        if(count==15){light.flatLook=v[12]>0;light.flatAmbient=std::clamp(v[13],0.f,2.f);light.flatSun=std::clamp(v[14],0.f,2.f);}
        if(count==16) light.groundRelative=v[15]>0.5f;
        owner(handle).setDaVinciLighting(light);
    } catch (const std::exception& error) { fail(env,error); }
}
// iOS 3D trees (Claude 2026-12-04): retained tree meshes (20 B/vertex, TreeAssets.buildMesh) and per-tile instance
// lists (24 B/instance), drawn instanced inside the building pass (TileGpuRenderer::drawTrees).
extern "C" JNIEXPORT jlong JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_addTreeMesh(JNIEnv* env, jclass, jlong handle, jbyteArray vertices, jbyteArray atlas) {
    try {
        if (!vertices) throw std::invalid_argument("Missing tree vertices");
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(env->GetArrayLength(vertices)));
        if (!bytes.empty()) env->GetByteArrayRegion(vertices, 0, static_cast<jsize>(bytes.size()), reinterpret_cast<jbyte*>(bytes.data()));
        std::vector<std::uint8_t> astc(atlas ? static_cast<std::size_t>(env->GetArrayLength(atlas)) : 0);
        if (!astc.empty()) env->GetByteArrayRegion(atlas, 0, static_cast<jsize>(astc.size()), reinterpret_cast<jbyte*>(astc.data()));
        if (env->ExceptionCheck()) return 0;
        auto& value = owner(handle);
        const auto id = value.addTreeMesh(std::move(bytes), std::move(astc));
        value.tryUpload(id);
        return static_cast<jlong>(id);
    } catch (const std::exception& error) { fail(env, error); return 0; }
}
extern "C" JNIEXPORT jlong JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_addTreeInstances(JNIEnv* env, jclass, jlong handle, jbyteArray instances) {
    try {
        if (!instances) throw std::invalid_argument("Missing tree instances");
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(env->GetArrayLength(instances)));
        if (!bytes.empty()) env->GetByteArrayRegion(instances, 0, static_cast<jsize>(bytes.size()), reinterpret_cast<jbyte*>(bytes.data()));
        if (env->ExceptionCheck()) return 0;
        auto& value = owner(handle);
        const auto id = value.addTreeInstances(std::move(bytes), true);
        value.tryUpload(id);
        return static_cast<jlong>(id);
    } catch (const std::exception& error) { fail(env, error); return 0; }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_drawTrees(JNIEnv* env, jclass, jlong handle, jlong mesh, jlong instances,
        jfloat tx, jfloat ty, jfloat unit, jfloat lift, jboolean textured, jboolean terrain, jfloat ambient, jfloat sun) {
    try { owner(handle).drawTrees(static_cast<std::uint64_t>(mesh), static_cast<std::uint64_t>(instances), tx, ty, unit, lift, textured == JNI_TRUE, terrain == JNI_TRUE,
                                  std::clamp(static_cast<float>(ambient), 0.f, 2.f), std::clamp(static_cast<float>(sun), 0.f, 2.f)); }
    catch (const std::exception& error) { fail(env, error); }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_endBuildings(JNIEnv* env, jclass, jlong handle) {
    try { owner(handle).endBuildings(); }
    catch (const std::exception& error) { fail(env, error); }
}
// Camera pitch + iOS Flyover (Claude 2026-12-01): pitch radians for the next begin(); load the prebaked Flyover scene
// (mesh 20 B/vertex, splats 28 B/vertex, info = width,height,start,count per atlas, rgba = one RGBA8 array per atlas);
// draw it after the 2D tiles with the frame's camera.
namespace {
std::vector<std::uint8_t> copyBytes(JNIEnv* env, jbyteArray array) {
    if (!array) throw std::invalid_argument("Missing Flyover bytes");
    std::vector<std::uint8_t> out(static_cast<std::size_t>(env->GetArrayLength(array)));
    if (!out.empty()) env->GetByteArrayRegion(array, 0, static_cast<jsize>(out.size()), reinterpret_cast<jbyte*>(out.data()));
    return out;
}
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_setBearing(JNIEnv* env, jclass, jlong handle, jfloat radians) {
    try { owner(handle).setBearing(radians); }
    catch (const std::exception& error) { fail(env, error); }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_setPitch(JNIEnv* env, jclass, jlong handle, jfloat radians) {
    try { owner(handle).setPitch(radians); }
    catch (const std::exception& error) { fail(env, error); }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_loadFlyover(JNIEnv* env, jclass, jlong handle, jbyteArray mesh,
        jbyteArray splats, jintArray info, jobjectArray rgba) {
    try {
        auto meshBytes = copyBytes(env, mesh), splatBytes = copyBytes(env, splats);
        if (!info || !rgba) throw std::invalid_argument("Missing Flyover atlases");
        const jsize count = env->GetArrayLength(rgba);
        if (env->GetArrayLength(info) != count * 4) throw std::invalid_argument("Flyover atlas info length");
        std::vector<jint> values(static_cast<std::size_t>(count) * 4);
        env->GetIntArrayRegion(info, 0, count * 4, values.data());
        std::vector<iosmaps::FlyoverAtlas> atlases(static_cast<std::size_t>(count));
        for (jsize i = 0; i < count; ++i) {
            auto& a = atlases[static_cast<std::size_t>(i)];
            a.width = values[i * 4]; a.height = values[i * 4 + 1]; a.start = values[i * 4 + 2]; a.count = values[i * 4 + 3];
            auto element = static_cast<jbyteArray>(env->GetObjectArrayElement(rgba, i));
            a.rgba = copyBytes(env, element);
            env->DeleteLocalRef(element);
        }
        if (env->ExceptionCheck()) return;
        owner(handle).loadFlyover(meshBytes, splatBytes, std::move(atlases));
    } catch (const std::exception& error) { fail(env, error); }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_drawFlyover(JNIEnv* env, jclass, jlong handle,
        jfloat tx, jfloat ty, jfloat ppm, jfloat ground) {
    try { owner(handle).drawFlyover(tx, ty, ppm, ground); }
    catch (const std::exception& error) { fail(env, error); }
}
// LIVE iOS Flyover (Claude 5zer 2026-12-02): one call per streamed tile. meshes[i] = counts[i] corners x 20 bytes
// (east, north, height, u, v f32 LE), atlases[i] = RGBA8 of size wh[2i] x wh[2i+1]; splats = splatVerts x 20 bytes;
// groups = 6 floats per splat layer. Returns the tile id (0 + pending IllegalStateException on failure).
extern "C" JNIEXPORT jlong JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_addLiveFlyover(JNIEnv* env, jclass, jlong handle, jobjectArray meshes,
        jintArray counts, jobjectArray atlases, jintArray wh, jbyteArray splats, jint splatVerts, jfloatArray groups,
        jobjectArray planesY, jobjectArray planesUv, jfloatArray color) {
    try {
        // Purpose: consume the existing hardware decoder's tight, direct Y/UV buffers without Java RGBA expansion.
        // Invocation: NativeGpuRenderer.addLiveFlyover on GL thread. Contract: all lengths validated before native
        // copies; either planes or RGBA per part, with original geometry/alpha and complete mip chains retained.
        // Verification: host JNI syntax, real-atlas GL parity and Android bridge compile; phone timing pending.
        if (!meshes || !counts || !atlases || !wh || !groups || !planesY || !planesUv || !color) throw std::invalid_argument("Missing live Flyover arrays");
        const jsize n = env->GetArrayLength(meshes);
        if (env->GetArrayLength(counts) != n || env->GetArrayLength(atlases) != n || env->GetArrayLength(wh) != 2 * n ||
            env->GetArrayLength(planesY) != n || env->GetArrayLength(planesUv) != n || env->GetArrayLength(color) != 11 * n)
            throw std::invalid_argument("Live Flyover part arrays disagree");
        std::vector<jint> c(static_cast<std::size_t>(n)), d(static_cast<std::size_t>(2 * n));
        if (n > 0) { env->GetIntArrayRegion(counts, 0, n, c.data()); env->GetIntArrayRegion(wh, 0, 2 * n, d.data()); }
        std::vector<iosmaps::LiveFlyoverPart> parts(static_cast<std::size_t>(n));
        for (jsize i = 0; i < n; ++i) {
            auto& p = parts[static_cast<std::size_t>(i)];
            p.vertexCount = c[static_cast<std::size_t>(i)];
            p.width = d[static_cast<std::size_t>(2 * i)]; p.height = d[static_cast<std::size_t>(2 * i + 1)];
            auto m = static_cast<jbyteArray>(env->GetObjectArrayElement(meshes, i));
            p.verts = copyBytes(env, m); env->DeleteLocalRef(m);
            auto y = env->GetObjectArrayElement(planesY, i);
            auto uv = env->GetObjectArrayElement(planesUv, i);
            if (y || uv) {
                const jlong pixels = static_cast<jlong>(p.width) * p.height;
                if (!y || !uv || p.width <= 0 || p.height <= 0 || pixels > 0x1fffffff)
                    throw std::invalid_argument("Live Flyover YUV dimensions");
                const jlong chroma = static_cast<jlong>((p.width + 1) / 2) * ((p.height + 1) / 2) * 2;
                const auto* yp = static_cast<const std::uint8_t*>(env->GetDirectBufferAddress(y));
                const auto* up = static_cast<const std::uint8_t*>(env->GetDirectBufferAddress(uv));
                if (!yp || !up || env->GetDirectBufferCapacity(y) < pixels || env->GetDirectBufferCapacity(uv) < chroma)
                    throw std::invalid_argument("Live Flyover requires complete direct YUV buffers");
                p.y.assign(yp, yp + pixels); p.uv.assign(up, up + chroma);
                env->GetFloatArrayRegion(color, 11 * i, 9, p.matrix.data());
                env->GetFloatArrayRegion(color, 11 * i + 9, 2, p.range.data());
            } else {
                auto a = static_cast<jbyteArray>(env->GetObjectArrayElement(atlases, i));
                p.rgba = copyBytes(env, a); env->DeleteLocalRef(a);
            }
            if (y) env->DeleteLocalRef(y);
            if (uv) env->DeleteLocalRef(uv);
        }
        std::vector<std::uint8_t> splatBytes = splats ? copyBytes(env, splats) : std::vector<std::uint8_t>();
        std::vector<float> g(static_cast<std::size_t>(env->GetArrayLength(groups)));
        if (!g.empty()) env->GetFloatArrayRegion(groups, 0, static_cast<jsize>(g.size()), g.data());
        if (env->ExceptionCheck()) return 0;
        return static_cast<jlong>(owner(handle).addLive(std::move(parts), splatBytes, splatVerts, g));
    } catch (const std::exception& error) { fail(env, error); return 0; }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_removeLiveFlyover(JNIEnv* env, jclass, jlong handle, jlong id) {
    try { owner(handle).removeLive(static_cast<std::uint64_t>(id)); }
    catch (const std::exception& error) { fail(env, error); }
}
extern "C" JNIEXPORT jlong JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_liveFlyoverBytes(JNIEnv* env, jclass, jlong handle, jlong id) {
    try { return static_cast<jlong>(owner(handle).liveBytes(static_cast<std::uint64_t>(id))); }
    catch (const std::exception& error) { fail(env, error); return 0; }
}
// ids: tile ids; params: 9 floats per id (tx, ty, ppm, dz, alpha, clip x0 y0 x1 y1). Returns tiles still waiting for a
// splat re-sort (high 32 bits) and re-sorts done this frame (low 32 bits).
extern "C" JNIEXPORT jlong JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_drawLiveFlyover(JNIEnv* env, jclass, jlong handle, jlongArray ids,
        jfloatArray params, jint count, jfloat sortRel, jfloat sortBudgetMs) {
    try {
        if (!ids || !params) throw std::invalid_argument("Missing live Flyover draw arrays");
        if (count < 0 || env->GetArrayLength(ids) < count || env->GetArrayLength(params) < count * 9)
            throw std::invalid_argument("Live Flyover draw arrays too short");
        std::vector<jlong> i(static_cast<std::size_t>(count)); std::vector<float> p(static_cast<std::size_t>(count) * 9);
        if (count > 0) { env->GetLongArrayRegion(ids, 0, count, i.data()); env->GetFloatArrayRegion(params, 0, count * 9, p.data()); }
        std::vector<std::uint64_t> u(i.begin(), i.end());
        auto& r = owner(handle);
        const int pending = r.drawLive(u.data(), p.data(), count, sortRel, sortBudgetMs);
        return (static_cast<jlong>(pending) << 32) | static_cast<jlong>(r.liveSorts());
    } catch (const std::exception& error) { fail(env, error); return 0; }
}
// Perf trace (Claude 2026-12-01, DEBUG): draws of the current frame, direct in the high 32 bits, stencil low.
extern "C" JNIEXPORT jlong JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_stats(JNIEnv* env, jclass, jlong handle) {
    try {
        auto& value = owner(handle);
        return (static_cast<jlong>(value.directDraws) << 32) | static_cast<jlong>(value.stencilDraws & 0xffffffffu);
    } catch (const std::exception& error) { fail(env, error); return 0; }
}

// DEBUG GPU upload benchmark (Claude 2026-12-01): one synthetic buffer of `bytes`, on the GL thread.
// [0] = glBufferData call time, [1] = through glFinish (driver finished the transfer it queued). ns.
extern "C" JNIEXPORT jlongArray JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_bench(JNIEnv* env, jclass, jint bytes) {
    std::vector<std::uint8_t> data(static_cast<std::size_t>(bytes), 7);
    GLuint name = 0; glGenBuffers(1, &name); glBindBuffer(GL_ARRAY_BUFFER, name); glFinish();
    auto t0 = std::chrono::steady_clock::now();
    glBufferData(GL_ARRAY_BUFFER, bytes, data.data(), GL_STATIC_DRAW);
    auto t1 = std::chrono::steady_clock::now();
    glFinish();
    auto t2 = std::chrono::steady_clock::now();
    glDeleteBuffers(1, &name);
    jlong out[2] = {std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count(),
                    std::chrono::duration_cast<std::chrono::nanoseconds>(t2 - t0).count()};
    jlongArray result = env->NewLongArray(2);
    if (result) env->SetLongArrayRegion(result, 0, 2, out);
    return result;
}
