#include "text_engine.hpp"
#include "diag.hpp"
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
jmethodID bootMethod=nullptr,appearanceMethod=nullptr,rasterMethod=nullptr,canonicalMethod=nullptr,shieldMethod=nullptr;
int sourceStyleCount=0;
std::atomic<std::size_t> wordCount{0},artworkCount{0},lookCount{0},retainedBytes{0};
struct Environment {
    JNIEnv* env=nullptr;bool attached=false;
    Environment(){if(vm->GetEnv(reinterpret_cast<void**>(&env),JNI_VERSION_1_6)!=JNI_OK){
        if(vm->AttachCurrentThread(&env,nullptr)!=JNI_OK)throw std::runtime_error("text JNI attach");attached=true;}}
    ~Environment(){if(attached)vm->DetachCurrentThread();}
};
void checked(JNIEnv* e,const char* operation){if(e->ExceptionCheck()){e->ExceptionDescribe();e->ExceptionClear();throw std::runtime_error(operation);}}
jstring managed(JNIEnv* e,const std::string& value){
    const auto utf16=std::wstring_convert<std::codecvt_utf8_utf16<char16_t>,char16_t>{}.from_bytes(value);
    auto s=e->NewString(reinterpret_cast<const jchar*>(utf16.data()),static_cast<jsize>(utf16.size()));checked(e,"text UTF16 allocation");return s;
}
std::string canonical(JNIEnv* e,const std::string& value,unsigned type){
    if(type!=2&&type!=187)return value;
    jstring input=managed(e,value);auto output=static_cast<jstring>(e->CallStaticObjectMethod(platform,canonicalMethod,input,int(type)));
    e->DeleteLocalRef(input);checked(e,"text canonical case");
    const auto* p=e->GetStringChars(output,nullptr);const auto n=e->GetStringLength(output);
    std::string result=std::wstring_convert<std::codecvt_utf8_utf16<char16_t>,char16_t>{}.to_bytes(reinterpret_cast<const char16_t*>(p),reinterpret_cast<const char16_t*>(p)+n);
    e->ReleaseStringChars(output,p);e->DeleteLocalRef(output);return result;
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
};
Cache<Word> words;Cache<TextLooks> appearances;Cache<std::array<float,2>> roadIntervals;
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
std::shared_ptr<const Word> word(JNIEnv* e,int font,float stretch,const std::string& text,int kind,bool& made){
    const std::string key=std::to_string(kind)+":"+std::to_string(font)+":"+std::to_string(bits(stretch))+":"+text;
    return words.get(key,[&]()->std::shared_ptr<const Word>{
        jstring input=managed(e,text);
        jobject packet=e->CallStaticObjectMethod(platform,rasterMethod,font,stretch,input,kind);e->DeleteLocalRef(input);checked(e,"platform word raster");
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
        e->DeleteLocalRef(packet);if(kind==0)++wordCount;else ++artworkCount;retainedBytes+=out->pixels.size();return out;
    },made);
}
std::shared_ptr<const TextLooks> looks(JNIEnv* e,int styleIndex,const style::Attrs& attrs,unsigned type,unsigned rank){
    std::string key=std::to_string(styleIndex)+":"+std::to_string(type)+":"+std::to_string(rank);
    for(auto [k,v]:attrs)key+=":"+std::to_string(k)+"="+std::to_string(v);
    bool made=false;
    return appearances.get(key,[&](){
        std::vector<jint> packed;packed.reserve(attrs.size()*2);for(auto [k,v]:attrs){packed.push_back(jint(k));packed.push_back(jint(v));}
        auto a=e->NewIntArray(jsize(packed.size()));if(!a)throw std::runtime_error("text attrs allocation");
        e->SetIntArrayRegion(a,0,jsize(packed.size()),packed.data());
        auto packet=e->CallStaticObjectMethod(platform,appearanceMethod,styleIndex,a,int(type),int(rank));e->DeleteLocalRef(a);checked(e,"appearance resolution");
        const auto* data=static_cast<const std::uint8_t*>(e->GetDirectBufferAddress(packet));
        if(!data||e->GetDirectBufferCapacity(packet)!=480)throw std::runtime_error("appearance packet");
        auto out=std::make_shared<TextLooks>();
        for(unsigned z=0;z<24;++z){auto& row=(*out)[z];const auto* p=data+20*z;
            std::memcpy(&row.font,p,4);std::memcpy(&row.stretch,p+4,4);std::memcpy(&row.height,p+8,4);
            std::memcpy(&row.fill,p+12,4);std::memcpy(&row.halo,p+16,4);
            if(!std::isfinite(row.stretch)||row.stretch<=0||!std::isfinite(row.height))throw std::runtime_error("appearance values");}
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
    appearanceMethod=e->GetStaticMethodID(platform,"appearance","(I[III)Ljava/nio/ByteBuffer;");
    rasterMethod=e->GetStaticMethodID(platform,"raster","(IFLjava/lang/String;I)Ljava/nio/ByteBuffer;");
    canonicalMethod=e->GetStaticMethodID(platform,"canonical","(Ljava/lang/String;I)Ljava/lang/String;");checked(e,"text method signatures");
    shieldMethod=e->GetStaticMethodID(platform,"shieldStyle","(Ljava/lang/String;)Ljava/nio/ByteBuffer;");checked(e,"shield recipe signature");
    textAssets=e->NewGlobalRef(assets);checked(e,"text assets reference");
}
void initializeTextWorker(){
    Environment attachment;auto* e=attachment.env;
    sourceStyleCount=e->CallStaticIntMethod(platform,bootMethod,textAssets);checked(e,"text assets initialization");
    diag::log("text engine ready styles=%d textFormat=RG8 artworkFormat=RGBA8",sourceStyleCount);
}
// Purpose: prepare only source-visible font variants once before publishing a tile, including disk restores.
// Invocation: both core local-worker Build/Load paths. Contract: source digest/count gate, immutable shared
// appearances and per-key words; eligibility is cached process-wide, source geometry/cache bytes remain unchanged.
// Verification: Actions platform/real-source cache assertions plus first-presentation and session byte receipts.
void prepareLabels(MeshStyle& mesh,const std::array<std::uint8_t,20>& digest,const std::string& tileId){
    static constexpr std::array<std::uint8_t,20> expected={0x6c,0xa4,0x2c,0x4a,0xf1,0xf1,0xc5,0x2e,0xa3,0xcf,0xb4,0x9c,0xa5,0xfe,0xb8,0x6c,0x47,0xf8,0xb6,0xd4};
    if(mesh.labels.empty())return;
    if(digest!=expected||!mesh.sheet||mesh.sheet->styleCount()!=std::size_t(sourceStyleCount))throw std::runtime_error("label stylesheet identity/count");
    Environment attachment;auto* e=attachment.env;auto ready=std::make_shared<LabelData>();ready->labels.resize(mesh.labels.size());ready->tileId=tileId;
    std::set<const Word*> distinct;std::size_t shaped=0,bytes=0;
    for(std::size_t i=0;i<mesh.labels.size();++i){const auto& source=mesh.labels[i];auto& dest=ready->labels[i];
        if(source.attrs>=mesh.attrs.size())throw std::runtime_error("label attrs range");
        const auto& attrs=mesh.attrs[source.attrs];
        auto retain=[&](int font,float stretch,const std::string& text,int kind){bool made=false;auto w=word(e,font,stretch,text,kind,made);
            if(w){if(kind==0)distinct.insert(w.get());if(made){if(kind==0)++shaped;bytes+=w->pixels.size();}}return w;};
        if(source.isShield){
            const auto recipe=shieldRecipe(e,std::to_string(source.shield)+"\n"+source.text);
            if(!recipe)continue;
            dest.artwork=retain(recipe->background,1,"",2);dest.minZoom=source.minZoom;
            dest.captionOffset={recipe->x,recipe->baseline};
            if(recipe->caption&&recipe->height>0&&!source.text.empty()){
                bool made=false;
                dest.looks=appearances.get("shield:"+std::to_string(recipe->background),[&](){
                    auto rows=std::make_shared<TextLooks>();for(auto& row:*rows)row={recipe->font,1,recipe->height,recipe->fill,recipe->halo};++lookCount;return rows;
                },made);
                dest.variants.push_back({recipe->font,1,retain(recipe->font,1,source.text,0)});
            }
            continue;
        }
        if(mesh.kind==4){dest.artwork=retain(int(source.type),1,"",1);}
        if(source.text.empty())continue;
        const auto text=canonical(e,source.text,source.type);
        dest.minZoom=source.minZoom;
        if(!source.point){
            std::string intervalKey=std::to_string(source.style);for(auto [k,v]:attrs)intervalKey+=":"+std::to_string(k)+"="+std::to_string(v);
            bool made=false;const auto interval=roadIntervals.get(intervalKey,[&](){return std::make_shared<std::array<float,2>>(mesh.sheet->labelBounds(source.style,attrs));},made);
            dest.minZoom=std::max(dest.minZoom,(*interval)[0]);dest.endZoom=(*interval)[1];
        }
        if(dest.minZoom>=std::min(24.f,dest.endZoom))continue;
        dest.looks=looks(e,source.style,attrs,source.point?(source.type?source.type:3):0,source.rank);
        for(int z=0;z<24;++z){const auto& row=(*dest.looks)[z];
            if(z<dest.minZoom||z>=dest.endZoom||row.height<=0||!(row.fill>>24))continue;
            bool exists=false;for(const auto& v:dest.variants)if(v.font==row.font&&v.stretch==row.stretch){exists=true;break;}
            if(!exists)dest.variants.push_back({row.font,row.stretch,retain(row.font,row.stretch,text,0)});}
    }
    ready->distinctWords=distinct.size();ready->shaped=shaped;ready->nativeBytes=bytes;
    mesh.text=std::move(ready);
    diag::log("text tile id=%s kind=%u labels=%zu words=%zu shaped=%zu rasterised=%zu nativeBytes=%zu cacheWords=%zu cacheLooks=%zu cacheBytes=%zu cacheArtwork=%zu",
        tileId.c_str(),unsigned(mesh.kind),mesh.labels.size(),distinct.size(),shaped,shaped,bytes,wordCount.load(),lookCount.load(),retainedBytes.load(),artworkCount.load());
}
}
