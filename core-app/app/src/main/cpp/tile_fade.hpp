#pragma once
// Purpose: retain the actual presented world pieces beneath joint source-family fades in either zoom direction.
// Invocation: renderer scene changes, then scalar advance on acquired frames and commit only after present.
// Contract: no substitute parent lookup, extra colour clear, whole-view hold or animation-only allocation.
// The0.5-second linear tile policy is OUR choice, using iOS's detail-mode-switch duration; VectorKit
// has no established time-based vector-tile fade. Existing geographic resource clips remain world pieces.
// Verification: Actions production transition fixture and presented midpoint/count/elapsed receipts.
#include "camera.hpp"
#include "fade_state.hpp"
#include <vector>
#include <limits>
namespace iosmaps::core {
inline bool tileContains(const TileKey& outer,const TileKey& inner){
    return outer.z<=inner.z&&(inner.x>>(inner.z-outer.z))==outer.x&&(inner.y>>(inner.z-outer.z))==outer.y;
}
template<class Item> class TileFades {
    static constexpr std::size_t none=std::numeric_limits<std::size_t>::max();
    struct Group { TileKey family;std::uint64_t revision,stage;double started;float alpha; };
    struct Paint { Item item;std::size_t group=none,coveredBy=none;float frozen=1;bool enabled=true; };
    std::vector<Group> groups_;
    std::vector<Item> wanted_;
    std::vector<Paint> paint_,shown_;
    std::uint64_t stage_=0;
    bool haveShown_=false;
    double completedMs_=0;
    static bool same(const Item& a,const Item& b){return a.id==b.id&&a.family==b.family&&a.region==b.region;}
    static bool inView(const TileKey& key,const CameraState& camera){float r[4];tileScreenRect(camera,key,r);
        return r[2]>0&&r[0]<camera.widthPx&&r[3]>camera.groundTop()&&r[1]<camera.heightPx-camera.groundTop();}
public:
    bool changed(const std::vector<Item>& items)const{
        if(items.size()!=wanted_.size())return true;
        for(std::size_t i=0;i<items.size();++i){
            if(!same(items[i],wanted_[i]))return true;
        }
        return false;
    }
    bool retains(const typename Item::Identity& id)const{for(const auto& p:paint_)if(p.enabled&&p.item.id==id)return true;return false;}
    void select(const std::vector<Item>& items,const CameraState& camera,double now,FadeTotals& totals){
        if(!changed(items))return;
        std::vector<Group> next;next.reserve(items.size());
        const auto cohort=++stage_;
        for(const auto& item:items){if(std::any_of(next.begin(),next.end(),[&](const auto& g){return g.family==item.family&&g.revision==item.id.revision;}))continue;
            auto old=std::find_if(groups_.begin(),groups_.end(),[&](const auto& g){return g.family==item.family&&g.revision==item.id.revision;});
            const auto member=[&](const Item& candidate){return candidate.family==item.family&&candidate.id.revision==item.id.revision;};
            const auto hasId=[&](const std::vector<Item>& in,const Item& candidate){return std::any_of(in.begin(),in.end(),[&](const auto& value){return member(value)&&value.id==candidate.id;});};
            const bool sameSources=std::all_of(items.begin(),items.end(),[&](const auto& value){return !member(value)||hasId(wanted_,value);})&&
                std::all_of(wanted_.begin(),wanted_.end(),[&](const auto& value){return !member(value)||hasId(items,value);});
            if(old!=groups_.end()&&sameSources)next.push_back(*old);
            else {next.push_back({item.family,item.id.revision,cohort,now,0});++totals.tiles;}}
        const auto groupFor=[&](const Item& item){return std::size_t(std::find_if(next.begin(),next.end(),[&](const auto& g){return g.family==item.family&&g.revision==item.id.revision;})-next.begin());};
        std::vector<Paint> nextPaint;
        // Partition retained content only when selection changes. Each piece gets one foreground owner,
        // so completion merely flips enabled; no per-frame splitting, allocation, or geometry work.
        const auto retain=[&](auto&& self,const Paint& old,const TileKey& region)->void{
            if(!inView(region,camera))return;
            std::size_t cover=none;bool subdivide=false;
            for(const auto& item:items){
                if(tileContains(item.region,region)){cover=groupFor(item);break;}
                if(tileContains(region,item.region))subdivide=true;
            }
            if(cover==none&&subdivide){
                for(unsigned y=0;y<2;++y){
                    for(unsigned x=0;x<2;++x){
                        self(self,old,{region.z+1,region.x*2+x,region.y*2+y});
                    }
                }
                return;
            }
            // A continuing source may now be split into smaller clips. Replace its old foreground
            // representation in those regions, while keeping the actual older underlays beneath it.
            if(cover!=none&&old.group!=none&&next[cover].stage==old.item.paintStage&&
                std::any_of(items.begin(),items.end(),[&](const auto& item){return item.id==old.item.id&&item.family==old.item.family&&tileContains(item.region,region);}))return;
            if(cover!=none&&next[cover].alpha>=1)return;
            Paint p=old;p.item.region=region;p.group=none;p.coveredBy=cover;p.frozen=old.item.opacity;p.enabled=true;
            nextPaint.push_back(p);
        };
        if(haveShown_)for(const auto& old:shown_)if(old.enabled){
            const bool continuing=old.group!=none&&std::any_of(items.begin(),items.end(),[&](const auto& item){return same(old.item,item)&&next[groupFor(item)].stage==old.item.paintStage;});
            if(!continuing)retain(retain,old,old.item.region);
        }
        for(auto item:items){const auto group=groupFor(item);item.paintStage=next[group].stage;nextPaint.push_back({item,group,none,1,true});}
        groups_=std::move(next);paint_=std::move(nextPaint);wanted_=items;
        std::stable_sort(paint_.begin(),paint_.end(),[](const auto& a,const auto& b){return a.item.paintStage<b.item.paintStage;});
        shown_.reserve(paint_.size());
    }
    std::size_t advance(const CameraState& camera,double now){
        std::size_t completed=0;
        for(auto& g:groups_){const auto previous=g.alpha;g.alpha=std::min(1.f,float((now-g.started)/.5));
            if(previous<1&&g.alpha>=1){++completed;completedMs_=(now-g.started)*1000;}}
        for(auto& p:paint_){p.enabled=p.coveredBy==none||groups_[p.coveredBy].alpha<1;
            p.item.opacity=p.group==none?p.frozen:groups_[p.group].alpha;
            tileTransform(camera,p.item.id.key,p.item.transform);tileScreenRect(camera,p.item.region,p.item.rect);p.item.clip=true;}
        return completed;
    }
    double completedMs()const{return completedMs_;}
    template<class Visit> void each(Visit visit)const{for(const auto& p:paint_)if(p.enabled)visit(p.item);}
    float opacity(TileKey family,std::uint64_t revision)const{for(const auto& g:groups_)if(g.family==family&&g.revision==revision)return g.alpha;return 1;}
    std::size_t active()const{std::size_t count=0;for(const auto& g:groups_)if(g.alpha<1)++count;return count;}
    std::size_t size()const{return paint_.size();}
    void presented(){shown_.assign(paint_.begin(),paint_.end());haveShown_=true;}
};
} // namespace iosmaps::core
