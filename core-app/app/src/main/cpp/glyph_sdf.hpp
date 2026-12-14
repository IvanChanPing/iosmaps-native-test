#pragma once
// Purpose: RG8 coverage/SDF for one glyph, computed the way VectorKit 24B156 md::SDFGlyphRenderer::renderGlyphImage
// (0x1b64d0084) does it: 8-neighbour dead reckoning with nearest-seed indices over the de-gamma'd supersampled mask,
// signed (inside positive), block-averaged, then clamped to +/-padding*supersample and truncated to 127.5 +/- 127.5.
// Invocation: the single glyph raster worker. SdfScratch belongs to that worker and is reused for every glyph, like
// the renderer's member vectors (this+0x8 seeds, +0x118 distances); a glyph allocates only its RG8 output.
// Contract: coverage channel = de-gamma'd 1x mask; distance channel from the de-gamma'd supersampled mask (iOS
// renderGlyph applies _coverageMaskDeGammaTable to both renders); inside = byte >= 128.
// Verification: Actions glyph_check (sign/clamp/stride, hypot table, scratch reuse) and the tour glyph counters.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <stdexcept>
#include <vector>
namespace iosmaps::core {
// VectorKit SignedDistanceFieldGenerator::_hypotCache (initializer 0x1b73765c8): rows a = 0..255 are written in
// order at base (m-1)*m/2 with m = max(a,1), entries b = 0..a hold sqrtf(a*a+b*b). Row a+1 starts on row a's b=a
// slot, so for a < 255 an exact diagonal (dx == dy) reads a+1 instead of a*sqrt(2). Kept exactly as shipped.
inline const std::array<float,32896>& sdfHypotCache() {
    static const auto table=[]{
        std::array<float,32896> t{};
        for(unsigned a=0;a<256;++a){const unsigned m=std::max(a,1u),base=((m-1)*m>>1)&0x7fff;
            for(unsigned b=0;b<=a;++b)t[base+b]=std::sqrt(float(a*a+b*b));}
        return t;
    }();
    return table;
}
// Distance from pixel (x,y) to a seed packed as x | y<<16 (renderGlyphImage's table lookup, sqrt fallback >= 256).
inline float sdfSeedDistance(long x,long y,std::uint32_t seed) {
    const long dx=x-long(seed&0xffff),dy=y-long(seed>>16),ax=std::labs(dx),ay=std::labs(dy);
    if(ax<256&&ay<256){long a=std::max(ax,ay);const long b=std::min(ax,ay);if(a<2)a=1;
        return sdfHypotCache()[std::size_t((((a-1)*a)>>1)&0x7fff)+std::size_t(b)];}
    return std::sqrt(float(dx*dx+dy*dy));
}
// Worker-owned buffers; they only grow, so steady-state glyph rasters do no scratch allocation.
struct SdfScratch { std::vector<std::uint8_t> mask;std::vector<float> distance;std::vector<std::uint32_t> seed; };

inline std::vector<std::uint8_t> glyphSdf(SdfScratch& s,const std::uint8_t* low,unsigned lowStride,
    const std::uint8_t* high,unsigned highStride,int width,int height,int ss,int pad,
    const std::array<std::uint8_t,256>& gamma) {
    if(width<1||height<1||ss<1||ss>8||pad<1||pad>32||lowStride<unsigned(width)||highStride<unsigned(width*ss))
        throw std::runtime_error("glyph mask bounds");
    const long w=long(width)*ss,h=long(height)*ss;const std::size_t n=std::size_t(w)*std::size_t(h);
    s.mask.resize(n);s.distance.resize(n);s.seed.resize(n);
    auto* m=s.mask.data();auto* d=s.distance.data();auto* k=s.seed.data();
    for(long y=0;y<h;++y)for(long x=0;x<w;++x)m[y*w+x]=gamma[high[std::size_t(y)*highStride+std::size_t(x)]];
    // Start value: iOS passes (height,width) to an unresolved libm call; any value >= the image diagonal gives the same
    // output, because every in-range distance is smaller and out-of-range ones clamp to +/-padding below.
    std::fill_n(d,n,std::hypot(float(w),float(h)));std::fill_n(k,n,0u);
    if(h>2&&w>2)for(long y=1;y<h-1;++y)for(long x=1;x<w-1;++x){const long i=y*w+x;const auto b=m[i];
        if(((m[i-1]^b)|(m[i+1]^b)|(m[i-w]^b)|(m[i+w]^b))&0x80){d[i]=0;k[i]=std::uint32_t(x)|std::uint32_t(y)<<16;}}
    const auto relax=[&](long i,long from,float cost,long x,long y,float& current){
        if(d[from]+cost<current){k[i]=k[from];current=sdfSeedDistance(x,y,k[i]);d[i]=current;}};
    constexpr float diagonal=1.4142135f;
    if(h>3&&w>3)for(long y=1;y<h-2;++y)for(long x=1;x<w-2;++x){const long i=y*w+x;float c=d[i];
        relax(i,i-w-1,diagonal,x,y,c);relax(i,i-w,1.f,x,y,c);relax(i,i-w+1,diagonal,x,y,c);relax(i,i-1,1.f,x,y,c);}
    if(h>2&&w>2)for(long y=h-2;y>=1;--y)for(long x=w-2;x>=1;--x){const long i=y*w+x;float c=d[i];
        relax(i,i+1,1.f,x,y,c);relax(i,i+w-1,diagonal,x,y,c);relax(i,i+w,1.f,x,y,c);relax(i,i+w+1,diagonal,x,y,c);}
    for(std::size_t i=0;i<n;++i)if(m[i]<128)d[i]=-d[i];
    const float limit=float(pad*ss),scale=(1.f/limit)*127.5f,average=1.f/float(ss*ss);
    std::vector<std::uint8_t> out(std::size_t(width)*height*2);
    for(int y=0;y<height;++y)for(int x=0;x<width;++x){
        float sum=0;
        for(int yy=0;yy<ss;++yy)for(int xx=0;xx<ss;++xx)sum+=d[(long(y)*ss+yy)*w+long(x)*ss+xx];
        const float v=std::max(std::min(sum*average,limit),-limit);
        const auto i=(std::size_t(y)*width+x)*2;
        out[i]=gamma[low[std::size_t(y)*lowStride+x]];
        out[i+1]=std::uint8_t(int(v*scale+127.5f));
    }
    return out;
}
}
