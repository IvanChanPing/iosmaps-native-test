// Purpose: verify the production iOS glyph lifetime policy without Android/platform mocks.
// Invocation: Actions host step. Contract: boundary ages/counts, shared glyph identity and MRU order;
// GPU/SDF/actual text are exercised by the Android platform test and real map tour, not simulated here.
#include "glyph_policy.hpp"
#include "glyph_sdf.hpp"
#include "label_colour.hpp"
#include "label_slots.hpp"
#include <cmath>
#include <iostream>
#include <stdexcept>
using namespace iosmaps::core;
void require(bool ok,const char* why){if(!ok)throw std::runtime_error(why);}
int main(){try{
    // Purpose: preserve GPU quad identities while eliminating linear searches in production label placement.
    // Invocation: existing host glyph suite. Contract: exercise exhaustion, immediate reuse, churn and frame resets.
    // Verification: compare each chosen index against an independent authoritative occupancy array.
    std::array<bool,4096> occupied{};FreeLabelSlots<4096> slots;
    slots.reset([&](unsigned i){return occupied[i];});
    for(unsigned i=0;i<occupied.size();++i){require(slots.take()==i,"slot initial order");occupied[i]=true;}
    require(slots.size()==0,"slot exhaustion count");
    for(unsigned i=0;i<occupied.size();i+=2){occupied[i]=false;slots.release(i);}
    std::uint32_t random=7;std::size_t scanVisits=0;
    for(unsigned step=0;step<20000;++step){
        random=random*1664525u+1013904223u;
        const unsigned index=random%occupied.size();
        if(occupied[index]){occupied[index]=false;slots.release(index);}
        else if(slots.size()){
            unsigned expected=0;while(occupied[expected]){++expected;++scanVisits;}++scanVisits;
            const auto actual=slots.take();require(actual==expected,"slot reuse changed glyph index");occupied[actual]=true;
        }
        if(step%127==0){slots.reset([&](unsigned i){return occupied[i];});
            require(slots.size()==std::size_t(std::count(occupied.begin(),occupied.end(),false)),"slot frame reset count");}
    }
    std::cout<<"label slots: exact lowest-index parity over20000 transitions; reference scan visits="<<scanVisits<<'\n';
    require(glyphBucket(10)==16&&glyphBucket(31.99f)==16&&glyphBucket(32)==32&&glyphBucket(63.99f)==48&&
        glyphBucket(64)==64&&glyphBucket(95.99f)==64&&glyphBucket(96)==96&&glyphBucket(160)==128,"native size buckets");
    FrameGlyphCache<int> cache;int rasters=0;std::vector<std::string> erased;
    auto use=[&](const std::string& key,std::uint64_t frame){return cache.use(key,frame,[&](){++rasters;return std::make_shared<int>(rasters);});};
    const auto first=use("font/glyph/32",0);
    for(int i=0;i<50;++i)require(use("font/glyph/32",0)==first,"same glyph across50 names duplicated");
    require(rasters==1,"glyph raster duplicated");
    for(int i=0;i<1023;++i)use(std::to_string(i),0);
    require(cache.size()==1024,"fixture count");
    auto erase=[&](const auto& key,const auto&){erased.push_back(key);};
    require(cache.finishFrame(0,erase)==1&&cache.size()==1023&&erased.front()=="font/glyph/32","1023 hard boundary or slot callback");
    require(cache.finishFrame(200,erase)==0,"age200 evicted early");
    use("0",201);
    require(cache.finishFrame(201,erase)==767&&cache.size()==256,"age201 down to256");
    require(cache.finishFrame(1000,erase)==0,"normal floor256 ignored");
    FrameGlyphCache<int> alternate(true);alternate.use("one",0,[]{return std::make_shared<int>(1);});
    require(alternate.finishFrame(500,erase)==0&&alternate.finishFrame(501,erase)==1,"alternate500 window");
    // Purpose: exercise production SDF sign, clamping, RG8 ordering and nonpacked bitmap strides.
    // Invocation: same Actions fixture. Contract: synthetic AA masks isolate the distance-transform boundary.
    constexpr int width=16,height=8,ss=4,pad=2;
    constexpr unsigned lowStride=width+3,highStride=width*ss+7;
    std::vector<std::uint8_t> low(lowStride*height,99),high(highStride*height*ss,99);
    for(int y=0;y<height;++y)for(int x=0;x<width;++x)low[y*lowStride+x]=(x>=4&&x<12&&y>=2&&y<6)?255:0;
    for(int y=0;y<height*ss;++y)for(int x=0;x<width*ss;++x)high[y*highStride+x]=(x>=4*ss&&x<12*ss&&y>=2*ss&&y<6*ss)?255:0;
    std::array<std::uint8_t,256> gamma{};for(unsigned i=0;i<256;++i)gamma[i]=std::uint8_t(i);
    // VectorKit _hypotCache as shipped: exact entries, plus the diagonal slot that the next row overwrites (a+1).
    require(sdfSeedDistance(4,3,0)==5.f&&sdfSeedDistance(3,3,0)==4.f&&sdfSeedDistance(0,0,0)==1.f&&
        sdfSeedDistance(255,255,0)==std::sqrt(float(2*255*255))&&sdfSeedDistance(300,0,0)==300.f,"VectorKit hypot table");
    // Scratch reuse: a larger glyph first must not change a later smaller glyph's bytes.
    SdfScratch scratch;{std::vector<std::uint8_t> big((width*2)*(height*2),0),bigHigh((width*2*ss)*(height*2*ss),255);
        glyphSdf(scratch,big.data(),width*2,bigHigh.data(),width*2*ss,width*2,height*2,ss,pad,gamma);}
    const auto capacity=scratch.distance.capacity();
    auto image=glyphSdf(scratch,low.data(),lowStride,high.data(),highStride,width,height,ss,pad,gamma);
    SdfScratch fresh;
    require(image==glyphSdf(fresh,low.data(),lowStride,high.data(),highStride,width,height,ss,pad,gamma),"SDF scratch reuse");
    require(scratch.distance.capacity()==capacity,"SDF scratch reallocated for a smaller glyph");
    require(image.size()==width*height*2,"RG8 size");
    const auto sample=[&](int x,int y,int c){return image[(y*width+x)*2+c];};
    require(sample(8,4,0)==255&&sample(0,0,0)==0,"coverage channel or stride");
    require(sample(8,4,1)>127&&sample(0,0,1)==0,"SDF inside sign or clamp");
    require(sample(2,4,1)<sample(3,4,1)&&sample(3,4,1)<sample(4,4,1),"SDF outside-to-inside ordering");
    // Edge at supersample x=16: block averages -5.5,-1.5,+1.5 px -> (int)(v*127.5/8+127.5).
    require(sample(2,4,1)==39&&sample(3,4,1)==103&&sample(4,4,1)==151,"VectorKit SDF block average/truncation");
    // VectorKit iconPackColor: no shift = linear byte round trip; -15 L in HSLuv darkens food ink #de7e34 (values from
    // an independent double-precision port of the same decompiled formulas; float may differ by a step).
    const auto near=[](std::uint32_t a,std::uint32_t b){for(int k=0;k<32;k+=8)if(std::abs(int(a>>k&255)-int(b>>k&255))>2)return false;return true;};
    require(near(iosIconTextColour(0xffde7e34u,0),0xffde7e32u),"icon ink identity");
    require(near(iosIconTextColour(0xffde7e34u,-15),0xffa75d22u)&&near(iosIconTextColour(0xff4085e0u,-10),0xff326cb6u),"icon ink HSLuv lightness shift");
    std::cout<<"glyph policy/SDF: buckets, shared identity, MRU,256/1023/200/500, slot callbacks, RG8/stride/sign/clamp, VectorKit hypot/average, scratch reuse, icon ink passed\n";return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}
