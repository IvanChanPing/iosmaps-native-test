#pragma once
// Purpose: reuse the existing real Vulkan/GLES target, camera and byte/guard verifier.
// Invocation: verify_vulkan_path fixture-directory. Contract: keep every opaque check intact;
// extend the same target with a real stencil attachment and actual path-family commands.
// Verification: complete colour/alpha comparison and deliberate missing-interior controls.
#define main verify_opaque_flat_entry
#include "verify_vulkan_flat.cpp"
#undef main
#include "vulkan_path.hpp"
#include <set>

namespace {
// Purpose: retire the isolated host target before releasing path-family objects on failures.
// Invocation: every path test scope exit. Contract: host-only idle, no app wait policy change;
// cleanup precedes the reused Target's device destruction. Verification: matrix failure exits.
struct PathTarget {
    Target& target;
    VulkanPathPass pass;
    ~PathTarget() {
        target.api.vkDeviceWaitIdle(target.device);
        if (target.pool) target.api.vkResetCommandPool(target.device,target.pool,0);
        pass.shutdown();
    }
};
// Purpose: preserve exact RGBA/interior checks while reusing the inspected CTS boundary proof.
// Invocation: full-image and damaged-interior comparisons. Contract: only background versus
// an exact colour present in the GLES oracle may differ at a source-proven external edge;
// unknown colours, strokes, stripes/interiors/clip edges get no tolerance or mismatch budget.
// Negative controls may request only existence of a hard mismatch: stop after its first proof.
// In that mode counts describe the visited prefix only. Positive image comparisons keep the
// default full scan; the pixel predicate and boundary evidence are identical in both modes.
// Verification: every negative interior rejects and every repeated image remains byte-exact.
ImageComparison comparePath(const std::vector<uint8_t>& actual,const std::vector<uint8_t>& expected,
        const VulkanFlatGeometry& geometry,const VulkanFlatPush& push,uint32_t vkBits,GLint glBits,
        std::array<uint8_t,4> background={249,245,237,255},bool stopAfterHard=false) {
    require(actual.size()==expected.size(),"path image size");
    ImageComparison out;
    std::set<uint32_t> oracleColours;
    for (size_t i=0;i<actual.size();i+=4) {
        if (!std::memcmp(actual.data()+i,expected.data()+i,4)) continue;
        ++out.raw;
        bool aBack=!std::memcmp(actual.data()+i,background.data(),4),bBack=!std::memcmp(expected.data()+i,background.data(),4);
        bool partial=aBack!=bBack && boundaryEvidence(geometry,push,(i/4)%size+0.5,(i/4)/size+0.5,vkBits,glBits,false);
        if (partial) {
            if (oracleColours.empty()) for (size_t j=0;j<expected.size();j+=4) {
                uint32_t colour;std::memcpy(&colour,expected.data()+j,4);oracleColours.insert(colour);
            }
            uint32_t colour;std::memcpy(&colour,actual.data()+i,4);
            partial=oracleColours.count(colour)!=0;
        }
        if(partial) ++out.partial;else ++out.hard;
        if(stopAfterHard && out.hard) break;
    }
    return out;
}
}
