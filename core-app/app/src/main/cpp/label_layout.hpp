#pragma once
// Purpose: port RoadLabelPath and LabelCollisionGrid without a managed per-frame geometry copy.
// Invocation: Vulkan text preparation for an actual camera/content change. Contract: pixel-space input,
// iOS24B156 chord+three-tangent direction; off-path rejection and0.8/0.6 bend gate; strict box overlap.
// Verification: Actions native path/collision fixture and real tour; no font shaping or tile mutation here.
#include <algorithm>
#include <array>
#include <cmath>
#include <vector>
namespace iosmaps::core {
struct Letter { float x, y, tx, ty; };
inline bool roadLetters(const std::vector<std::array<float,2>>& path, const std::vector<float>& cuts,
                        float scale, std::vector<Letter>& letters,float fraction=0.5f) {
    letters.clear();
    if (path.size() < 2 || cuts.size() < 2) return false;
    std::vector<float> cum(path.size());
    for (std::size_t i = 1; i < path.size(); ++i) cum[i] = cum[i-1] + std::hypot(path[i][0]-path[i-1][0],path[i][1]-path[i-1][1]);
    const float width = cuts.back()*scale, mid = cum.back()*fraction, start = mid-width/2, end = mid+width/2;
    if (!(width > 0) || start < 0 || end > cum.back()) return false;
    auto sample = [&](float distance) {
        // Purpose: avoid rescanning the road prefix for every glyph during map layout.
        // Invocation: start/mid/end and glyph samples on the existing cumulative-distance vector.
        // Contract: nondecreasing finite distances; upper_bound skips equal-distance plateaus exactly
        // like the former <= walk. Exclude the final endpoint and retain its zero-length backtrack.
        // Visual: identical positions, tangents, reading direction and bend/off-path rejection.
        // Verification: content_check compares every output bit on real roads and degenerate endpoints.
        std::size_t k = std::size_t(std::upper_bound(cum.begin()+1,cum.end()-1,distance)-cum.begin()-1);
        while (k && cum[k+1] == cum[k]) --k;
        const float len = cum[k+1]-cum[k];
        if (!(len > 0)) return Letter{path[k][0],path[k][1],0,0};
        const float t = (distance-cum[k])/len, dx = path[k+1][0]-path[k][0], dy = path[k+1][1]-path[k][1];
        return Letter{path[k][0]+dx*t,path[k][1]+dy*t,dx/len,dy/len};
    };
    const auto a=sample(start), b=sample(mid), c=sample(end);
    const float chord=std::hypot(c.x-a.x,c.y-a.y);
    if (!(chord > 0)) return false;
    const float dx=a.tx+b.tx+c.tx+3*(c.x-a.x)/chord, dy=a.ty+b.ty+c.ty+3*(c.y-a.y)/chord;
    if (dx == 0 && dy == 0) return false;
    const bool reverse=dx < 0 || (std::abs(dx) < 0.01f && dy > 0);
    float minDot=1;
    for (std::size_t i=0;i+1<cuts.size();++i) {
        const float d=(cuts[i]+cuts[i+1])*scale/2;
        auto p=sample(reverse ? end-d : start+d);
        if (reverse) { p.tx=-p.tx;p.ty=-p.ty; }
        if (!letters.empty()) minDot=std::min(minDot,p.tx*letters.back().tx+p.ty*letters.back().ty);
        letters.push_back(p);
    }
    return std::clamp(minDot,0.f,1.f) >= (letters.size() <= 3 ? 0.8f : 0.6f);
}
class LabelCollision {
    using Box=std::array<float,4>;
    std::vector<Box> boxes_;
    std::vector<std::vector<std::size_t>> cells_;
    float cell_=1;int columns_=1, rows_=1;
    int col(float x) const { return std::clamp(static_cast<int>(std::floor(x/cell_)),0,columns_-1); }
    int row(float y) const { return std::clamp(static_cast<int>(std::floor(y/cell_)),0,rows_-1); }
public:
    void reset(float height,int width,int tall) {
        cell_=std::max(std::max(width,tall)/64.f,std::max(1.f,height*4));
        columns_=std::max(1,static_cast<int>(std::ceil(width/cell_))); rows_=std::max(1,static_cast<int>(std::ceil(tall/cell_)));
        boxes_.clear();cells_.resize(columns_*rows_);for(auto& c:cells_)c.clear();
    }
    // Purpose: reject already blocked labels before raster requests. Invocation: glyph preparation.
    // Contract: same strict overlap query as admission, without changing priority or reserving cells.
    // Verification: existing Actions collision fixture and real label tour.
    bool overlaps(const Box& box) const {
        for(int y=row(box[1]);y<=row(box[3]);++y)for(int x=col(box[0]);x<=col(box[2]);++x)
            for(auto i:cells_[y*columns_+x]) { const auto& b=boxes_[i];if(box[0]<b[2]&&b[0]<box[2]&&box[1]<b[3]&&b[1]<box[3])return true; }
        return false;
    }
    bool admit(const Box& box) {
        if(overlaps(box))return false;
        const auto i=boxes_.size();boxes_.push_back(box);
        for(int y=row(box[1]);y<=row(box[3]);++y)for(int x=col(box[0]);x<=col(box[2]);++x)cells_[y*columns_+x].push_back(i);
        return true;
    }
};
}
