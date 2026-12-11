// Purpose: exercise the real oblique camera inverse and iOS small-tile limit, not a second projection implementation.
// Invocation: Actions only. Contract: exact pointer anchoring, no jump after mode switch; 2D demand subset of3D demand.
// Verification: assertions below; actual images/option persistence belong to TourTest.
#include "camera.hpp"
#include <cmath>
#include <iostream>
#include <stdexcept>
using namespace iosmaps::core;
int main(){try{
    Camera camera(0.3,0.4,16);camera.setViewport(1080,1920,3);
    const auto flat=camera.snapshot();const auto a=dataTiles(flat);if(a.empty())throw std::runtime_error("empty flat view");
    camera.setOblique(true);const auto before=camera.snapshot();const auto b=dataTiles(before);
    for(const auto& t:a){bool found=false;for(const auto& u:b)found=found||u==t;if(!found)throw std::runtime_error("3D ground demand hole");}
    const int id=1;float x=400,y=600;camera.touch(0,1,&id,&x,&y);y+=100;camera.touch(2,1,&id,&x,&y);
    const auto after=camera.snapshot();const double delta=(before.cy-after.cy)*before.pixelsPerWorld()*before.groundCos();
    if(std::abs(delta-100)>0.001)throw std::runtime_error("oblique finger inverse");
    camera.setOblique(false);camera.touch(2,1,&id,&x,&y);
    if(camera.snapshot().cy!=after.cy)throw std::runtime_error("mode pointer anchor jumped");
    for(const auto& t:b){float r[4];tileScreenRect(before,t,r);const double area=(r[2]-r[0])*(r[3]-r[1])*before.groundCos()/(before.density*before.density);
        if(area>std::exp2(1.98)*256*256*4+1)throw std::runtime_error("tile bigger than iOS selector parent");}
    std::cout<<"camera: oblique inverse, mode anchor, complete ground view and iOS small-tile limit passed\n";return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}
