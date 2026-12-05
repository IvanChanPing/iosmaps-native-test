#include "tile_gpu_renderer.hpp"
#include <jni.h>
#include <chrono>

namespace {
// Purpose: surface renderer failures through the existing Java/UI error route.
// Invocation: all JNI entry points below; no native exception crosses JNI.
// Contract: missing handles are errors; JNI allocation/copy exceptions stay pending.
// Verification: host syntax/signature review; Android linking is not yet compiled.
void fail(JNIEnv* env, const std::exception& error) {
    auto type = env->FindClass(dynamic_cast<const std::logic_error*>(&error)
            ? "java/lang/IllegalArgumentException" : "java/lang/IllegalStateException");
    if (type) env->ThrowNew(type, error.what());
}
iosmaps::TileGpuRenderer& owner(jlong handle) {
    if (!handle) throw std::invalid_argument("Missing GPU renderer");
    return *reinterpret_cast<iosmaps::TileGpuRenderer*>(handle);
}
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_create(JNIEnv* env, jclass) {
    try { return reinterpret_cast<jlong>(new iosmaps::TileGpuRenderer()); }
    catch (const std::exception& error) { fail(env, error); return 0; }
}
// Purpose: fixed-storage 3D observation through the existing Java DiagLog uploader.
// Invocation: GL frame/stage boundaries; labels pass actual batch counts.
// Contract: no retained Java arrays, strings only at 1 Hz, MAP disables the observer.
// Verification: JNI host syntax and production EGL verifier comparisons.
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_diagnosticsBegin(JNIEnv* env,jclass,jlong handle,jboolean enabled) {
    try{owner(handle).diagnosticsBegin(enabled);}catch(const std::exception& e){fail(env,e);}
}
extern "C" JNIEXPORT jint JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_diagnosticsStage(JNIEnv* env,jclass,jlong handle,jint stage,jboolean probe) {
    try{auto& d=owner(handle).diagnostics;if(probe)d.probe();return d.enter(stage);}catch(const std::exception& e){fail(env,e);return 15;}
}
extern "C" JNIEXPORT jstring JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_diagnosticsEnd(JNIEnv* env,jclass,jlong handle,jlong labelDraws,jlong labelTriangles,jint labelErrors) {
    try{auto& r=owner(handle);r.diagnostics.addCounts(iosmaps::ShadeDiagnostics::Label,labelDraws,labelTriangles);
        r.diagnostics.errors[iosmaps::ShadeDiagnostics::Label]|=labelErrors;
        auto s=r.diagnosticsEnd();return s.empty()?nullptr:env->NewStringUTF(s.c_str());}catch(const std::exception& e){fail(env,e);return nullptr;}
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_destroy(JNIEnv* env, jclass, jlong handle, jboolean current) {
    try { auto& value = owner(handle); value.release(current); delete &value; }
    catch (const std::exception& error) { fail(env, error); }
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
        value.uploadNow(id);   // real GL transfer happens here, inside the Java upload budget
        return static_cast<jlong>(id);
    } catch (const std::exception& error) { fail(env, error); return 0; }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_remove(JNIEnv* env, jclass, jlong handle, jlong item) {
    try { owner(handle).remove(static_cast<std::uint64_t>(item)); }
    catch (const std::exception& error) { fail(env, error); }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_begin(JNIEnv* env, jclass, jlong handle, jint width, jint height) {
    try { owner(handle).begin(width, height); }
    catch (const std::exception& error) { fail(env, error); }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_saveOptionalState(JNIEnv* env,jclass,jlong handle) {
    try{owner(handle).saveOptionalState();}catch(const std::exception& error){fail(env,error);}
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_restoreOptionalState(JNIEnv* env,jclass,jlong handle,jboolean failed) {
    try{owner(handle).restoreOptionalState(failed);}catch(const std::exception& error){fail(env,error);}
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
// Purpose: detailed-surface JNI: immutable XYZ/expansion plus optional float2 UVs,
// or one counted-XYZ ribbon group whose topology/UVs are generated natively,
// retained resource ID out; drawing changes uniforms only. Invocation: 3D pass.
// Contract: float tile XYZ never enters the decimetre building format. Exceptions
// use the existing renderer failure route; Java LRU owns remove/context-loss.
// Verification: host native/JNI syntax and real-data GLES checks; Android UI separate.
extern "C" JNIEXPORT jlong JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_addDetailed(JNIEnv* env, jclass, jlong handle, jbyteArray vertices, jfloatArray uv, jboolean ribbon) {
    try {
        if (!vertices) throw std::invalid_argument("Missing detailed vertices");
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(env->GetArrayLength(vertices)));
        if (!bytes.empty()) env->GetByteArrayRegion(vertices, 0, static_cast<jsize>(bytes.size()), reinterpret_cast<jbyte*>(bytes.data()));
        std::vector<float> coords(uv?env->GetArrayLength(uv):0);
        if(!coords.empty())env->GetFloatArrayRegion(uv,0,coords.size(),coords.data());
        if (env->ExceptionCheck()) return 0;
        auto& value = owner(handle);
        const auto id = ribbon ? value.addRibbon(std::move(bytes)) : value.addDetailed(std::move(bytes),coords); value.uploadNow(id);
        return static_cast<jlong>(id);
    } catch (const std::exception& error) { fail(env, error); return 0; }
}
// Purpose: live ribbon layout shared by colour, shadow and camera-depth draws.
// Contract: native validates finite values; JNI retains no references. Host GLES tested.
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_ribbonStyle(JNIEnv* env,jclass,jlong handle,jlong item,
        jfloat width,jfloat units,jfloat scale,jfloat elevation,jfloat epsilon,jboolean textured) {
    try { owner(handle).ribbonStyle(item,width,units,scale,elevation,epsilon,textured); }
    catch(const std::exception& error){fail(env,error);}
}
// Purpose: upload decoded ground RGBA/factor under the renderer's existing GL budget.
// Invocation: receiver preparation. Contract: no retained JNI refs or image decode;
// all four finite factor channels survive. Verification: host JNI syntax/GLES probes.
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_surfaceMaterial(JNIEnv* env,jclass,jlong handle,jlong item,
        jfloatArray factor,jbyteArray pixels,jint width,jint height,jfloat ssao,jlong image) {
    try {
        if(!factor||env->GetArrayLength(factor)!=4)throw std::invalid_argument("Ground factor length");
        float f[4];env->GetFloatArrayRegion(factor,0,4,f);
        for(float v:f)if(!std::isfinite(v))throw std::invalid_argument("Nonfinite ground factor");
        std::vector<std::uint8_t> data(pixels?env->GetArrayLength(pixels):0);
        if(!data.empty())env->GetByteArrayRegion(pixels,0,data.size(),reinterpret_cast<jbyte*>(data.data()));
        if(env->ExceptionCheck())return;
        if(!std::isfinite(ssao))throw std::invalid_argument("Nonfinite material SSAO");
        owner(handle).surfaceMaterial(item,f,data,width,height,ssao,static_cast<std::uint64_t>(image));
    }catch(const std::exception& error){fail(env,error);}
}
// Purpose/invocation: expose native shared residency to the existing Java GPU LRU.
// Contract: GL-thread only, unique bytes and once-only optional failure diagnostics.
// Verification: JNI syntax plus native texture accounting host probe.
extern "C" JNIEXPORT jlong JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_materialTextureBytes(JNIEnv* env,jclass,jlong handle) {
    try{return owner(handle).materialTextureBytes();}catch(const std::exception& error){fail(env,error);return 0;}
}
extern "C" JNIEXPORT jboolean JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_hasSurfaceTexture(JNIEnv* env,jclass,jlong handle,jlong image) {
    try{return owner(handle).hasSurfaceTexture(image);}catch(const std::exception& error){fail(env,error);return false;}
}
extern "C" JNIEXPORT jstring JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_takeMaterialReport(JNIEnv* env,jclass,jlong handle) {
    try{auto report=owner(handle).takeMaterialReport();return report.empty()?nullptr:env->NewStringUTF(report.c_str());}
    catch(const std::exception& error){fail(env,error);return nullptr;}
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_drawDetailed(JNIEnv* env, jclass, jlong handle, jlong item,
        jfloat tx, jfloat ty, jfloat unit, jfloat left, jfloat bottom, jfloat right, jfloat top,
        jfloat radius, jint color, jfloat a, jfloat b, jfloat c, jfloat stripe,
        jfloat factor, jfloat minimum, jfloat maximum) {
    try {
        const float clip[] = {left,bottom,right,top}, mapping[] = {a,b,c,stripe}, steep[] = {factor,minimum,maximum};
        owner(handle).drawDetailed(static_cast<std::uint64_t>(item),tx,ty,unit,clip,radius,color,mapping,steep);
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
        value.uploadNow(id);
        return static_cast<jlong>(id);
    } catch (const std::exception& error) { fail(env, error); return 0; }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_drawBuildings(JNIEnv* env, jclass, jlong handle, jlong item,
        jfloat tx, jfloat ty, jfloat unit, jfloat lift, jfloatArray factors, jfloatArray ssao) {
    // Purpose: material uniforms only, never vertex mutation. Invocation: 3D GL pass.
    // Contract: null palette preserves old colour; presence plus float RGBA preserves
    // alpha26 without byte quantization. Copied JNI arrays have no retained refs.
    // Verification: host native/JNI syntax and exact fixture colour checks.
    try {
        std::vector<float> values(factors ? env->GetArrayLength(factors) : 0);
        if(values.size()%5!=0)throw std::invalid_argument("Building factor stride");
        if (!values.empty()) env->GetFloatArrayRegion(factors, 0, values.size(), values.data());
        for(float f:values)if(!std::isfinite(f))throw std::invalid_argument("Nonfinite building factor");
        std::vector<float> strengths(ssao?env->GetArrayLength(ssao):0);
        if(!strengths.empty())env->GetFloatArrayRegion(ssao,0,strengths.size(),strengths.data());
        for(float f:strengths)if(!std::isfinite(f))throw std::invalid_argument("Nonfinite material SSAO");
        if (env->ExceptionCheck()) return;
        owner(handle).drawBuildings(static_cast<std::uint64_t>(item), tx, ty, unit, lift,
                                    {},{},values,strengths);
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
// Invocation: GL thread before a tile's detailed/building draws. Contract: 24
// scalars, no retained Java references; invalid composed optional values disable
// their effect locally, while array/ownership errors remain programming failures.
// Verification: host JNI syntax and common GLES shader tests.
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_setDaVinciLighting(JNIEnv* env, jclass, jlong handle, jfloatArray values) {
    try {
        if (!values || env->GetArrayLength(values) != 25) throw std::invalid_argument("DaVinci uniform count");
        float v[25]; env->GetFloatArrayRegion(values,0,25,v);
        if (env->ExceptionCheck()) return;
        iosmaps::DaVinciLighting light;
        light.azimuth=v[0]; light.altitude=v[1];
        for(int k=0;k<3;++k){light.direct[k]=v[2+k];light.ambient[k]=v[5+k];}
        light.aoRadius=v[8];light.aoIntensity=v[9];
        light.enabled=v[10]>0;light.aoEnabled=v[11]>0;
        light.lowAltitudeStart=v[12];light.lowAltitudeSpan=std::max(0.f,v[13]);light.lowAltitudeScale=std::max(0.f,v[14]);
        light.fogEnabled=v[15]>0;light.fogRangeK=v[16];
        light.worldMetresPerPixel=v[23];
        light.exposure=v[24];
        for(int k=0;k<3;++k){light.skyTop[k]=v[17+k];light.skyBottom[k]=v[20+k];}
        owner(handle).setDaVinciLighting(light);
    } catch (const std::exception& error) { fail(env,error); }
}
// iOS 3D trees (Claude 2026-12-04): retained tree meshes (20 B/vertex, TreeAssets.buildMesh) and per-tile instance
// Purpose: bridge the one-pass shadow collection contract; no Java references survive.
// Invocation: 3D frame before receivers. Contract: finite live coefficients and positive
// size/fade span; failures use the existing renderer error route. Verification: host syntax.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_beginSsao(JNIEnv* env,jclass,jlong handle,jfloatArray values) {
    // Purpose: validated live SSAO uniforms on GL thread; no retained JNI refs.
    // Contract: array order matches Java; optional target errors use DiagLog.
    // Verification: host JNI syntax and production GPU probes.
    try {
        if(!values || env->GetArrayLength(values)!=25)throw std::invalid_argument("SSAO uniform count");
        float v[25];env->GetFloatArrayRegion(values,0,25,v);if(env->ExceptionCheck())return JNI_FALSE;
        // Optional values are validated by the effect owner; only array/ownership
        // contract errors cross JNI. Avoid undefined float-to-int conversion here.
        iosmaps::DaVinciSsaoSettings s;
        s.intensity=v[0];s.radius=v[1];s.scale=v[2];s.depthScale=v[3];s.bias=v[4];s.threshold=v[5];
        s.falloff=v[6];s.maxDistance=v[7];s.maxIntensity=v[8];s.sigma=v[9];s.depthSigma=v[10];
        s.blur=v[11]>0;s.highCount=v[12]>0;s.depthAware=v[13]>0;
        s.blurSize=std::isfinite(v[14]) && v[14]>=0 && v[14]<=32 && std::floor(v[14])==v[14]?int(v[14]):-1;s.minIntensity=v[15];
        s.metresPerPixel=v[19];
        s.reconstructionScale=v[20];s.distanceScale=v[21];s.gain=v[22];s.diagonalScale=v[23];s.noiseEpsilon=v[24];
        return owner(handle).beginSsao(s,{v[16],v[17],v[18]});
    }catch(const std::exception& error){fail(env,error);return JNI_FALSE;}
}
extern "C" JNIEXPORT jstring JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_finishSsao(JNIEnv* env,jclass,jlong handle) {
    try {const auto report=owner(handle).finishSsao();return report.empty()?nullptr:env->NewStringUTF(report.c_str());}
    catch(const std::exception& error){fail(env,error);return nullptr;}
}
extern "C" JNIEXPORT jboolean JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_beginShadows(JNIEnv* env,jclass,jlong handle,
        jfloat intensity,jfloat scale,jfloat modeScale,jfloat exponent,jfloat start,jfloat span) {
    try {
        return owner(handle).beginShadows(intensity,scale,modeScale,exponent,start,span);
    } catch(const std::exception& error){fail(env,error);return JNI_FALSE;}
}
extern "C" JNIEXPORT jstring JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_finishShadows(JNIEnv* env,jclass,jlong handle) {
    try {
        auto& r=owner(handle); r.finishShadows();
        const std::string report=r.takeShadowReport();
        return report.empty()?nullptr:env->NewStringUTF(report.c_str());
    }catch(const std::exception& error){fail(env,error);}
    return nullptr;
}
// iOS 3D trees: retained model meshes and per-tile instances.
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
        value.uploadNow(id);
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
        value.uploadNow(id);
        return static_cast<jlong>(id);
    } catch (const std::exception& error) { fail(env, error); return 0; }
}
extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeGpuRenderer_drawTrees(JNIEnv* env, jclass, jlong handle, jlong mesh, jlong instances,
        jfloat tx, jfloat ty, jfloat unit, jfloat lift, jboolean textured, jboolean terrain) {
    try { owner(handle).drawTrees(static_cast<std::uint64_t>(mesh), static_cast<std::uint64_t>(instances), tx, ty, unit, lift, textured == JNI_TRUE, terrain == JNI_TRUE); }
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
