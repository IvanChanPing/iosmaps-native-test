// Purpose: compare the native live YUV bridge with the existing approved overlay shader on a real HEVC atlas.
// Invocation: verify_live_yuv atlas640.yuv; samples come from the saved real atlas640.annexb, not generated imagery.
// Contract: full-size and mipmapped comparisons, RGBA fallback, memory accounting, malformed plane rejection and
// context recreation use the actual LiveFlyover owner. This proves host GLES behavior, not phone codec throughput.
#include "host_egl_context.hpp"
#include "live_flyover.hpp"
#include <fstream>
#include <iostream>
#include <iterator>

namespace {
constexpr int W = 640, H = 640;
const float quad[] = {-1,-1,0,0,1, 1,-1,0,1,1, -1,1,0,0,0,
                      -1,1,0,0,0, 1,-1,0,1,1, 1,1,0,1,0};
const float matrix[] = {1,1,1,0,-0.39176229f,2.01723214f,1.59602679f,-0.81296765f,0};
const float range[] = {16.f/255.f,255.f/219.f};
GLuint program(const char* vs, const char* fs) {
    GLuint p = glCreateProgram();
    for (auto item : {std::pair<GLenum,const char*>{GL_VERTEX_SHADER,vs},{GL_FRAGMENT_SHADER,fs}}) {
        GLuint s = glCreateShader(item.first); glShaderSource(s,1,&item.second,nullptr); glCompileShader(s);
        GLint ok = 0; glGetShaderiv(s,GL_COMPILE_STATUS,&ok); iosmaps::test::require(ok,"reference shader compile");
        glAttachShader(p,s); glDeleteShader(s);
    }
    glLinkProgram(p); GLint ok = 0; glGetProgramiv(p,GL_LINK_STATUS,&ok); iosmaps::test::require(ok,"reference shader link");
    return p;
}
void setup(int side) {
    glViewport(0,0,side,side); glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE); glClearColor(0,0,0,1); glClear(GL_COLOR_BUFFER_BIT);
}
std::vector<std::uint8_t> pixels(int side) {
    std::vector<std::uint8_t> out(static_cast<std::size_t>(side)*side*4);
    glReadPixels(0,0,side,side,GL_RGBA,GL_UNSIGNED_BYTE,out.data());
    iosmaps::test::require(glGetError()==GL_NO_ERROR,"GL readback"); return out;
}
void match(const std::vector<std::uint8_t>& a,const std::vector<std::uint8_t>& b,const char* name) {
    iosmaps::test::require(a.size()==b.size(),"pixel count"); int worst=0;
    for(std::size_t i=0;i<a.size();++i) worst=std::max(worst,std::abs(int(a[i])-int(b[i])));
    std::cout<<name<<" maxChannelDelta="<<worst<<'\n';
    iosmaps::test::require(worst<=1,"native pixels differ from approved overlay");
}
std::vector<std::uint8_t> reference(const iosmaps::LiveFlyoverPart& part,int side) {
    // Same conversion expression and texture/mip settings as the inspected FlyoverTileOverlay production path.
    const char* vs=R"(#version 300 es
layout(location=0) in vec3 aPos; layout(location=1) in vec2 aUv; out vec2 vUv;
void main(){vUv=aUv;gl_Position=vec4(aPos,1.0);})";
    const char* fs=R"(#version 300 es
