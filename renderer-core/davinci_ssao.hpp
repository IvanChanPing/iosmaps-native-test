#pragma once
#include "retained_gpu_buffer.hpp"
#include "shade_diagnostics.hpp"
#include <array>
#include <cmath>
#include <random>
#include <cstring>

namespace iosmaps {
// Purpose: reproduce StandardPassList+0x128, not substitute a noise image.
// Invocation: first SSAO allocation and host byte probe. Contract: createPassList
// 0x1b69772b0–0x1b69773dc creates 16x16 RGBA8 (native format12 -> Metal70),
// minstd_rand seed1, four consecutive draws/texel; float32 conversion/multiply
// by bits0x33ff0000 then truncate to byte. No runtime random seed or file IO.
// Verification: original instructions, exact first texels and host repeatability.
inline std::array<unsigned char,1024> daVinciNoise() {
    std::minstd_rand random(1);
    std::array<unsigned char,1024> bytes{};
    for (auto& b : bytes) {
        const float value=static_cast<float>(random()-1);
        b=static_cast<unsigned char>(static_cast<int>(value*0x1.fep-24f));
    }
    return bytes;
}
struct DaVinciSsaoSettings {
    float intensity=0, radius=20, scale=.4f, depthScale=.8f;
    float bias=.02f, threshold=5, falloff=40, maxDistance=.04f, maxIntensity=1;
    float sigma=4, depthSigma=.1f;
    float minIntensity=.01f;
    float metresPerPixel=1;
    float reconstructionScale=1000,distanceScale=.0010000000474974513f,gain=1.75f;
    float diagonalScale=.7070000171661377f,noiseEpsilon=.000010013580322265625f;
    bool blur=true, highCount=true, depthAware=false;
    int blurSize=1;
    // Purpose: effect-local validation before allocations or shader arithmetic.
    // Invocation: native and JNI entry points. Contract: invalid live snapshots
    // disable this effect, never the map. Verification: invalid-setting host test.
    bool valid() const {
        for(float v : {intensity,radius,scale,depthScale,bias,threshold,falloff,maxDistance,maxIntensity,
                sigma,depthSigma,minIntensity,metresPerPixel,reconstructionScale,distanceScale,gain,diagonalScale,noiseEpsilon})
            if(!std::isfinite(v))return false;
        return scale>0 && scale<=1 && depthScale>0 && depthScale<=1 && sigma>0 && depthSigma>0
            && blurSize>=0 && blurSize<=32 && metresPerPixel>0 && reconstructionScale>0 && noiseEpsilon>0;
    }
};
// Purpose: own exactly the five default SSAO attachments/passes. Invocation:
// TileGpuRenderer depth collection -> beginDepth -> existing casters -> finish.
// Contract: GL-thread only, float32 scale/truncation, 0.8 depth, 0.4 downsample/AO/
// two blurs; no full-size target, history or pyramid. The caller restores frame
// state. Allocation refusal disables this optional effect for the context and is
// returned through the existing automatic diagnostic uploader. Explicit release
// handles context loss without deleting names in another context.
// Visual: indirect-only corner occlusion. Verification: host GLES kernel/real tiles.
class DaVinciSsao {
public:
    // Purpose/invocation: borrow the renderer's allocation-free pass observer.
    // Contract: null for standalone callers; never owns GL rendering state.
    // Verification: existing SSAO and optional-failure host probes.
    ShadeDiagnostics* diagnostics=nullptr;
    DaVinciSsaoSettings settings;
    int depthWidth=0,depthHeight=0,width=0,height=0;
    std::string unavailable;
    bool floatLinear() const { return floatLinear_; }
    GLuint result() const { return texture_[settings.blur?4:2]; }
    static int size(int value,float scale) { return std::max(1,static_cast<int>(value*scale)); }
    void beginDepth(int w,int h) {
        const int dw=size(w,settings.depthScale),dh=size(h,settings.depthScale);
        const int aw=size(w,settings.scale),ah=size(h,settings.scale);
        if(!program_) initialize();
        if(dw!=depthWidth || dh!=depthHeight || aw!=width || ah!=height) {
            depthWidth=dw;depthHeight=dh;width=aw;height=ah;
            for(int i=0;i<5;i++) {
                glBindTexture(GL_TEXTURE_2D,texture_[i]);
                glTexImage2D(GL_TEXTURE_2D,0,i<2?GL_R32F:GL_R16F,i?width:depthWidth,i?height:depthHeight,0,GL_RED,GL_FLOAT,nullptr);
            }
            glBindRenderbuffer(GL_RENDERBUFFER,depth_);
            glRenderbufferStorage(GL_RENDERBUFFER,GL_DEPTH_COMPONENT24,depthWidth,depthHeight);
        }
        target(0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_DEPTH_ATTACHMENT,GL_RENDERBUFFER,depth_);
        complete();
        glViewport(0,0,depthWidth,depthHeight);
        glClearColor(1,1,1,1);glClearDepthf(1);glDepthMask(GL_TRUE);
        glClear(GL_COLOR_BUFFER_BIT|GL_DEPTH_BUFFER_BIT);
    }
    void finish(float nearPlane,float farPlane) {
        glDisable(GL_DEPTH_TEST);glDisable(GL_BLEND);glDisable(GL_STENCIL_TEST);
        glUseProgram(program_);glBindVertexArray(vao_);
        glUniform2f(loc("uSize"),width,height);
        glUniform2f(loc("uNoiseScale"),float(width/16),float(height/16));
        glUniform2f(loc("uFrustum"),farPlane/(farPlane-nearPlane),-1.f/(farPlane-nearPlane));
        glUniform4f(loc("uKernel"),settings.radius,settings.bias,settings.intensity,settings.threshold);
        glUniform3f(loc("uFalloff"),settings.falloff,settings.maxDistance,settings.maxIntensity);
        glUniform1i(loc("uHigh"),settings.highCount?1:0);
        glUniform4f(loc("uBlur"),settings.blurSize,settings.sigma,settings.depthSigma,settings.depthAware?1:0);
        glUniform4f(loc("uNative"),settings.reconstructionScale,settings.distanceScale,settings.gain,settings.diagonalScale);
        glUniform1f(loc("uNoiseEpsilon"),settings.noiseEpsilon);
        glUniform1i(loc("uManualDepth"),floatLinear_?0:1);
        glActiveTexture(GL_TEXTURE4);glBindTexture(GL_TEXTURE_2D,noise_);glUniform1i(loc("uNoise"),4);
        glUniform1i(loc("uInput"),3);glUniform1i(loc("uDepth"),5);
        glViewport(0,0,width,height);
        glActiveTexture(GL_TEXTURE5);glBindTexture(GL_TEXTURE_2D,0);
        pass(1,0,0);
        glActiveTexture(GL_TEXTURE5);glBindTexture(GL_TEXTURE_2D,texture_[1]);
        pass(2,1,1);
        if(settings.blur){pass(3,2,2);pass(4,3,3);}
        glActiveTexture(GL_TEXTURE0);
    }
    // Host-only synthetic depth input uses the very same production GPU kernel.
    void setDepthForTest(const float* depth) {
        glActiveTexture(GL_TEXTURE0);glBindTexture(GL_TEXTURE_2D,texture_[0]);
        glTexSubImage2D(GL_TEXTURE_2D,0,0,0,depthWidth,depthHeight,GL_RED,GL_FLOAT,depth);
    }
    void release(bool current) {
        if(current) {
            if(program_)glDeleteProgram(program_);
            if(vao_)glDeleteVertexArrays(1,&vao_);
            if(fbo_)glDeleteFramebuffers(1,&fbo_);
            if(depth_)glDeleteRenderbuffers(1,&depth_);
            if(noise_)glDeleteTextures(1,&noise_);
            glDeleteTextures(5,texture_.data());
        }
        program_=vao_=fbo_=depth_=noise_=0;texture_.fill(0);
        width=height=depthWidth=depthHeight=0;unavailable.clear();floatLinear_=false;
    }
private:
    bool floatLinear_=false;
    GLuint program_=0,vao_=0,fbo_=0,depth_=0,noise_=0;
    std::array<GLuint,5> texture_{};
    GLint loc(const char* name) { return glGetUniformLocation(program_,name); }
    void complete() {
        if(glCheckFramebufferStatus(GL_FRAMEBUFFER)!=GL_FRAMEBUFFER_COMPLETE)
            throw std::runtime_error("Float SSAO framebuffer unavailable");
    }
    void target(int i) {
        glBindFramebuffer(GL_FRAMEBUFFER,fbo_);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_DEPTH_ATTACHMENT,GL_RENDERBUFFER,0);
        glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,texture_[i],0);
    }
    void pass(int output,int input,int mode) {
        ShadeDiagnostics::Scope timing(diagnostics,ShadeDiagnostics::Downsample+mode);
        target(output);complete();glUniform1i(loc("uPass"),mode);
        glActiveTexture(GL_TEXTURE3);glBindTexture(GL_TEXTURE_2D,texture_[input]);
        glDrawArrays(GL_TRIANGLES,0,3);
        if(diagnostics){diagnostics->count(1);diagnostics->ran();diagnostics->probe();}
    }
    static GLuint compile(GLenum type,const char* source) {
        GLuint shader=glCreateShader(type);glShaderSource(shader,1,&source,nullptr);glCompileShader(shader);
        GLint ok=0;glGetShaderiv(shader,GL_COMPILE_STATUS,&ok);
        if(!ok){char log[4096];glGetShaderInfoLog(shader,sizeof(log),nullptr,log);glDeleteShader(shader);throw std::runtime_error(log);}
        return shader;
    }
    void initialize() {
        const char* vertex=R"(#version 300 es
out highp vec2 vUV;
void main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);vUV=p;gl_Position=vec4(p*2.0-1.0,0,1);}
)";
        const char* fragment=R"(#version 300 es
