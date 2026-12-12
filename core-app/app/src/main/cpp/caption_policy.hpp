#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

namespace iosmaps::core {
// Purpose: preserve CaptionedIconLabelPart::initAlternatePlacements' exact ordered policy independently
// of the still separate caption-anchor/font-metric binding. Invocation: caption layout policy/Actions fixture.
// Contract: fields name the native inputs, not inferred screen directions. Output is fixed-size and allocation-free;
// default masks, occupied-position exclusion, RTL remap and diagonal-anchor admissibility follow24B156.
// Visual: this policy orders candidates; it does not invent caption offsets or wrapping dimensions.
// Verification: content_check compares all three orders and mask/RTL/anchor branches; Actions runs it.
// Evidence: retained VectorKit SHA306f85474974832f7fcae2c2593cfc463c231f68ec8c204f7711096c3c8a1749,
// init0x1b69493a4; read_bytes0x1b772fbe0..0x1b772fca5 and masks0x1b785e20c.
struct CaptionPlacement { std::uint8_t mode=1,orientation=1,position=9; };
struct CaptionPolicy {
    bool automatic=true,hasIcon=false,alternateMode=false,rtl=false;
    std::uint8_t primaryMode=1,primaryOrientation=1,primaryPosition=9;
    CaptionPlacement current;
    std::uint8_t displayedPosition=9;
    std::uint16_t allowed=0x8000;
};
struct CaptionAlternates { std::array<CaptionPlacement,10> values{};std::size_t count=0; };
inline CaptionAlternates captionAlternates(const CaptionPolicy& input){
    constexpr std::array<std::uint16_t,10> masks={1,2,4,8,16,32,64,128,256,0};
    constexpr std::array<std::uint8_t,9> horizontal={8,6,0,4,2,1,7,5,3};
    constexpr std::array<std::uint8_t,9> up={8,1,5,0,2,4,6,7,3};
    constexpr std::array<std::uint8_t,9> down={8,7,3,0,6,4,2,1,5};
    constexpr std::array<std::uint8_t,10> mirror={4,3,2,1,0,7,6,5,8,9};
    constexpr std::array<std::array<std::uint8_t,2>,10> upAnchors={{{1,9},{1,6},{1,4},{0,0},{2,5},{2,6},{2,7},{0,0},{3,6},{0,0}}};
    constexpr std::array<std::array<std::uint8_t,2>,10> downAnchors={{{1,4},{0,0},{2,4},{2,3},{2,7},{0,0},{1,9},{1,6},{3,6},{0,0}}};
    CaptionAlternates output;
    const auto position=input.current.position,orientation=input.current.orientation;
    if(!input.automatic||input.primaryMode!=1||position>=10)return output;
    auto allowed=input.allowed;
    if(allowed==0x8000){
        if(((1u<<position)&0x355u)==0)allowed=0xaa;
        else allowed=input.hasIcon||input.alternateMode?0xff:0;
    }
    if(input.current.mode==2)allowed&=0xff;
    auto supported=[&](unsigned p){
        if(orientation==1||orientation==16)return true;
        if(orientation!=4&&orientation!=8)return false;
        const auto& anchors=orientation==4?upAnchors:downAnchors;
        return anchors[p][0]!=0&&anchors[p][1]!=0;
    };
    if((input.current.mode!=1||input.primaryOrientation!=orientation||input.primaryPosition!=position)&&supported(position))
        output.values[output.count++]=input.current;
    allowed&=std::uint16_t(~masks[position]);
    const auto& order=orientation==4?up:orientation==8?down:horizontal;
    for(auto candidate:order){
        if(input.rtl)candidate=mirror[candidate];
        if((allowed&masks[candidate])&&candidate!=input.displayedPosition&&supported(candidate))
            output.values[output.count++]={input.current.mode,orientation,candidate};
    }
    return output;
}
}
