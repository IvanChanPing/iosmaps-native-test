#pragma once
// Purpose: VectorKit24B156 label progress rules and the owner's joint tile transition clock.
// Invocation: render thread after acquire, shared by labels and tiles; never a UI timer.
// Contract: progress survives active reversals; native alpha thresholds snap both progress and alpha
// to their terminal endpoints. Hidden names expire beyond their own0.4 zoom window.
// Verification: Actions production-policy fixture and successful-presentation fade receipts.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
namespace iosmaps::core {
struct FadeTotals {
    std::uint64_t shows=0,hides=0,tiles=0,zoomCuts=0,peak=0,midLabels=0,midTiles=0;
};
class FrameClock {
    using Clock=std::chrono::steady_clock;
    Clock::time_point previous_{};
public:
    double now=0,dt=0;
    void pause(){previous_={};dt=0;}
    void tick(){const auto next=Clock::now();dt=previous_==Clock::time_point{}?0:std::chrono::duration<double>(next-previous_).count();previous_=next;now+=dt;}
};
struct LabelFade {
    enum class State { Showing,Visible,Hiding,Hidden } state=State::Showing;
    float p=0,alpha=0,hideZoom=0;
    double started=0;
    // Current extracted styles export no animation durations. Zero selects the native0.4-second default.
    float showDuration=0,hideDuration=0;
    bool active()const{return state==State::Showing||state==State::Hiding;}
    void target(bool visible,float zoom,double now,FadeTotals& totals){
        if(visible&&(state==State::Hiding||state==State::Hidden)){state=State::Showing;started=now;++totals.shows;}
        else if(!visible&&(state==State::Showing||state==State::Visible)){state=State::Hiding;hideZoom=zoom;started=now;++totals.hides;}
    }
    void advance(double dt,float zoom,FadeTotals& totals){
        if(state==State::Showing){p=std::min(1.f,std::max(p,.1f)+float(dt)/(showDuration>0?showDuration:.4f));alpha=1-(1-p)*(1-p);
            if(p>=1||alpha>=.9f){p=alpha=1;state=State::Visible;}}
        else if(state==State::Hiding){
            if(std::abs(zoom-hideZoom)>=.4f){p=alpha=0;state=State::Hidden;++totals.zoomCuts;return;}
            p=std::max(0.f,std::min(p,.9f)-float(dt)/(hideDuration>0?hideDuration:.4f));alpha=p*p;
            if(p<=0||alpha<=.1f){p=alpha=0;state=State::Hidden;}
        }
    }
};
// Purpose: OWNER DESIGN 2026-12-14, not from iOS (VectorKit 24B156 has no such fade): the flat detail-street layer and
// the building layer fade in when they start drawing and out when they stop, linearly over 0.5 s (iOS's
// daVinciTransitionDuration value, reused as the timing). Invocation: VkRenderer::drawTiles once per acquired frame.
// Contract: alpha moves linearly from where it is (a reversal continues, no jump); step() returns +1/-1 when a
// fade-in/out starts. Verification: Actions "layer fade" receipts in the tour log.
struct LayerFade {
    float alpha=0;bool present=false;double started=0;
    int step(bool visible,double dt,double now,float duration=.5f){
        int begun=0;
        if(visible!=present){present=visible;started=now;begun=visible?1:-1;}
        // CI 49277431496: after an idle map the first frame's dt is the whole idle gap, so fades began at alpha 0.9-1.0
        // (or ended at 0) on their first frame. A fade therefore starts without that frame's dt, and one frame advances
        // at most 0.1 s (Unity maximumDeltaTime practice, 1/10..1/3 s) so a slow frame cannot skip the 0.5 s fade.
        if(!begun)alpha=std::clamp(alpha+(present?1.f:-1.f)*float(std::min(dt,.1))/duration,0.f,1.f);
        return begun;
    }
    bool active()const{return present?alpha<1:alpha>0;}
};
} // namespace iosmaps::core