precision highp float;
uniform highp sampler2D uInput,uDepth,uNoise;
uniform int uPass,uHigh,uManualDepth;
uniform vec2 uSize,uNoiseScale,uFrustum;
uniform vec4 uKernel,uBlur;
uniform vec4 uNative;
uniform float uNoiseEpsilon;
uniform vec3 uFalloff;
in vec2 vUV;
out vec4 colour;
float h(float x){return unpackHalf2x16(packHalf2x16(vec2(x,0))).x;}
vec2 h2(vec2 x){return unpackHalf2x16(packHalf2x16(x));}
vec3 h3(vec3 x){return vec3(h2(x.xy),h(x.z));}
float hd(vec3 a,vec3 b){vec3 p=h3(a*b);return h(h(p.x+p.y)+p.z);}
vec3 hn(vec3 x){float d=h(sqrt(hd(x,x)));return d>0.0?h3(x/d):vec3(0);}
vec3 hc(vec3 a,vec3 b){return h3(h3(a.yzx*b.zxy)-h3(a.zxy*b.yzx));}
// Float renderability does not imply float-linear support. Match CLAMP_TO_EDGE
// bilinear sampling explicitly when the R32F sampler must remain NEAREST.
float depth(vec2 uv){
    vec2 q=vec2(uv.x,1.0-uv.y);
    if(uManualDepth==0)return texture(uDepth,q).r;
    ivec2 size=textureSize(uDepth,0);vec2 p=q*vec2(size)-.5;
    ivec2 i=ivec2(floor(p));vec2 f=fract(p);
    float a=texelFetch(uDepth,clamp(i,ivec2(0),size-1),0).r;
    float b=texelFetch(uDepth,clamp(i+ivec2(1,0),ivec2(0),size-1),0).r;
    float c=texelFetch(uDepth,clamp(i+ivec2(0,1),ivec2(0),size-1),0).r;
    float d=texelFetch(uDepth,clamp(i+ivec2(1,1),ivec2(0),size-1),0).r;
    return mix(mix(a,b,f.x),mix(c,d,f.x),f.y);
}
vec3 pos(vec2 uv){return h3(h(h(depth(uv))*h(uNative.x))*h3(vec3(uv,uFrustum.y)+vec3(-.5,-.5,uFrustum.x)));}
float tap(vec2 uv,vec3 p,vec3 n){
    vec3 v=h3(pos(uv)-p);float len=length(v);float d=h(len*uNative.y);
    if(d>uFalloff.y || len==0.0)return 0.0;
    return h(max(0.0,hd(n,h3(v/len))-uKernel.y)/(1.0+uFalloff.x*d));
}
void main(){
    vec2 uv=vec2(vUV.x,1.0-vUV.y),pixel=1.0/uSize;
    if(uPass==0){
        ivec2 size=textureSize(uInput,0),p=ivec2(floor(vUV*vec2(size)-.5));
        vec4 d=vec4(texelFetch(uInput,clamp(p,ivec2(0),size-1),0).r,
          texelFetch(uInput,clamp(p+ivec2(1,0),ivec2(0),size-1),0).r,
          texelFetch(uInput,clamp(p+ivec2(0,1),ivec2(0),size-1),0).r,
          texelFetch(uInput,clamp(p+ivec2(1,1),ivec2(0),size-1),0).r);
        float parity=mod(floor(uv.x)+mod(floor(uv.y),2.0),2.0);
        colour=vec4(mix(max(max(d.x,d.y),max(d.z,d.w)),min(min(d.x,d.y),min(d.z,d.w)),parity));return;
    }
    if(uPass>=2){
        vec2 axis=uPass==2?vec2(pixel.x,0):vec2(0,pixel.y);
        float sum=0.0,weights=0.0,d0=h(depth(uv));
        for(int i=-int(uBlur.x);i<=int(uBlur.x);i++){
            vec2 q=uv+float(i)*axis;float weight=h(exp(-.5*float(i*i)/(uBlur.y*uBlur.y)));
            if(uBlur.w>0.0){float delta=h(abs(h(depth(q))-d0));weight=h(weight*h(exp(-.5*delta*delta/(uBlur.z*uBlur.z))));}
            sum=h(sum+h(weight*h(texture(uInput,vec2(q.x,1.0-q.y)).r)));weights=h(weights+weight);
        }
        colour=vec4(h(sum/weights));return;
    }
    vec3 p=pos(uv);float d=depth(uv);
    vec2 offsets[4]=vec2[4](vec2(0,-pixel.y),vec2(-pixel.x,0),vec2(0,pixel.y),vec2(pixel.x,0));
    vec3 v[4];float a[4];
    for(int i=0;i<4;i++){v[i]=h3(pos(uv+offsets[i])-p);a[i]=h(abs(depth(uv+offsets[i])-d));}
    vec3 normal=vec3(0);
    for(int i=0;i<4;i++){int j=(i+1)%4;vec3 n=hn(hc(v[i],v[j]));if(h(h(.5)*h(a[i]+a[j]))<h(uKernel.w))normal=h3(normal+n);}
    normal=hn(normal);
    vec2 n=h2(h2(h2(texture(uNoise,uv*uNoiseScale).rg)-vec2(h(.5)))*h(2.0));
    vec2 np=h2(n*n);vec2 r=h2(n/h(h(sqrt(h(np.x+np.y)))+h(uNoiseEpsilon)));
    vec2 axes[4]=vec2[4](vec2(1,0),vec2(-1,0),vec2(0,1),vec2(0,-1));
    vec2 step=h2(h2(pixel)*h(uKernel.x));float sum=0.0;
    for(int k=0;k<4;k++){
        vec2 mult=h2(r*axes[k]);float dotR=h(mult.x+mult.y);
        vec2 dir=h2(axes[k]-h2(h(2.0*dotR)*r));
        vec2 q=dir*uNative.w,diag=h2(vec2(q.x-q.y,q.x+q.y));
        for(int i=1;i<=2;i++){
            sum=h(sum+tap(uv+h2(dir*step)*(float(i)*.5),p,normal));
            if(uHigh!=0)sum=h(sum+tap(uv+h2(diag*step)*h(h(float(i)*.5)+.25),p,normal));
        }
    }
    float mean=h(sum/h(uHigh!=0?16.0:8.0));
    colour=vec4(h(clamp(1.0-min(h(uNative.z*uKernel.z*mean),h(uFalloff.z)),0.0,1.0)));
}
)";
        GLuint vs=compile(GL_VERTEX_SHADER,vertex),fs=0;
        try{fs=compile(GL_FRAGMENT_SHADER,fragment);}catch(...){glDeleteShader(vs);throw;}
        program_=glCreateProgram();glAttachShader(program_,vs);glAttachShader(program_,fs);glLinkProgram(program_);
        glDeleteShader(vs);glDeleteShader(fs);GLint ok=0;glGetProgramiv(program_,GL_LINK_STATUS,&ok);
        if(!ok)throw std::runtime_error("SSAO program link failed");
        glGenVertexArrays(1,&vao_);glGenFramebuffers(1,&fbo_);glGenRenderbuffers(1,&depth_);
        glGenTextures(5,texture_.data());glActiveTexture(GL_TEXTURE0);
        // Purpose/invocation: capability-qualified filtering at context creation.
        // Contract: R16F stays linear; R32F falls back to explicit highp bilinear.
        // Verification: missing-extension host path uses the production shader.
        GLint extensions=0;glGetIntegerv(GL_NUM_EXTENSIONS,&extensions);
        for(GLint i=0;i<extensions;i++) {
            const auto* name=reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS,i));
            if(name && std::strcmp(name,"GL_OES_texture_float_linear")==0)floatLinear_=true;
        }
        for(int i=0;i<5;i++){glBindTexture(GL_TEXTURE_2D,texture_[i]);parameters(GL_CLAMP_TO_EDGE,i<2 && !floatLinear_?GL_NEAREST:GL_LINEAR);}
        glGenTextures(1,&noise_);glBindTexture(GL_TEXTURE_2D,noise_);
        auto bytes=daVinciNoise();glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,16,16,0,GL_RGBA,GL_UNSIGNED_BYTE,bytes.data());
        parameters(GL_REPEAT);
    }
    static void parameters(GLint wrap,GLint filter=GL_LINEAR) {
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,filter);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,filter);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,wrap);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,wrap);
    }
};
}