precision highp float; in vec2 vUv; uniform sampler2D uTex; uniform sampler2D uTexUv;
uniform mat3 uYuvM; uniform vec2 uYuvY; out vec4 color;
void main(){vec2 tc=vec2(vUv.x,1.0-vUv.y);
vec3 rgb=clamp(uYuvM*vec3((texture(uTex,tc).r-uYuvY.x)*uYuvY.y,texture(uTexUv,tc).rg-0.5),0.0,1.0);
color=vec4(rgb,1.0);})";
    GLuint p=program(vs,fs),tex[2]{},vao=0,vbo=0; glGenTextures(2,tex);
    for(int i=0;i<2;++i){
        glActiveTexture(GL_TEXTURE0+i);glBindTexture(GL_TEXTURE_2D,tex[i]);glPixelStorei(GL_UNPACK_ALIGNMENT,1);
        glTexImage2D(GL_TEXTURE_2D,0,i?GL_RG8:GL_R8,i?W/2:W,i?H/2:H,0,i?GL_RG:GL_RED,GL_UNSIGNED_BYTE,
            i?part.uv.data():part.y.data());
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);glGenerateMipmap(GL_TEXTURE_2D);
    }
    glPixelStorei(GL_UNPACK_ALIGNMENT,4);glActiveTexture(GL_TEXTURE0);
    glGenVertexArrays(1,&vao);glBindVertexArray(vao);glGenBuffers(1,&vbo);glBindBuffer(GL_ARRAY_BUFFER,vbo);
    glBufferData(GL_ARRAY_BUFFER,sizeof(quad),quad,GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);glVertexAttribPointer(0,3,GL_FLOAT,GL_FALSE,20,nullptr);
    glEnableVertexAttribArray(1);glVertexAttribPointer(1,2,GL_FLOAT,GL_FALSE,20,reinterpret_cast<void*>(12));
    setup(side);glUseProgram(p);glUniform1i(glGetUniformLocation(p,"uTex"),0);glUniform1i(glGetUniformLocation(p,"uTexUv"),1);
    glUniformMatrix3fv(glGetUniformLocation(p,"uYuvM"),1,GL_FALSE,matrix);glUniform2fv(glGetUniformLocation(p,"uYuvY"),1,range);
    glDrawArrays(GL_TRIANGLES,0,6);auto out=pixels(side);
    glBindVertexArray(0);glDeleteBuffers(1,&vbo);glDeleteVertexArrays(1,&vao);glDeleteTextures(2,tex);glDeleteProgram(p);return out;
}
std::vector<std::uint8_t> native(iosmaps::LiveFlyover& owner,std::uint64_t id,int side) {
    const float camera[]={1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};const float eye[]={0,0,1};
    const float params[]={0,0,1,0,1,0,0,0,0}; setup(side);
    owner.draw(camera,eye,&id,params,1,.02f,3.0);return pixels(side);
}
}
int main(int argc,char** argv){
    try{
        iosmaps::test::require(argc==2,"usage: verify_live_yuv real-atlas640.yuv");
        std::ifstream in(argv[1],std::ios::binary);iosmaps::test::require(bool(in),"real atlas input");
        std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(in)),{});
        iosmaps::test::require(raw.size()==W*H*3/2,"real YUV420 sample count");
        iosmaps::LiveFlyoverPart part;part.width=W;part.height=H;part.vertexCount=6;
        part.verts.resize(sizeof(quad));std::memcpy(part.verts.data(),quad,sizeof(quad));
        part.y.assign(raw.begin(),raw.begin()+W*H);part.uv.resize(W*H/2);
        for(int i=0;i<W*H/4;++i){part.uv[2*i]=raw[W*H+i];part.uv[2*i+1]=raw[W*H+W*H/4+i];}
        std::copy(matrix,matrix+9,part.matrix.begin());std::copy(range,range+2,part.range.begin());
        iosmaps::test::Context ctx(W,H);iosmaps::LiveFlyover owner;
        auto id=owner.add({part},{},0,{});auto expected=reference(part,W);
        match(native(owner,id,W),expected,"full-resolution");
        match(native(owner,id,80),reference(part,80),"mipmapped");
        const auto hwBytes=owner.bytes(id);auto rgba=part;rgba.y.clear();rgba.uv.clear();rgba.rgba=expected;
        auto rgbaId=owner.add({rgba},{},0,{});match(native(owner,rgbaId,W),expected,"RGBA-fallback");
        iosmaps::test::require(hwBytes*2<owner.bytes(rgbaId),"YUV footprint must reflect original plane bytes");
        auto bad=part;bad.uv.pop_back();bool rejected=false;
        try{owner.add({bad},{},0,{});}catch(const std::invalid_argument&){rejected=true;}
        iosmaps::test::require(rejected&&owner.tileCount()==2,"malformed plane must not publish");
        ctx.recreate();owner.release(false);id=owner.add({part},{},0,{});
        match(native(owner,id,W),reference(part,W),"context-recreation");
        owner.release(true);iosmaps::test::require(owner.tileCount()==0,"release all tiles");
        std::cout<<"PASS real atlas: full resolution, mipmaps, RGBA fallback, plane-byte accounting, rejection, context recreation and release\n";
    }catch(const std::exception& e){std::cerr<<"FAIL "<<e.what()<<'\n';return 1;}
}
