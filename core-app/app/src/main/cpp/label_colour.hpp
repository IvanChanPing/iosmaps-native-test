#pragma once
// Purpose: POI caption ink taken from the POI's icon, the way VectorKit 24B156 does it.
// PointLabelFeature::textColor 0x1b6946244: when the text style's LabelColorSource (PID 213; PID 287 only for label
// component 6) is 5 or 6, iconPackColor 0x1b68f04c8 takes the icon's info-layer colour (grl property 0x26 / 0x2c),
// converts sRGB->linear, and, when the text style's PID 482 is non-zero, converts to HSLuv
// (geo::fromLinear<float,4,ColorSpace5> 0x1b6ca7f4c), adds PID 482 to L (asm 0x1b68f08f8 "fadd s0, s2, s11"),
// converts back (toLinear 0x1b6ca8398) and stores (int)(linear*255) bytes. Its sRGB framebuffer encodes that on write;
// our swapchain is UNORM, so the same visible colour is the sRGB encoding of those linear bytes.
// Invocation: label look preparation on tile workers (text_engine.cpp looks()); pure functions.
// Contract: ARGB in/out. UNVERIFIED: the context flag that gates the L shift (iconPackColor x24) is taken as on for the
// standard light map: iOS screenshot ink (food #ac460d) is darker than the pack colour (#de7e34), which only the shift
// explains. Float math follows the decompile; libm rounding may differ from Apple's by one byte step.
// Verification: Actions glyph_check fixtures; POI caption colours in the tour's label-comparison image.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
namespace iosmaps::core {
namespace colour_detail {
constexpr float kM[3][3]={{3.241f,-1.5374f,-0.49861f},{-0.96924f,1.876f,0.04156f},{0.05563f,-0.20398f,1.057f}};
inline float toLinear(std::uint8_t b){const float x=float(b);
    return x*0.003921569f>=0.040449936f?std::pow(x*0.003717127f+0.052132703f,2.4f):x*0.000303527f;}
inline std::uint8_t encode(std::uint8_t linear){const float v=float(linear)/255.f;
    const float s=v>0.0031308f?1.055f*std::pow(v,1.f/2.4f)-0.055f:12.92f*v;
    return std::uint8_t(std::lround(std::clamp(s,0.f,1.f)*255.f));}
// Largest Luv chroma inside the sRGB gamut at lightness L, hue h (degrees); HSLuv bounding lines.
inline float maxChroma(float L,float h){
    const float sub1=(L+16)*(L+16)*(L+16)*6.406577e-07f,sub2=sub1>0.00886f?sub1:L*0.0011070642f;
    const float rad=h*0.017453294f,sn=std::sin(rad),cs=std::cos(rad);float best=3.4028235e+38f;
    for(const auto& m:kM)for(int t=0;t<2;++t){
        const float top1=(284517*m[0]-94839*m[2])*sub2;
        const float top2=(838422*m[2]+769860*m[1]+731718*m[0])*L*sub2-769860.f*t*L;
        const float bottom=(632260*m[2]-126452*m[1])*sub2+126452.f*t;
        const float length=(top2/bottom)/(sn-(top1/bottom)*cs);
        if(length>=0&&length<best)best=length;}
    return best;
}
}
// ARGB (sRGB bytes) -> the ARGB our UNORM pipeline must write to show what iOS shows.
inline std::uint32_t iosIconTextColour(std::uint32_t argb,float lightnessShift){
    using namespace colour_detail;
    float r=toLinear(std::uint8_t(argb>>16)),g=toLinear(std::uint8_t(argb>>8)),b=toLinear(std::uint8_t(argb));
    if(lightnessShift!=0){
        const float X=r*0.41239f+g*0.35758f+b*0.18048f,Y=r*0.21264f+g*0.71517f+b*0.07219f,Z=r*0.01933f+g*0.11919f+b*0.95053f;
        const float d=X+Y*15+Z*3;float L=Y<=0.00886f?Y*903.29f:std::cbrt(Y)*116-16;
        float H=0,S=0;
        if(L>=0.0001f&&d>0){const float u=((X*4)/d-0.19783f)*L*13,v=((Y*9)/d-0.46832f)*L*13,C=std::sqrt(u*u+v*v);
            if(C>=1e-05f)H=std::fmod(std::fmod(std::atan2(v,u)*57.295776f,360.f)+360.f,360.f);
            if(!(L>99.999f||L<1e-05f))S=C/maxChroma(L,H)*100;}
        L=std::clamp(L+lightnessShift,0.f,100.f);S=std::clamp(S,0.f,100.f);
        r=g=b=0;
        if(std::abs(L)>0.0001f){
            const float C=(L>99.999f||L<1e-05f)?0:maxChroma(L,H)*S*0.01f,rad=H*0.017453294f;
            const float u=C*std::cos(rad),v=C*std::sin(rad);
            const float Yn=L>8?std::pow(L*0.00862069f+0.13793103f,3.f):L*0.0011070642f;
            const float up=u/(L*13)+0.19783f,vp=v/(L*13)+0.46832f;
            const float Xn=Yn*9*up/(vp*4),Zn=(Yn*9-vp*(Xn+Yn*15))/(vp*3);
            r=Xn*kM[0][0]+Yn*kM[0][1]+Zn*kM[0][2];g=Xn*kM[1][0]+Yn*kM[1][1]+Zn*kM[1][2];b=Xn*kM[2][0]+Yn*kM[2][1]+Zn*kM[2][2];}
    }
    // iconPackColor stores (int)(linear*255) (fcvtzs); clamp only guards our byte cast against float overshoot.
    const auto byte=[](float v){return std::uint8_t(std::clamp(int(v*255.f),0,255));};
    return (argb&0xff000000u)|std::uint32_t(encode(byte(r)))<<16|std::uint32_t(encode(byte(g)))<<8|encode(byte(b));
}
}
