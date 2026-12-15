#include "text_engine.hpp"
#include "diag.hpp"
#include "core.hpp"
#include "glyph_sdf.hpp"
#include "label_colour.hpp"
#include <android/bitmap.h>
#include <condition_variable>
#include <deque>
#include <thread>
#include <atomic>
#include <codecvt>
#include <cmath>
#include <cstring>
#include <future>
#include <locale>
#include <mutex>
#include <set>
#include <sstream>
#include <unordered_map>

namespace iosmaps::core {
namespace {
JavaVM* vm=nullptr; jclass platform=nullptr;jobject textAssets=nullptr;
jmethodID bootMethod=nullptr,appearanceMethod=nullptr,rasterMethod=nullptr,shieldMethod=nullptr;
jmethodID shapeMethod=nullptr,glyphMethod=nullptr,bitmapClose=nullptr,iconColourMethod=nullptr;
jfieldID bitmapLow=nullptr,bitmapHigh=nullptr,bitmapMetrics=nullptr;
int sourceStyleCount=0;
int rasterPadding=0;
std::atomic<std::size_t> rasterCount{0};
std::atomic<std::size_t> wordCount{0},artworkCount{0},lookCount{0},retainedBytes{0},iconInkRows{0};
struct Environment {
    JNIEnv* env=nullptr;bool attached=false;
    Environment(){if(vm->GetEnv(reinterpret_cast<void**>(&env),JNI_VERSION_1_6)!=JNI_OK){
        if(vm->AttachCurrentThread(&env,nullptr)!=JNI_OK)throw std::runtime_error("text JNI attach");attached=true;}}
    ~Environment(){if(attached)vm->DetachCurrentThread();}
};
// Purpose: avoid detaching the label worker between tiles while ART is sampling methods.
// Invocation: first JNI use on each load, label or glyph thread, after initTextBridge.
// Contract: each thread owns its JNIEnv. Only attachments made here detach at thread exit.
// Tile and glyph local frames still release references after each job, including failures.
// Verification: TourTest.sampleMainThread must reach PROFILE_END without the Build 68 abort.
JNIEnv* workerEnv(){
    thread_local Environment attachment;
    return attachment.env;
}
void checked(JNIEnv* e,const char* operation){if(e->ExceptionCheck()){e->ExceptionDescribe();e->ExceptionClear();throw std::runtime_error(operation);}}
jstring managed(JNIEnv* e,const std::string& value){
    const auto utf16=std::wstring_convert<std::codecvt_utf8_utf16<char16_t>,char16_t>{}.from_bytes(value);
    auto s=e->NewString(reinterpret_cast<const jchar*>(utf16.data()),static_cast<jsize>(utf16.size()));checked(e,"text UTF16 allocation");return s;
}
// Purpose: coalesce each process key without a global word lock or duplicate platform shaping.
// Invocation: concurrent tile preparations. Contract: shard map lock only installs a shared future; Android work
// executes outside that lock, so unrelated words proceed concurrently. Failed/null results are retained explicitly.
template<class T> struct Cache {
    struct Shard { std::mutex lock;std::unordered_map<std::string,std::shared_future<std::shared_ptr<const T>>> values; };
    std::array<Shard,64> shards;
    template<class Factory> std::shared_ptr<const T> get(const std::string& key,Factory factory,bool& created){
        auto& shard=shards[std::hash<std::string>{}(key)%shards.size()];
        std::shared_ptr<std::promise<std::shared_ptr<const T>>> producer;
        std::shared_future<std::shared_ptr<const T>> future;
        {std::lock_guard<std::mutex> guard(shard.lock);auto it=shard.values.find(key);
            if(it!=shard.values.end())future=it->second;
            else {producer=std::make_shared<std::promise<std::shared_ptr<const T>>>();future=producer->get_future().share();shard.values.emplace(key,future);}}
        created=bool(producer);
        if(producer){try{producer->set_value(factory());}catch(...){producer->set_exception(std::current_exception());}}
        return future.get();
    }
    // Android onTrimMemory (memory list item 2): forget every completed entry; values still referenced by tiles stay alive
    // through those references and a later miss rebuilds the entry. In-flight producers keep their own future copies.
    std::size_t clear(){std::size_t n=0;for(auto& shard:shards){std::lock_guard<std::mutex> guard(shard.lock);n+=shard.values.size();shard.values.clear();}return n;}
};
Cache<Word> artworkImages;Cache<TextLooks> appearances;Cache<std::array<float,2>> roadIntervals;
// Purpose: share live shaped metadata without pinning every name visited in the process.
// Invocation: tile preparation. Contract: shard-local in-flight coalescing; weak completed entries and periodic
// expired-key pruning. Images never enter this cache. Verification: Actions glyph and live-run cost receipts.
struct Runs {
    struct Entry { std::weak_ptr<const Word> value;std::shared_future<std::shared_ptr<const Word>> pending; };
    struct Shard { std::mutex mutex;std::unordered_map<std::string,Entry> entries;unsigned misses=0; };
    std::array<Shard,64> shards;
    template<class Factory> std::shared_ptr<const Word> get(const std::string& key,Factory factory,bool& made){
        auto& shard=shards[std::hash<std::string>{}(key)%shards.size()];
        std::shared_ptr<std::promise<std::shared_ptr<const Word>>> producer;
        std::shared_future<std::shared_ptr<const Word>> pending;
        {std::lock_guard<std::mutex> guard(shard.mutex);auto& entry=shard.entries[key];
            if(auto live=entry.value.lock()){made=false;return live;}
            if(entry.pending.valid())pending=entry.pending;
            else {producer=std::make_shared<std::promise<std::shared_ptr<const Word>>>();pending=producer->get_future().share();entry.pending=pending;}}
        made=bool(producer);
        if(producer){try{auto value=factory();
                {std::lock_guard<std::mutex> guard(shard.mutex);auto& entry=shard.entries.at(key);entry.value=value;entry.pending={};
                    if(++shard.misses%32==0)for(auto i=shard.entries.begin();i!=shard.entries.end();)
                        if(i->second.value.expired()&&!i->second.pending.valid())i=shard.entries.erase(i);else ++i;}
                producer->set_value(std::move(value));
            }catch(...){producer->set_exception(std::current_exception());std::lock_guard<std::mutex> guard(shard.mutex);shard.entries.erase(key);}}
        return pending.get();
    }
} runs;

std::shared_ptr<const Word> shapeRun(JNIEnv* e,const std::string& key,int font,float stretch,const std::string& text,bool upper,int pointBucket,int wrap,bool& made){
    return runs.get(key,[&]()->std::shared_ptr<const Word>{
        auto input=managed(e,text);auto packet=e->CallStaticObjectMethod(platform,shapeMethod,font,stretch,input,upper?JNI_TRUE:JNI_FALSE,pointBucket,wrap);
        e->DeleteLocalRef(input);checked(e,"platform shape run");if(!packet)return {};
        const auto size=e->GetDirectBufferCapacity(packet);const auto* data=static_cast<const std::uint8_t*>(e->GetDirectBufferAddress(packet));
        if(!data||size<32)throw std::runtime_error("run metadata header");
        auto u32=[&](unsigned off){std::uint32_t v;std::memcpy(&v,data+off,4);return v;};
        auto f32=[&](unsigned off){float v;std::memcpy(&v,data+off,4);if(!std::isfinite(v))throw std::runtime_error("run float");return v;};
        const auto count=u32(4),cuts=u32(8);
        if(u32(0)!=0x314e5552||count<1||count>4096||cuts<2||cuts>4097||size!=32+cuts*4ull+count*16ull||u32(28)<1||u32(28)>4096)
            throw std::runtime_error("run metadata bounds");
        auto out=std::make_shared<Word>();out->key=key;out->stretch=stretch;out->advance=f32(12);out->lineHeight=f32(16);
        out->baseline=f32(20);out->height=int(std::ceil(out->lineHeight));out->lines=u32(28);
        if(out->advance<=0||out->lineHeight<=0||out->lineHeight/out->lines>256)throw std::runtime_error("run metrics");
        for(unsigned i=0;i<cuts;++i){const auto cut=f32(32+i*4);
            if(cut<0||(!out->cuts.empty()&&cut<=out->cuts.back()))throw std::runtime_error("run cuts");out->cuts.push_back(cut);}
        if(out->cuts.front()!=0||std::abs(out->cuts.back()-out->advance)>.01f)throw std::runtime_error("run advance");
        for(unsigned i=0;i<count;++i){const auto off=32+cuts*4+i*16;out->glyphs.push_back({u32(off),u32(off+4),f32(off+8),f32(off+12)});}
        e->DeleteLocalRef(packet);++wordCount;return out;
    },made);
}
struct ShieldRecipe { int background,font;float height;std::uint32_t fill,halo;float x,baseline;int caption; };
static_assert(sizeof(ShieldRecipe)==32,"shield platform recipe");
Cache<ShieldRecipe> shieldRecipes;
std::shared_ptr<const ShieldRecipe> shieldRecipe(JNIEnv* e,const std::string& payload){
    bool made=false;
    return shieldRecipes.get(payload,[&]()->std::shared_ptr<const ShieldRecipe>{
        auto input=managed(e,payload);auto packet=e->CallStaticObjectMethod(platform,shieldMethod,input);
        e->DeleteLocalRef(input);checked(e,"shield source recipe");if(!packet)return {};
        auto* data=e->GetDirectBufferAddress(packet);
        if(!data||e->GetDirectBufferCapacity(packet)!=32)throw std::runtime_error("shield recipe packet");
        auto result=std::make_shared<ShieldRecipe>();std::memcpy(result.get(),data,32);e->DeleteLocalRef(packet);
        if(!std::isfinite(result->height)||!std::isfinite(result->x)||!std::isfinite(result->baseline))throw std::runtime_error("shield recipe values");
        return result;
    },made);
}
std::uint32_t bits(float f){std::uint32_t v;std::memcpy(&v,&f,4);return v;}
// Case and optical point bucket belong to the run key; only its worker producer enters Kotlin.
std::shared_ptr<const Word> word(JNIEnv* e,int font,float stretch,const std::string& text,int kind,bool& made,bool uppercase,int pointBucket,int wrap=0){
    const std::string key=std::to_string(kind)+":"+std::to_string(font)+":"+std::to_string(bits(stretch))+":"+std::to_string(pointBucket)+":w"+std::to_string(wrap)+":"+(uppercase?"upper:":"source:")+text;
    if(kind==0)return shapeRun(e,key,font,stretch,text,uppercase,pointBucket,wrap,made);
    return artworkImages.get(key,[&]()->std::shared_ptr<const Word>{
        jstring input=managed(e,text);
        jobject packet=e->CallStaticObjectMethod(platform,rasterMethod,font,stretch,input,kind,uppercase?JNI_TRUE:JNI_FALSE);e->DeleteLocalRef(input);checked(e,"platform word raster");
        if(!packet){diag::log("text word skipped kind=%d bytes=%zu",kind,text.size());return {};}
        const auto size=e->GetDirectBufferCapacity(packet);const auto* data=static_cast<const std::uint8_t*>(e->GetDirectBufferAddress(packet));
        if(!data||size<32){e->DeleteLocalRef(packet);throw std::runtime_error("word packet header");}
        auto u32=[&](std::size_t off){std::uint32_t n=0;for(unsigned i=0;i<4;++i)n|=std::uint32_t(data[off+i])<<(i*8);return n;};
        auto f32=[&](std::size_t off){const auto n=u32(off);float f;std::memcpy(&f,&n,4);if(!std::isfinite(f))throw std::runtime_error("word float");return f;};
        auto out=std::make_shared<Word>();out->key=key;out->width=int(u32(4));out->height=int(u32(8));out->channels=int(u32(12));
        const auto cuts=u32(28);
        if(u32(0)!=0x44524f57||out->width<1||out->width>1022||out->height<1||out->height>(kind?1022:128)||
           out->channels!=(kind?4:2)||cuts<2||cuts>4096||std::uint64_t(size)!=32+cuts*4ull+std::uint64_t(out->width)*out->height*out->channels){
            e->DeleteLocalRef(packet);throw std::runtime_error("word packet bounds");}
        out->advance=f32(16);out->left=f32(20);out->top=f32(24);out->cuts.reserve(cuts);
        for(unsigned i=0;i<cuts;++i){const float cut=f32(32+i*4);if(cut<0||(!out->cuts.empty()&&cut<out->cuts.back()))throw std::runtime_error("word cuts");out->cuts.push_back(cut);}
        if(out->advance<=0||out->cuts.front()!=0||std::abs(out->cuts.back()-out->advance)>.01f)throw std::runtime_error("word advance");
        const auto offset=32+cuts*4;out->pixels.assign(data+offset,data+size); // only JNI-to-native pixel copy
        e->DeleteLocalRef(packet);++artworkCount;retainedBytes+=out->pixels.size();return out;
    },made);
}
std::shared_ptr<const TextLooks> looks(JNIEnv* e,const style::Sheet& sheet,int styleIndex,const style::Attrs& attrs,unsigned type,unsigned rank,unsigned kind){
    std::string key=std::to_string(styleIndex)+":"+std::to_string(type)+":"+std::to_string(rank)+":"+std::to_string(kind);
    for(auto [k,v]:attrs)key+=":"+std::to_string(k)+"="+std::to_string(v);
    bool made=false;
    return appearances.get(key,[&](){
        std::vector<jint> packed;packed.reserve(attrs.size()*2);for(auto [k,v]:attrs){packed.push_back(jint(k));packed.push_back(jint(v));}
        auto a=e->NewIntArray(jsize(packed.size()));if(!a)throw std::runtime_error("text attrs allocation");
        e->SetIntArrayRegion(a,0,jsize(packed.size()),packed.data());
        auto packet=e->CallStaticObjectMethod(platform,appearanceMethod,styleIndex,a,int(type),int(rank),int(kind));e->DeleteLocalRef(a);checked(e,"appearance resolution");
        const auto* data=static_cast<const std::uint8_t*>(e->GetDirectBufferAddress(packet));
        if(!data||e->GetDirectBufferCapacity(packet)!=480)throw std::runtime_error("appearance packet");
        auto out=std::make_shared<TextLooks>();
        // VectorKit PointLabelFeature::textColor: POI captions whose source (PID213) is 5/6 take the icon's ink.
        std::array<std::uint32_t,2> iconInk{};
        if(kind==4){auto ink=static_cast<jintArray>(e->CallStaticObjectMethod(platform,iconColourMethod,int(type)));checked(e,"icon text colours");
            if(!ink||e->GetArrayLength(ink)!=2)throw std::runtime_error("icon text colour packet");
            jint v[2];e->GetIntArrayRegion(ink,0,2,v);e->DeleteLocalRef(ink);checked(e,"icon text colour values");
            iconInk={std::uint32_t(v[0]),std::uint32_t(v[1])};}
        for(unsigned z=0;z<24;++z){auto& row=(*out)[z];const auto* p=data+20*z;
            std::memcpy(&row.font,p,4);std::memcpy(&row.stretch,p+4,4);std::memcpy(&row.height,p+8,4);
            std::memcpy(&row.fill,p+12,4);std::memcpy(&row.halo,p+16,4);
            if(!std::isfinite(row.stretch)||row.stretch<=0||!std::isfinite(row.height))throw std::runtime_error("appearance values");
            // LabelTextStyleGroup::update reads PID109 into its scaled halo field+0x68. The SDF
            // remains shared; only the threshold uses this source radius in points, not another raster.
            float radius=1.5f;const auto values=sheet.resolve(styleIndex,attrs,int(z));
            values.number(109,radius);if(!std::isfinite(radius)||radius<0)throw std::runtime_error("source halo radius");
            const auto source=values.has(213)?values.integer(213):0u;
            if((source==5||source==6)&&iconInk[source-5]){float shift=0;values.number(482,shift);
                if(!std::isfinite(shift))throw std::runtime_error("label colour shift");
                row.fill=iosIconTextColour(iconInk[source-5],shift);++iconInkRows;}
            out->haloWidth[z]=radius;
            // Unmatched place points keep the previous type rule (2/187); every matched style decides by PID111.
            out->uppercase[z]=styleIndex>=0?values.integer(111)!=0:(type==2||type==187);
            // HorizontalTextLabelPart::updateWithStyle 0x1b67c8698 <- LabelPointStyleGroup+0xc <- PID112 (0x70);
            // 1 selects the part's default 18 glyphs (0x12), 0 disables wrapping. Point captions only (curved road text never wraps).
            if(type!=0&&styleIndex>=0&&values.has(112)){const auto limit=values.integer(112);out->wrapGlyphs[z]=std::uint8_t(limit==1?18:std::min(limit,255u));}
        }
        e->DeleteLocalRef(packet);++lookCount;return out;
    },made);
}
}
// Purpose: bind the app ClassLoader on its Java caller without loading assets on the UI thread.
// Invocation: NativeCore.start's synchronous binding callback. Contract: retain only VM/class/AssetManager;
// initializeTextWorker performs the expensive boot before the existing load worker publishes any service/jobs.
void initTextBridge(JNIEnv* e,jobject assets){
    if(platform)return;
    e->GetJavaVM(&vm);auto local=e->FindClass("com/iosmaps/core/MapTextPlatform");checked(e,"MapTextPlatform class");
    platform=static_cast<jclass>(e->NewGlobalRef(local));e->DeleteLocalRef(local);
    bootMethod=e->GetStaticMethodID(platform,"boot","(Landroid/content/res/AssetManager;)I");
    appearanceMethod=e->GetStaticMethodID(platform,"appearance","(I[IIII)Ljava/nio/ByteBuffer;");
    rasterMethod=e->GetStaticMethodID(platform,"raster","(IFLjava/lang/String;IZ)Ljava/nio/ByteBuffer;");checked(e,"text method signatures");
    shapeMethod=e->GetStaticMethodID(platform,"shape","(IFLjava/lang/String;ZII)Ljava/nio/ByteBuffer;");
    glyphMethod=e->GetStaticMethodID(platform,"rasterGlyph","(IIIFII)Lcom/iosmaps/core/GlyphBitmap;");
    auto bitmapClass=e->FindClass("com/iosmaps/core/GlyphBitmap");checked(e,"glyph bitmap class");
    bitmapLow=e->GetFieldID(bitmapClass,"low","Landroid/graphics/Bitmap;");bitmapHigh=e->GetFieldID(bitmapClass,"high","Landroid/graphics/Bitmap;");
    bitmapMetrics=e->GetFieldID(bitmapClass,"metrics","[F");bitmapClose=e->GetMethodID(bitmapClass,"close","()V");
    e->DeleteLocalRef(bitmapClass);checked(e,"glyph bridge signatures");
    shieldMethod=e->GetStaticMethodID(platform,"shieldStyle","(Ljava/lang/String;)Ljava/nio/ByteBuffer;");checked(e,"shield recipe signature");
    iconColourMethod=e->GetStaticMethodID(platform,"iconTextColours","(I)[I");checked(e,"icon text colour signature");
    textAssets=e->NewGlobalRef(assets);checked(e,"text assets reference");
}
void initializeTextWorker(){
    auto* e=workerEnv();
    sourceStyleCount=e->CallStaticIntMethod(platform,bootMethod,textAssets);checked(e,"text assets initialization");
    diag::log("text engine ready styles=%d textFormat=RG8 artworkFormat=RGBA8",sourceStyleCount);
}
int glyphPadding(){return rasterPadding;}
void configureGlyphRaster(int padding){
    if(padding<1||padding>32)throw std::runtime_error("glyph padding configuration");rasterPadding=padding;
    diag::log("glyph renderer supersample=4 padding=%d format=RG8 coverage=degamma sdfMidpoint=127.5",padding);
}
std::size_t glyphRasterCount(){return rasterCount.load();}
std::string glyphKey(const Word& run,const PositionedGlyph& glyph,int bucket){
    return "glyph:"+std::to_string(glyph.font)+":"+std::to_string(glyph.id)+":"+
        std::to_string(bucket)+":"+std::to_string(bits(run.stretch));
}
namespace {
// Purpose: lock platform bitmap storage in place, including its actual row stride.
// Invocation: raster worker. Contract: every successful lock is released before Java recycles; native image is
// written once, not copied through ByteBuffers. Verification: Actions A8/colour/stride and SDF assertions.
struct BitmapLock {
    JNIEnv* env; jobject bitmap;AndroidBitmapInfo info{};void* data=nullptr;
    BitmapLock(JNIEnv* e,jobject b):env(e),bitmap(b){
        if(!b||AndroidBitmap_getInfo(e,b,&info)!=ANDROID_BITMAP_RESULT_SUCCESS||
           AndroidBitmap_lockPixels(e,b,&data)!=ANDROID_BITMAP_RESULT_SUCCESS)throw std::runtime_error("glyph bitmap lock");
    }
    ~BitmapLock(){if(data)AndroidBitmap_unlockPixels(env,bitmap);}
};
void rasterGlyph(JNIEnv* e,float stretch,PositionedGlyph glyph,int bucket,Word& image,SdfScratch& sdf){
    if(rasterPadding==0)throw std::runtime_error("glyph renderer not configured");
    const int ss=4; // VectorKit24B156 LabelManagerC2,0x1b68a8204 stores4 at renderer+0x68.
    auto packet=e->CallStaticObjectMethod(platform,glyphMethod,int(glyph.font),int(glyph.id),bucket,stretch,ss,rasterPadding);
    checked(e,"platform glyph raster");if(!packet)throw std::runtime_error("missing glyph bitmap");
    struct Close { JNIEnv* e;jobject value;~Close(){e->CallVoidMethod(value,bitmapClose);if(e->ExceptionCheck()){e->ExceptionDescribe();e->ExceptionClear();}} } close{e,packet};
    auto low=e->GetObjectField(packet,bitmapLow);auto high=e->GetObjectField(packet,bitmapHigh);
    auto metrics=static_cast<jfloatArray>(e->GetObjectField(packet,bitmapMetrics));checked(e,"glyph bitmap fields");
    if(!metrics||e->GetArrayLength(metrics)!=6)throw std::runtime_error("glyph metrics length");
    float m[6];e->GetFloatArrayRegion(metrics,0,6,m);checked(e,"glyph metrics");
    for(float v:m)if(!std::isfinite(v))throw std::runtime_error("glyph metric value");
    BitmapLock coverage(e,low);image.width=int(coverage.info.width);image.height=int(coverage.info.height);
    image.advance=m[0];image.left=m[1];image.top=m[2];
    if(image.width<1||image.height<1||image.width>1022||image.height>512||m[3]!=bucket||m[4]!=rasterPadding||m[5]!=ss)
        throw std::runtime_error("glyph raster bounds");
    if(coverage.info.format==ANDROID_BITMAP_FORMAT_RGBA_8888){
        if(high)throw std::runtime_error("colour glyph has SDF mask");image.channels=4;image.pixels.resize(std::size_t(image.width)*image.height*4);
        for(int y=0;y<image.height;++y)for(int x=0;x<image.width;++x){
            const auto* src=static_cast<const std::uint8_t*>(coverage.data)+y*coverage.info.stride+x*4;auto* dst=image.pixels.data()+(std::size_t(y)*image.width+x)*4;
            dst[3]=src[3];for(int c=0;c<3;++c)dst[c]=src[3]?std::uint8_t(std::min(255u,(static_cast<unsigned>(src[c])*255+src[3]/2)/src[3])):0;
        }
    }else{
        if(coverage.info.format!=ANDROID_BITMAP_FORMAT_A_8)throw std::runtime_error("glyph coverage format");
        BitmapLock supersampled(e,high);
        if(supersampled.info.format!=ANDROID_BITMAP_FORMAT_A_8||supersampled.info.width!=coverage.info.width*ss||supersampled.info.height!=coverage.info.height*ss)
            throw std::runtime_error("glyph supersample dimensions");
        // Same initializer exponent and truncation as VectorKit call_once proxy0x1b754e060.
        static const auto gamma=[](){std::array<std::uint8_t,256> table{};float exponent;const std::uint32_t raw=0x3f0e38e4;std::memcpy(&exponent,&raw,4);
            for(unsigned i=0;i<256;++i)table[i]=std::uint8_t(std::pow(float(i)*(1.f/255.f),exponent)*255.f);return table;}();
        const auto before=sdf.distance.capacity();
        image.channels=2;image.pixels=glyphSdf(sdf,static_cast<const std::uint8_t*>(coverage.data),coverage.info.stride,
            static_cast<const std::uint8_t*>(supersampled.data),supersampled.info.stride,image.width,image.height,ss,rasterPadding,gamma);
        if(sdf.distance.capacity()>before)diag::log("glyph sdf scratch grew px=%zu",sdf.distance.capacity()); // grow-only, rare
    }
    ++rasterCount;
}
// Purpose: event-driven raster work outside tile/UI/render threads. Invocation: frame glyph-cache miss.
// Contract: one worker, at most256 queued jobs; the frame cache coalesces keys. Completion publishes before
// waking the existing core condition variable. Evicted queued cells cannot reinsert themselves into the cache.
// Verification: Actions cache-bound/raster counters and still-frame tour, existing bounded upload diagnostics.
struct GlyphWorker {
    struct Job { std::shared_ptr<GlyphCell> cell;float stretch;PositionedGlyph glyph;int bucket; };
    std::mutex mutex;std::condition_variable wake;std::deque<Job> jobs;
    SdfScratch sdf; // reused by every glyph on this one thread, as VectorKit keeps its SDF buffers on the renderer
    GlyphWorker(){std::thread([this]{auto* e=workerEnv();
        for(;;){Job job;{std::unique_lock<std::mutex> guard(mutex);wake.wait(guard,[&]{return !jobs.empty();});job=std::move(jobs.front());jobs.pop_front();}
            if(e->PushLocalFrame(16)!=JNI_OK){if(e->ExceptionCheck())e->ExceptionClear();job.cell->state.store(2,std::memory_order_release);textRasterReady();continue;}
            try{rasterGlyph(e,job.stretch,job.glyph,job.bucket,job.cell->image,sdf);job.cell->state.store(1,std::memory_order_release);}
            catch(const std::exception& failure){if(e->ExceptionCheck()){e->ExceptionDescribe();e->ExceptionClear();}
                diag::log("glyph raster failed bucket=%d reason=%s",job.bucket,failure.what());job.cell->state.store(2,std::memory_order_release);}
            e->PopLocalFrame(nullptr);textRasterReady();
        }}).detach();}
};
}
std::shared_ptr<GlyphCell> requestGlyph(const Word& run,PositionedGlyph glyph,int bucket){
    static auto* worker=new GlyphWorker; // process-owned; no Activity/Surface lifetime or destructor race
    std::lock_guard<std::mutex> guard(worker->mutex);if(worker->jobs.size()>=256)return {};
    auto cell=std::make_shared<GlyphCell>();cell->image.key=glyphKey(run,glyph,bucket);
    worker->jobs.push_back({cell,run.stretch,glyph,bucket});worker->wake.notify_one();return cell;
}
// Purpose: prepare source-visible font variants without holding back required ground/road geometry.
// Invocation: core's label-role worker after geometry upload, including disk restores. Contract: source
// digest/count gate, immutable input/shared appearances/words, immutable returned payload. The render
// thread alone publishes the result; geometry/cache bytes stay unchanged. No GPU or UI-thread work.
// Verification: actual upload-before-text trace gate, platform contracts and real UI tour.
std::shared_ptr<const LabelData> prepareLabels(const MeshStyle& mesh,const std::array<std::uint8_t,20>& digest,const std::string& tileId,
                                             int zoom,std::shared_ptr<const LabelData> previous){
    static constexpr std::array<std::uint8_t,20> expected={0x6c,0xa4,0x2c,0x4a,0xf1,0xf1,0xc5,0x2e,0xa3,0xcf,0xb4,0x9c,0xa5,0xfe,0xb8,0x6c,0x47,0xf8,0xb6,0xd4};
    if(mesh.labels.empty())return {};
    if(digest!=expected||!mesh.sheet||mesh.sheet->styleCount()!=std::size_t(sourceStyleCount))throw std::runtime_error("label stylesheet identity/count");
    auto* e=workerEnv();auto ready=std::make_shared<LabelData>();ready->labels.resize(mesh.labels.size());ready->tileId=tileId;
    if(zoom<0||zoom>23)throw std::runtime_error("label demand zoom");
    // Memory list item 3 (owner 2026-12-14): keep shaped text for the CURRENT zoom row only. Before, every visited row's
    // variants were carried forward (prepareLabels held 20.4 MB in heapprofd r49289087627). The previous payload stays on
    // the tile until this one replaces it, and its words stay in the shared run cache while it lives, so re-shaping a
    // row that is still in view is a cache hit; returning to a row that was dropped shapes it again.
    if(previous&&previous->labels.size()!=mesh.labels.size())throw std::runtime_error("label snapshot count");
    ready->preparedZooms=std::uint32_t{1}<<zoom;
    if(e->PushLocalFrame(64)!=JNI_OK){checked(e,"tile text local frame");throw std::runtime_error("tile text local frame");}
    struct Locals { JNIEnv* env;~Locals(){env->PopLocalFrame(nullptr);} } locals{e};
    std::set<const Word*> distinct;std::size_t shaped=0,bytes=0,styleMisses=0;
    for(std::size_t i=0;i<mesh.labels.size();++i){const auto& source=mesh.labels[i];auto& dest=ready->labels[i];
        if(source.attrs>=mesh.attrs.size())throw std::runtime_error("label attrs range");
        const auto& attrs=mesh.attrs[source.attrs];
        auto retain=[&](int font,float stretch,const std::string& text,int kind,bool uppercase=false,int pointBucket=12,int wrap=0){bool made=false;auto w=word(e,font,stretch,text,kind,made,uppercase,pointBucket,wrap);
            if(w){if(kind==0)distinct.insert(w.get());if(made){if(kind==0)++shaped;bytes+=w->pixels.size();}}return w;};
        if(source.isShield){
            const auto recipe=shieldRecipe(e,std::to_string(source.shield)+"\n"+source.text);
            if(!recipe)continue;
            dest.artwork=retain(recipe->background,1,"",2);dest.minZoom=source.minZoom;
            dest.captionOffset={recipe->x,recipe->baseline};
            if(recipe->caption&&recipe->height>0&&!source.text.empty()){
                bool made=false;
                dest.looks=appearances.get("shield:"+std::to_string(recipe->background),[&](){
                    auto rows=std::make_shared<TextLooks>();rows->haloWidth.fill(1.5f);for(auto& row:*rows)row={recipe->font,1,recipe->height,recipe->fill,recipe->halo};++lookCount;return rows;
                },made);
                if(dest.variants.empty())dest.variants.push_back({recipe->font,1,retain(recipe->font,1,source.text,0)});
            }
            continue;
        }
        if(mesh.kind==4){dest.artwork=retain(int(source.type),1,"",1);}
        if(source.text.empty())continue;
        dest.minZoom=source.minZoom;
        if(!source.point){
            std::string intervalKey=std::to_string(source.style);for(auto [k,v]:attrs)intervalKey+=":"+std::to_string(k)+"="+std::to_string(v);
            bool made=false;const auto interval=roadIntervals.get(intervalKey,[&](){return std::make_shared<std::array<float,2>>(mesh.sheet->labelBounds(source.style,attrs));},made);
            dest.minZoom=std::max(dest.minZoom,(*interval)[0]);dest.endZoom=(*interval)[1];
        }
        if(dest.minZoom>=std::min(24.f,dest.endZoom))continue;
        const auto textAttrs=style::Sheet::textAttributes(attrs);
        const int matchedText=mesh.sheet->match(textAttrs);
        dest.resolvedStyle=matchedText>=0?matchedText:source.style;
        if(dest.resolvedStyle<0&&++styleMisses<=3){std::string observed;
            for(const auto& [key,value]:textAttrs)observed+=(observed.empty()?"":",")+std::to_string(key)+"="+std::to_string(value);
            diag::log("text style miss tile=%s kind=%u type=%u attrs=%s",tileId.c_str(),unsigned(mesh.kind),source.type,observed.c_str());}
        dest.looks=looks(e,*mesh.sheet,dest.resolvedStyle,textAttrs,source.point?(source.type?source.type:3):0,source.rank,mesh.kind);
        // Purpose: demand optical variants by camera row, retaining already visited shapes by shared ownership.
        // Invocation: optional label worker; Contract: no render-thread shaping or speculative future rows.
        // Verification: preparedZooms admission plus existing source appearance/optical contracts.
        for(int z=zoom;z<=zoom;++z){const auto& row=(*dest.looks)[z];
            if(z<dest.minZoom||z>=dest.endZoom||row.height<=0||!(row.fill>>24))continue;
            // Prepare only integer neighbours reachable between this source look and its next zoom row.
            // VectorKit FontTrackingCache clamps the lower bucket7..23 and measures its upper neighbour.
            const auto& next=(*dest.looks)[std::min(23,z+1)];
            const float nextHeight=next.height;
            const int first=std::clamp(int(std::floor(std::min(row.height,nextHeight))),7,23);
            const int last=std::clamp(int(std::floor(std::max(row.height,nextHeight))),7,23)+1;
            for(int bucket=first;bucket<=last;++bucket){
                bool exists=false;for(const auto& v:dest.variants)if(v.font==row.font&&v.stretch==row.stretch&&v.trackingBucket==bucket){exists=true;break;}
                if(!exists)dest.variants.push_back({row.font,row.stretch,retain(row.font,row.stretch,source.text,0,(*dest.looks).uppercase[z],bucket,(*dest.looks).wrapGlyphs[z]),bucket});}}
    }
    for(const auto& label:ready->labels)for(const auto& variant:label.variants)if(variant.word)distinct.insert(variant.word.get());
    ready->distinctWords=distinct.size();ready->shaped=shaped;ready->nativeBytes=bytes;
    diag::log("text tile id=%s kind=%u labels=%zu words=%zu shaped=%zu rasterised=%zu nativeBytes=%zu shapeRunsTotal=%zu cacheLooks=%zu cacheBytes=%zu cacheArtwork=%zu styleMisses=%zu iconInkRows=%zu",
        tileId.c_str(),unsigned(mesh.kind),mesh.labels.size(),distinct.size(),shaped,std::size_t(0),bytes,wordCount.load(),lookCount.load(),retainedBytes.load(),artworkCount.load(),styleMisses,iconInkRows.load());
    return ready;
}
// Purpose: Android onTrimMemory (memory list item 2, 2026-12-14). Invocation: core render thread on a trim signal.
// Contract: drops the process-wide decoded artwork images and memoised looks/road intervals (rebuilt on the next miss);
// shaped-run entries are weak and follow their tiles. Returns the entry count dropped, for the trim log.
std::size_t trimTextCaches(){return artworkImages.clear()+appearances.clear()+roadIntervals.clear();}
}
