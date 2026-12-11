#include "labels.hpp"
#include "diag.hpp"
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <tuple>

namespace iosmaps::core {
namespace {
JavaVM* vm = nullptr;
jclass textClass = nullptr;
jobject assetOwner = nullptr;
jmethodID profileMethod = nullptr, measureMethod = nullptr, pixelsMethod = nullptr;
std::mutex rasterMutex;
std::condition_variable rasterWake;
std::deque<std::shared_ptr<Word>> jobs;
std::deque<std::shared_ptr<Word>> ready;
std::size_t readyBytes=0;
std::map<std::string, std::weak_ptr<Word>> metrics;
std::function<void()> frameWake;
// Purpose: attach each process-owned native worker once, without sharing JNIEnv across threads.
// Invocation: platform calls below. Contract: local refs are call-owned; AssetManager/Class globals live with core.
// Verification: Actions JNI startup and repeated HOME/resume/tour, Android JNI tips.
struct Attached {
    JNIEnv* env = nullptr; bool attached = false;
    Attached() {
        if (!vm) throw style::StyleError("text bridge not initialized");
        if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
            if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) throw style::StyleError("text worker attach failed");
            attached = true;
        }
    }
    ~Attached() { if (attached) vm->DetachCurrentThread(); }
};
JNIEnv* environment() { thread_local Attached owner; return owner.env; }
void checked(JNIEnv* env) {
    if (env->ExceptionCheck()) { env->ExceptionDescribe(); env->ExceptionClear(); throw style::StyleError("platform text call failed"); }
}
struct Local {
    JNIEnv* env; jobject value;
    ~Local() { if (value) env->DeleteLocalRef(value); }
};
jbyteArray bytes(JNIEnv* env, const std::string& value) {
    auto b = env->NewByteArray(static_cast<jsize>(value.size())); checked(env);
    if (!b) throw style::StyleError("text byte allocation failed");
    env->SetByteArrayRegion(b, 0, static_cast<jsize>(value.size()), reinterpret_cast<const jbyte*>(value.data())); checked(env);
    return b;
}
float number(std::uint32_t bits) { float f; std::memcpy(&f, &bits, 4); return f; }
std::shared_ptr<Word> measured(int font, float width, const std::string& text, int type) {
    std::uint32_t bits; std::memcpy(&bits, &width, 4);
    const std::string key = std::to_string(font) + ":" + std::to_string(bits) + ":" + std::to_string(type) + ":" + text;
    {
        std::lock_guard<std::mutex> lock(rasterMutex);
        auto it = metrics.find(key);
        if (it != metrics.end()) if (auto existing = it->second.lock()) return existing;
    }
    auto word = std::make_shared<Word>(); word->font = font; word->stretch = width; word->text = text; word->type = type; word->key = key;
    auto* env = environment(); Local input{env, bytes(env, text)};
    Local output{env, env->CallStaticObjectMethod(textClass, measureMethod, font, width, input.value, type)}; checked(env);
    if (!output.value) throw style::StyleError("no word metrics");
    const auto array = static_cast<jfloatArray>(output.value);
    const auto count = env->GetArrayLength(array);
    if (count < 7 || count > 4102) throw style::StyleError("word metric count");
    std::vector<float> data(count); env->GetFloatArrayRegion(array, 0, count, data.data()); checked(env);
    for (float f : data) if (!std::isfinite(f)) throw style::StyleError("nonfinite word metric");
    word->advance = data[0]; word->left = data[1]; word->top = data[2];
    word->width = static_cast<int>(data[3]); word->height = static_cast<int>(data[4]);
    word->cuts.assign(data.begin() + 5, data.end());
    if (word->width < 1 || word->height < 1 || word->width > 1022 || word->height > 128) return nullptr;
    if (!std::is_sorted(word->cuts.begin(), word->cuts.end()) || word->cuts.front() != 0 || !(word->advance > 0)) return nullptr;
    std::lock_guard<std::mutex> lock(rasterMutex);
    if (auto other = metrics[key].lock()) return other;
    if (metrics.size() > 4096) for (auto it = metrics.begin(); it != metrics.end();) {
        if (it->second.expired()) it = metrics.erase(it); else ++it;
    }
    metrics[key] = word;
    return word;
}
void rasterLoop() {
    for (;;) {
        std::shared_ptr<Word> word;
        { std::unique_lock<std::mutex> lock(rasterMutex); rasterWake.wait(lock, [] { return !jobs.empty(); }); word = jobs.front(); jobs.pop_front(); }
        std::vector<std::uint8_t> pixels;
        bool failed = false;
        try {
            auto* env = environment(); Local input{env, bytes(env, word->text)};
            Local output{env, env->CallStaticObjectMethod(textClass, pixelsMethod, word->font, word->stretch, input.value, word->type)}; checked(env);
            if (!output.value) throw style::StyleError("no word pixels");
            const auto array = static_cast<jbyteArray>(output.value);
            const auto size = env->GetArrayLength(array);
            if (size != word->width * word->height * 4) throw style::StyleError("word raster dimensions changed");
            pixels.resize(size); env->GetByteArrayRegion(array, 0, size, reinterpret_cast<jbyte*>(pixels.data())); checked(env);
        } catch (const std::exception& e) { failed = true; pixels.clear(); diag::log("label raster failed: %s", e.what()); }
        {
            std::lock_guard<std::mutex> lock(rasterMutex);
            // Completed rasters are a disposable8MiB cache; source paths/metrics and GPU words are independent owners.
            while(readyBytes+pixels.size()>(8u<<20)&&!ready.empty()){
                const auto& old=ready.front();readyBytes-=old->pixels.size();old->pixels.clear();
                ready.pop_front();
            }
            word->failed = failed; word->pixels = std::move(pixels); word->pending = false;
            // Only completed images enter the byte-bounded cache; failed zero-byte entries must not accumulate owners.
            if(!word->pixels.empty()){readyBytes+=word->pixels.size();ready.push_back(word);}
        }
        if (frameWake) frameWake();
    }
}
}

