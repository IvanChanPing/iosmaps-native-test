// Purpose: exercise the actual native fade/retention owners, including interrupted bidirectional selection.
// Invocation: Actions only; no alternate renderer, generated pixels or fake platform API.
// Contract: production p clamps/easing/cutoff and exact previously-presented source identities/regions.
// Verification: assertions below; shader/pixel presentation is covered by the real Android tour receipts/images.
#include "tile_fade.hpp"
#include <iostream>
#include <stdexcept>
using namespace iosmaps::core;
struct Item {
    struct Identity { TileKey key;std::uint64_t revision=1;bool operator==(const Identity& o)const{return key==o.key&&revision==o.revision;} };
    Identity id;TileKey family,region;float opacity=1;std::uint64_t paintStage=0;float transform[4]{},rect[4]{};bool clip=true;
};
void require(bool ok,const char* message){if(!ok)throw std::runtime_error(message);}
Item source(TileKey key){Item item;item.id.key=item.family=item.region=key;return item;}
int main(){try{
    FadeTotals totals;LabelFade label;label.advance(0,16,totals);
    require(std::abs(label.p-.1f)<.0001f&&std::abs(label.alpha-.19f)<.0001f,"native show floor/QuadOut");
    // Keep this reversal above sqrt(.1), otherwise the native hide-completion snap is the result.
    label.advance(.12,16,totals);const auto progress=label.p;
    label.target(false,16,0,totals);label.advance(0,16,totals);
    require(label.p==progress&&std::abs(label.alpha-progress*progress)<.0001f,"hide reversal restarted progress");
    label.target(true,16,.12,totals);label.advance(0,16,totals);
    require(label.p==progress&&label.state==LabelFade::State::Showing,"show reversal restarted progress");
    label.advance(.4,16,totals);require(label.p==1&&label.alpha==1&&!label.active(),"show snap completion");
    LabelFade terminal;terminal.advance(.08,16,totals);terminal.target(false,16,0,totals);terminal.advance(0,16,totals);
    require(terminal.p==0&&terminal.alpha==0&&terminal.state==LabelFade::State::Hidden,"hide alpha threshold did not snap progress to zero");
    LabelFade nearEnd;nearEnd.advance(.24,16,totals);
    require(nearEnd.p==1&&nearEnd.alpha==1,"show alpha threshold did not snap progress to one");
    nearEnd.target(false,16,0,totals);nearEnd.advance(0,16,totals);
    require(std::abs(nearEnd.p-.9f)<.0001f&&std::abs(nearEnd.alpha-.81f)<.0001f,"visible-to-hide progress clamp");
    label.target(false,16,1,totals);label.advance(0,16.399f,totals);require(label.state==LabelFade::State::Hiding,"zoom cutoff early");
    label.advance(0,16.401f,totals);require(label.alpha==0&&totals.zoomCuts==1,"own-zoom cutoff");
    CameraState camera{.5,.5,4,1024,1024,1,false};
    const TileKey parent{3,4,4},child{4,8,8};camera.cx=4.5/8;camera.cy=4.5/8;
    TileFades<Item> tiles;auto coarse=source(parent),fine=source(child);
    tiles.select({coarse},camera,0,totals);tiles.advance(camera,.5);tiles.presented();
    const auto count=totals.tiles;tiles.select({coarse},camera,.6,totals);require(totals.tiles==count,"identical reupload restarted fade");
    tiles.select({fine},camera,1,totals);tiles.advance(camera,1.25);
    bool old=false,newMid=false;tiles.each([&](const Item& item){old|=item.id.key==parent&&item.opacity==1;
        newMid|=item.id.key==child&&std::abs(item.opacity-.5f)<.0001f;});
    require(old&&newMid,"child failed to retain actual presented parent");tiles.presented();
    tiles.select({coarse},camera,1.3,totals);tiles.advance(camera,1.55);
    bool childRetained=false,parentMid=false;tiles.each([&](const Item& item){childRetained|=item.id.key==child&&std::abs(item.opacity-.5f)<.0001f;
        parentMid|=item.id.key==parent&&std::abs(item.opacity-.5f)<.0001f;});
    require(childRetained&&parentMid,"zoom-out lost actual interrupted mixture");
    tiles.advance(camera,1.81);require(!tiles.active(),"tile clock stayed active");
    tiles.each([&](const Item& item){require(item.id.key==parent&&item.opacity==1,"completed fade retained covered content");});
    // Continuing a still-fading parent under a split clip must not submit that parent twice there.
    TileFades<Item> split;split.select({coarse},camera,0,totals);split.advance(camera,.25);split.presented();
    auto remaining=coarse;remaining.region={4,9,8};split.select({remaining,fine},camera,.25,totals);split.advance(camera,.3);
    unsigned retainedCopies=0;split.each([&](const Item& item){if(item.id.key==parent&&item.region==remaining.region)++retainedCopies;});
    require(retainedCopies==1,"continued parent duplicated inside split clip");
    // A changed member set (3D source arrival) is a new joint family even when base IDs are unchanged.
    TileFades<Item> changed;changed.select({coarse},camera,0,totals);changed.advance(camera,.5);changed.presented();
    auto building=fine;building.family=parent;
    changed.select({coarse,building},camera,1,totals);changed.advance(camera,1.25);
    bool retainedBase=false,fadingBase=false;changed.each([&](const Item& item){
        if(item.id.key==parent){retainedBase|=item.opacity==1;fadingBase|=std::abs(item.opacity-.5f)<.0001f;}});
    require(retainedBase&&fadingBase,"changed family blanked its unchanged base layer");
    std::cout<<"production fades: clamps, easing, reversals, zoom cutoff,500ms, identical source, retained refinement/coarsening passed\n";return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}
