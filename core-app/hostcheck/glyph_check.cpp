// Purpose: verify the production iOS glyph lifetime policy without Android/platform mocks.
// Invocation: Actions host step. Contract: boundary ages/counts, shared glyph identity and MRU order;
// GPU/SDF/actual text are exercised by the Android platform test and real map tour, not simulated here.
#include "glyph_policy.hpp"
#include "glyph_sdf.hpp"
#include <iostream>
#include <stdexcept>
using namespace iosmaps::core;
void require(bool ok,const char* why){if(!ok)throw std::runtime_error(why);}
int main(){try{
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
    auto image=glyphSdf(low.data(),lowStride,high.data(),highStride,width,height,ss,pad,gamma);
    require(image.size()==width*height*2,"RG8 size");
    const auto sample=[&](int x,int y,int c){return image[(y*width+x)*2+c];};
    require(sample(8,4,0)==255&&sample(0,0,0)==0,"coverage channel or stride");
    require(sample(8,4,1)>127&&sample(0,0,1)==0,"SDF inside sign or clamp");
    require(sample(2,4,1)<sample(3,4,1)&&sample(3,4,1)<sample(4,4,1),"SDF outside-to-inside ordering");
    std::cout<<"glyph policy/SDF: buckets, shared identity, MRU,256/1023/200/500, slot callbacks, RG8/stride/sign/clamp passed\n";return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}