void initTextBridge(JNIEnv* env, jobject assets, std::function<void()> wake) {
    if (textClass) return;
    env->GetJavaVM(&vm);
    Local cls{env, env->FindClass("com/iosmaps/core/CoreText")}; checked(env);
    if (!cls.value) throw style::StyleError("CoreText missing");
    // Publish only a complete bridge: a failed method lookup must not leave the next Activity with partial IDs.
    const auto localClass=static_cast<jclass>(cls.value);
    const auto profiles=env->GetStaticMethodID(localClass,"profiles","(Landroid/content/res/AssetManager;II[IIII)[I");checked(env);
    const auto measure=env->GetStaticMethodID(localClass,"measure","(IF[BI)[F");checked(env);
    const auto pixels=env->GetStaticMethodID(localClass,"pixels","(IF[BI)[B");checked(env);
    jclass globalClass=nullptr;jobject globalAssets=nullptr;
    try {globalClass=static_cast<jclass>(env->NewGlobalRef(cls.value));checked(env);globalAssets=env->NewGlobalRef(assets);checked(env);}
    catch(...){if(globalClass)env->DeleteGlobalRef(globalClass);if(globalAssets)env->DeleteGlobalRef(globalAssets);throw;}
    profileMethod=profiles;measureMethod=measure;pixelsMethod=pixels;assetOwner=globalAssets;textClass=globalClass;
    frameWake = std::move(wake); std::thread(rasterLoop).detach();
}

