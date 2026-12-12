#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace iosmaps::core {
struct LabelBatch { unsigned first,count,page;std::uint32_t fill,halo;bool artwork;float haloEdge=.5f; };
// Purpose: submit adjacent same-material glyph quads as one indexed draw instead of one draw per glyph.
// Invocation: VkLabels::draw separately for each retained label unit; no sorting, allocation or buffer rewrite.
// Contract: only consecutive index ranges with identical atlas/fill/halo/artwork/SDF state merge. Unit alpha,
// camera transform and painter order remain fixed by the caller. Shared UInt16 triangle-list indices are unchanged.
// Visual: identical text, halo, icons and fades. Verification: Actions expands original/merged ranges and compares
// every ordered index/material; real tour logs drawCalls/submittedQuads beside the unchanged timing/image gates.
template<class Lookup,class Submit>
std::size_t drawLabelRanges(const std::vector<unsigned>& slots,Lookup&& lookup,Submit&& submit){
    if(slots.empty())return 0;
    LabelBatch run=lookup(slots.front());std::size_t calls=0;
    for(std::size_t i=1;i<slots.size();++i){const auto& next=lookup(slots[i]);
        if(next.first==run.first+run.count&&next.page==run.page&&next.fill==run.fill&&next.halo==run.halo&&
           next.artwork==run.artwork&&next.haloEdge==run.haloEdge)run.count+=next.count;
        else {submit(run);++calls;run=next;}
    }
    submit(run);return calls+1;
}
}
