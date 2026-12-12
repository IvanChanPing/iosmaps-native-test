#pragma once
// Purpose: reproduce VectorKit24B156 FontGlyphCache size buckets and end-of-frame LRU policy.
// Invocation: render-owned glyph admission/use/finishFrame, never source-tile construction.
// Contract: each glyph/font/size key has one entry; use stamps a frame and moves to MRU. Erasure calls the
// atlas owner so its slot can retire behind the existing GPU fences. Normal mode keeps256..1023 entries;
// the alternate native mode drains entries older than500 frames. No word pixels or global word mutex here.
// Verification: Actions glyph_check exercises exact256/1023/200/500 boundaries and atlas-release callbacks.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <list>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>
namespace iosmaps::core {
inline int glyphBucket(float pixels) {
    if(!std::isfinite(pixels)||pixels<=0)throw std::runtime_error("invalid glyph size");
    return std::max(16,pixels<=64?int(pixels/16)*16:std::min(int(pixels/32)*32,128));
}
template<class Value> class FrameGlyphCache {
    struct Entry { std::string key;std::shared_ptr<Value> value;std::uint64_t frame; };
    using List=std::list<Entry>;
    List lru_;
    std::unordered_map<std::string,typename List::iterator> index_;
    bool alternate_=false;
public:
    explicit FrameGlyphCache(bool alternate=false):alternate_(alternate){}
    std::size_t size() const { return index_.size(); }
    // Existing retained quads stamp without constructing a key or keeping pixels alive outside this owner.
    bool touch(const std::string& key,std::uint64_t frame){auto found=index_.find(key);if(found==index_.end())return false;
        found->second->frame=frame;lru_.splice(lru_.end(),lru_,found->second);return true;}
    template<class Factory> std::shared_ptr<Value> use(const std::string& key,std::uint64_t frame,Factory factory) {
        auto found=index_.find(key);
        if(found!=index_.end()) {found->second->frame=frame;lru_.splice(lru_.end(),lru_,found->second);return found->second->value;}
        auto value=factory();if(!value)return {};
        lru_.push_back({key,value,frame});index_.emplace(key,std::prev(lru_.end()));return value;
    }
    template<class Erase> std::size_t finishFrame(std::uint64_t frame,Erase erase) {
        std::size_t count=0;
        while(!lru_.empty()) {
            const auto& oldest=lru_.front();const auto age=frame>=oldest.frame?frame-oldest.frame:0;
            const bool remove=alternate_?age>500:(size()>256&&(size()>1023||age>200));
            if(!remove)break;
            erase(oldest.key,oldest.value);index_.erase(oldest.key);lru_.pop_front();++count;
        }
        return count;
    }
    template<class Visit> void each(Visit visit) const {for(const auto& item:lru_)visit(item.key,item.value);}
};
}