// Purpose: retain platform metrics/looks with a finished tile, before any render-thread publication.
// Invocation: localWorker after build/readMesh. Contract: source digest prevents reusing style indices from another sheet;
// native PID91/PID123 visibility and PID120 rank gate roads, source85 gates point entry. No borrowed upper zoom cutoffs.
// Canonical metrics/word identities are shared across tiles and zooms; actual rasters are requested only after collision.
// Verification: Actions source-label fixtures, real JNI pipeline and displayed road/place counters.
void prepareLabels(MeshStyle& mesh, const std::array<std::uint8_t, 20>& digest) {
    if (mesh.labels.empty() || mesh.text) return;
    constexpr std::array<std::uint8_t, 20> expected = {0x6c,0xa4,0x2c,0x4a,0xf1,0xf1,0xc5,0x2e,0xa3,0xcf,0xb4,0x9c,0xa5,0xfe,0xb8,0x6c,0x47,0xf8,0xb6,0xd4};
    if (digest != expected) { diag::log("label appearance unavailable for changed stylesheet"); return; }
    auto out = std::make_shared<LabelData>(); out->rows.resize(mesh.labels.size());
    struct Group { std::array<jint,120> values; std::array<float,2> bounds{0,252}; };
    std::map<std::tuple<std::uint32_t,std::uint32_t,std::uint32_t>, Group> group;
    auto* env = environment();
    for (std::size_t i = 0; i < mesh.labels.size(); ++i) {
        const auto& label = mesh.labels[i];
        if (label.language > 1 || (label.point && label.type != 2 && label.type != 3 && label.type != 187)) continue;
        if (!label.point && label.style < 0) continue;
        const auto key = std::make_tuple(label.attrs, label.point ? label.type : 0, label.point ? label.rank : 0);
        auto it = group.find(key);
        if (it == group.end()) {
            const auto& attrs = mesh.attrs[label.attrs]; std::vector<jint> pairs;
            for (const auto& a : attrs) { pairs.push_back(a.first); pairs.push_back(a.second); }
            Local input{env, env->NewIntArray(static_cast<jsize>(pairs.size()))}; checked(env);
            env->SetIntArrayRegion(static_cast<jintArray>(input.value), 0, static_cast<jsize>(pairs.size()), pairs.data()); checked(env);
            Local result{env, env->CallStaticObjectMethod(textClass, profileMethod, assetOwner, static_cast<jint>(mesh.sheet->styleCount()),
                label.style, input.value, static_cast<jint>(label.type), static_cast<jint>(label.rank), static_cast<jint>(label.point))}; checked(env);
            if (!result.value || env->GetArrayLength(static_cast<jintArray>(result.value)) != 120) throw style::StyleError("label profile shape");
            std::array<jint,120> values{}; env->GetIntArrayRegion(static_cast<jintArray>(result.value), 0, 120, values.data()); checked(env);
            Group readyGroup;readyGroup.values=values;
            if(!label.point)readyGroup.bounds=mesh.sheet->labelBounds(label.style,attrs);
            it = group.emplace(key, std::move(readyGroup)).first;
        }
        for (int z = 0; z < 24; ++z) {
            auto& look = out->rows[i][z]; const auto* p = it->second.values.data() + z * 5;
            const float width = number(p[1]); look.height = number(p[2]); look.fill = p[3]; look.halo = p[4];
            if (!std::isfinite(width) || !(width > 0) || !std::isfinite(look.height) || look.height < 0) throw style::StyleError("invalid label look");
            bool visible = z >= static_cast<int>(label.minZoom) && look.height > 0 && (look.fill >> 24);
            if (!label.point) {
                // Native absent91/123 are true, not zero; resolve the retained first/end interval once per attrs group.
                visible = visible && z >= it->second.bounds[0] && z < it->second.bounds[1];
            }
            look.visible = visible;
            if (visible) look.word = measured(p[0], width, label.text, label.point ? static_cast<int>(label.type) : 0);
        }
    }
    mesh.text = std::move(out);
}

void requestWordPixels(const std::shared_ptr<Word>& word) {
    std::lock_guard<std::mutex> lock(rasterMutex);
    if (word->failed || word->pending || !word->pixels.empty() || jobs.size() >= 31) return; //31 queued plus one active
    word->pending = true; jobs.push_back(word); rasterWake.notify_one();
}
std::vector<std::uint8_t> takeWordPixels(const std::shared_ptr<Word>& word) {
    std::lock_guard<std::mutex> lock(rasterMutex);
    readyBytes-=word->pixels.size();
    ready.erase(std::remove(ready.begin(),ready.end(),word),ready.end());
    return std::move(word->pixels);
}
}
