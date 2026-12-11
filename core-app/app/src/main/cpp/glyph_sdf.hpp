#pragma once
// Purpose: RG8 coverage/SDF from lockable platform masks, using freetype-gl's AA Euclidean transform.
// Invocation: single glyph raster worker, never UI/render/tile builders. Contract: low coverage is de-gamma'd;
// signed distance is positive inside, clamped per supersample before block averaging;127.5 is the edge.
// Output writes each native RG8 pixel once. Padding/supersample/LUT are source configuration, not guessed here.
// Verification: Actions SDF sign/clamp/stride fixtures plus actual platform glyph and tour counters.
#include "third_party/edtaa3/edtaa3func.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <vector>
namespace iosmaps::core {
inline std::vector<std::uint8_t> glyphSdf(const std::uint8_t* low,unsigned lowStride,
    const std::uint8_t* high,unsigned highStride,int width,int height,int ss,int pad,
    const std::array<std::uint8_t,256>& gamma) {
    if(width<1||height<1||ss<1||ss>8||pad<1||pad>32||lowStride<unsigned(width)||highStride<unsigned(width*ss))
        throw std::runtime_error("glyph mask bounds");
    const int w=width*ss,h=height*ss;const std::size_t n=std::size_t(w)*h;
    std::vector<double> data(n),gx(n),gy(n),outside(n),inside(n);
    std::vector<short> dx(n),dy(n);
    for(int y=0;y<h;++y)for(int x=0;x<w;++x)data[std::size_t(y)*w+x]=gamma[high[std::size_t(y)*highStride+x]]/255.0;
    ftgl::computegradient(data.data(),w,h,gx.data(),gy.data());
    ftgl::edtaa3(data.data(),gx.data(),gy.data(),w,h,dx.data(),dy.data(),outside.data());
    for(auto& d:data)d=1-d;
    std::fill(gx.begin(),gx.end(),0);std::fill(gy.begin(),gy.end(),0);
    ftgl::computegradient(data.data(),w,h,gx.data(),gy.data());
    ftgl::edtaa3(data.data(),gx.data(),gy.data(),w,h,dx.data(),dy.data(),inside.data());
    const double limit=double(pad)*ss;
    std::vector<std::uint8_t> out(std::size_t(width)*height*2);
    for(int y=0;y<height;++y)for(int x=0;x<width;++x){
        double sum=0;
        for(int yy=0;yy<ss;++yy)for(int xx=0;xx<ss;++xx){const auto i=std::size_t(y*ss+yy)*w+x*ss+xx;
            sum+=std::clamp(std::max(0.0,inside[i])-std::max(0.0,outside[i]),-limit,limit);}
        const auto i=(std::size_t(y)*width+x)*2;
        out[i]=gamma[low[std::size_t(y)*lowStride+x]];
        out[i+1]=std::uint8_t(std::clamp(std::lround(127.5+127.5*sum/(limit*ss*ss)),0l,255l));
    }
    return out;
}
}
