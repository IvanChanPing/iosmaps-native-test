#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace iosmaps {
// Purpose: chapter100 type3 RibbonMesh, consumed by the existing ground GPU owner.
// Invocation: immutable mesh-group upload; rebuild only when the live epsilon changes.
// Contract: native-endian u32 point count + float32 XYZ per strip, repeated to EOF.
// One float32 distance accumulator per group, no geographic gap at separators;
// half-rounded U/V, endpoint-clamped chord normals, no miter or caps. Triangle-list
// expansion omits only native separator degenerates, preserving all visible faces.
// Evidence: VectorKit 0x1b68c9a58–0x1b68ca048, sol2.md; host real-tile probe.
struct DaVinciRibbon {
    std::vector<std::uint8_t> vertices;
    std::vector<float> uv;
    std::vector<unsigned> pointCounts;
    std::vector<float> vStarts;
};
inline float ribbonHalf(float value) { return static_cast<float>(static_cast<_Float16>(value)); }
// Purpose: native stereographic half2 expansion-normal encode/decode.
// Invocation: both sides of each source ribbon point. Contract: half-rounded
// intermediate arithmetic retains the small decoded Z; no topology change.
// Verification: exact normal host oracle and real ribbon GPU probe.
inline std::array<float,3> ribbonNormal(float x,float y) {
    float a=ribbonHalf(ribbonHalf(3.5546875f*ribbonHalf(.5f+.2812623083591461f*x))-1.77734375f);
    float b=ribbonHalf(ribbonHalf(3.5546875f*ribbonHalf(.5f+.2812623083591461f*y))-1.77734375f);
    float dot=ribbonHalf(ribbonHalf(a*a)+ribbonHalf(b*b));
    float q=ribbonHalf(2.f/ribbonHalf(dot+1.f));
    return {ribbonHalf(q*a),ribbonHalf(q*b),ribbonHalf(q-1.f)};
}
inline DaVinciRibbon daVinciRibbon(const std::vector<std::uint8_t>& input, float epsilon = 1e-10f) {
    if (!std::isfinite(epsilon) || epsilon < 0) throw std::invalid_argument("Invalid ribbon epsilon");
    DaVinciRibbon out;
    std::size_t offset = 0;
    float distance = 0;
    while (offset < input.size()) {
        if (input.size()-offset < 4) throw std::invalid_argument("Truncated ribbon count");
        std::uint32_t count; std::memcpy(&count,input.data()+offset,4); offset += 4;
        if (count < 2 || count > (input.size()-offset)/12) throw std::invalid_argument("Invalid ribbon points");
        std::vector<std::array<float,3>> points(count);
        std::memcpy(points.data(),input.data()+offset,count*12); offset += count*12;
        for (const auto& p : points) for (float f : p)
            if (!std::isfinite(f)) throw std::invalid_argument("Nonfinite ribbon point");
        out.pointCounts.push_back(count); out.vStarts.push_back(ribbonHalf(distance));
        std::vector<std::array<float,6>> pairs(count*2);
        std::vector<std::array<float,2>> uv(count*2);
        for (unsigned i=0;i<count;++i) {
            const auto& p=points[i];
            const auto& prev=points[i?i-1:i]; const auto& next=points[i+1<count?i+1:i];
            float tx=next[0]-prev[0],ty=next[1]-prev[1],tz=next[2]-prev[2];
            float squared=tx*tx+ty*ty+tz*tz, nx=1,ny=0;
            if (squared>epsilon) {
                const float length=std::sqrt(squared); tx/=length;ty/=length;
                const float horizontal=tx*tx+ty*ty;
                if (horizontal>epsilon) { const float lengthXY=std::sqrt(horizontal);nx=-ty/lengthXY;ny=tx/lengthXY; }
            }
            const auto left=ribbonNormal(nx,ny),right=ribbonNormal(-nx,-ny);
            pairs[2*i]={p[0],p[1],p[2],left[0],left[1],left[2]};
            pairs[2*i+1]={p[0],p[1],p[2],right[0],right[1],right[2]};
            uv[2*i]={0,ribbonHalf(distance)};uv[2*i+1]={1,ribbonHalf(distance)};
            if(i+1<count) {
                float dx=next[0]-p[0],dy=next[1]-p[1],dz=next[2]-p[2];
                const float segment=dx*dx+dy*dy+dz*dz;
                if(segment>epsilon)distance+=std::sqrt(segment);
            }
        }
        for(unsigned i=0;i+1<count;++i) for(unsigned index : {2*i,2*i+1,2*i+2,2*i+2,2*i+1,2*i+3}) {
            const auto* bytes=reinterpret_cast<const std::uint8_t*>(pairs[index].data());
            out.vertices.insert(out.vertices.end(),bytes,bytes+24);
            out.uv.insert(out.uv.end(),uv[index].begin(),uv[index].end());
        }
    }
    return out;
}
// Native layoutRibbons 0x1b6aaeeb0: W is FULL metres, unitsPerMetre is tile-local.
// W==0 retains scale1 exactly; repeat length in metres is W*imageHeight/imageWidth.
inline float ribbonVScale(float width,float unitsPerMetre,int imageWidth,int imageHeight) {
    return width!=0 && imageWidth>0 && imageHeight>0 ? (float(imageWidth)/imageHeight)/(unitsPerMetre*width) : 1;
}
}
