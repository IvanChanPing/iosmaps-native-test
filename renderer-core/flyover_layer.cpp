// One decoded Flyover tile. The vertex layouts, shaders and draw states mirror
// verify_flyover_render.cpp; this file is separate so the host reference stays intact.
#include <GLES3/gl3.h>
#include <jni.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace {
struct Layer {
    GLuint meshProgram = 0, splatProgram = 0, meshVao = 0, meshVbo = 0;
    GLuint splatVao = 0, splatVbo = 0, atlas = 0;
    GLsizei meshCount = 0, splatCount = 0;
    float cx = 0, cy = 0, cz = 0, half = 1;
};
void check(bool good, const char* message) {
    if (!good) throw std::invalid_argument(message);
}
std::vector<std::uint8_t> bytes(JNIEnv* env, jbyteArray input) {
    check(input != nullptr, "Missing Flyover asset");
    const auto size = env->GetArrayLength(input);
    std::vector<std::uint8_t> out(size);
    if (size) env->GetByteArrayRegion(input, 0, size, reinterpret_cast<jbyte*>(out.data()));
    return out;
}
template <typename T> std::vector<T> typed(const std::vector<std::uint8_t>& in) {
    check(in.size() % sizeof(T) == 0, "Invalid Flyover array length");
    std::vector<T> out(in.size() / sizeof(T));
    std::memcpy(out.data(), in.data(), in.size());
    return out;
}
GLuint shader(GLenum kind, const char* source) {
    GLuint name = glCreateShader(kind);
    glShaderSource(name, 1, &source, nullptr);
    glCompileShader(name);
    GLint good = 0; glGetShaderiv(name, GL_COMPILE_STATUS, &good);
    if (!good) { glDeleteShader(name); throw std::runtime_error("Flyover shader compilation failed"); }
    return name;
}
GLuint program(const char* vertex, const char* fragment) {
    GLuint vs = shader(GL_VERTEX_SHADER, vertex), fs = shader(GL_FRAGMENT_SHADER, fragment);
    GLuint name = glCreateProgram();
    glAttachShader(name, vs); glAttachShader(name, fs); glLinkProgram(name);
    GLint good = 0; glGetProgramiv(name, GL_LINK_STATUS, &good);
    glDeleteShader(vs); glDeleteShader(fs);
    if (!good) { glDeleteProgram(name); throw std::runtime_error("Flyover program link failed"); }
    return name;
}
void release(Layer* p) {
    if (!p) return;
    glDeleteBuffers(1, &p->meshVbo); glDeleteVertexArrays(1, &p->meshVao);
    glDeleteBuffers(1, &p->splatVbo); glDeleteVertexArrays(1, &p->splatVao);
    glDeleteTextures(1, &p->atlas);
    glDeleteProgram(p->meshProgram); glDeleteProgram(p->splatProgram);
    delete p;
}
void fail(JNIEnv* env, const char* message) {
    auto cls = env->FindClass("java/lang/IllegalStateException");
    if (cls) env->ThrowNew(cls, message);
}
void perspective(float fovy, float aspect, float n, float f, float* m) {
    const float t = 1.f / std::tan(fovy * .5f);
    std::fill(m, m + 16, 0.f);
    m[0] = t / aspect; m[5] = t; m[10] = (f + n) / (n - f);
    m[11] = -1.f; m[14] = 2.f * f * n / (n - f);
}
void lookAt(const float* eye, const float* c, const float* up, float* m) {
    float f[3] = {c[0]-eye[0], c[1]-eye[1], c[2]-eye[2]};
    float fl = std::sqrt(f[0]*f[0]+f[1]*f[1]+f[2]*f[2]); for (float& x : f) x /= fl;
    float s[3] = {f[1]*up[2]-f[2]*up[1], f[2]*up[0]-f[0]*up[2], f[0]*up[1]-f[1]*up[0]};
    float sl = std::sqrt(s[0]*s[0]+s[1]*s[1]+s[2]*s[2]); for (float& x : s) x /= sl;
    float u[3] = {s[1]*f[2]-s[2]*f[1], s[2]*f[0]-s[0]*f[2], s[0]*f[1]-s[1]*f[0]};
    m[0]=s[0]; m[4]=s[1]; m[8]=s[2]; m[12]=-(s[0]*eye[0]+s[1]*eye[1]+s[2]*eye[2]);
    m[1]=u[0]; m[5]=u[1]; m[9]=u[2]; m[13]=-(u[0]*eye[0]+u[1]*eye[1]+u[2]*eye[2]);
    m[2]=-f[0]; m[6]=-f[1]; m[10]=-f[2]; m[14]=f[0]*eye[0]+f[1]*eye[1]+f[2]*eye[2];
    m[3]=0; m[7]=0; m[11]=0; m[15]=1;
}
void multiply(const float* a, const float* b, float* o) {
    for (int col=0; col<4; ++col) for (int row=0; row<4; ++row) {
        float sum=0; for (int k=0; k<4; ++k) sum += a[k*4+row]*b[col*4+k];
        o[col*4+row]=sum;
    }
}
constexpr const char* meshVs = R"(#version 300 es
layout(location=0) in vec3 aPos;
layout(location=1) in vec2 aUv;
uniform mat4 uMVP;
out vec2 vUv;
void main() { vUv = vec2(aUv.x, 1.0 - aUv.y); gl_Position = uMVP * vec4(aPos, 1.0); })";
constexpr const char* meshFs = R"(#version 300 es
precision mediump float;
in vec2 vUv;
uniform sampler2D uTex;
out vec4 colour;
void main() { colour = texture(uTex, vUv); })";
constexpr const char* splatVs = R"(#version 300 es
layout(location=0) in vec3 aPos;
layout(location=1) in vec4 aCol;
uniform mat4 uMVP;
out vec4 vCol;
void main() { vCol = aCol; gl_Position = uMVP * vec4(aPos, 1.0); })";
constexpr const char* splatFs = R"(#version 300 es
precision mediump float;
in vec4 vCol;
out vec4 colour;
void main() { colour = vCol; })";
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_iosmaps_renderer_demo_NativeFlyoverLayer_create(JNIEnv* env, jclass,
        jbyteArray xyzBytes, jbyteArray uvBytes, jbyteArray positionBytes, jbyteArray uvIndexBytes,
        jbyteArray faceBytes, jbyteArray splatBytes, jbyteArray materialBytes,
        jbyteArray atlasBytes, jint aw, jint ah) {
    Layer* p = new Layer;
    try {
        auto xyz = typed<float>(bytes(env, xyzBytes)), uv = typed<float>(bytes(env, uvBytes));
        auto pi = typed<std::uint32_t>(bytes(env, positionBytes));
        auto ui = typed<std::uint32_t>(bytes(env, uvIndexBytes));
        auto faces = typed<std::uint32_t>(bytes(env, faceBytes));
        auto splat = typed<float>(bytes(env, splatBytes));
        auto mat = bytes(env, materialBytes), atlas = bytes(env, atlasBytes);
        if (env->ExceptionCheck()) { release(p); return 0; }
        check(xyz.size()%3==0 && uv.size()%2==0 && pi.size()==ui.size() && pi.size()%3==0,
                "Invalid Flyover mesh arrays");
        check(faces.size()==pi.size()/3 && std::all_of(faces.begin(), faces.end(), [](auto x){return x==0;}),
                "Flyover tile requires another atlas");
        check(aw>0 && ah>0 && atlas.size()==static_cast<size_t>(aw)*ah*4,
                "Invalid Flyover atlas dimensions");
        check(!pi.empty() && splat.size()%9==0 && mat.size()==splat.size()/9*20,
                "Invalid Flyover splat arrays");
        std::vector<float> mesh(pi.size()*5), sv(splat.size()/3*7);
        float minx=1e30f,miny=1e30f,minz=1e30f,maxx=-1e30f,maxy=-1e30f,maxz=-1e30f;
        for (size_t i=0; i<pi.size(); ++i) {
            check(pi[i]<xyz.size()/3 && ui[i]<uv.size()/2, "Flyover mesh index out of bounds");
            float* v=mesh.data()+i*5;
            v[0]=xyz[pi[i]*3]; v[1]=xyz[pi[i]*3+1]; v[2]=xyz[pi[i]*3+2];
            v[3]=uv[ui[i]*2]; v[4]=uv[ui[i]*2+1];
            minx=std::min(minx,v[0]); maxx=std::max(maxx,v[0]);
            miny=std::min(miny,v[1]); maxy=std::max(maxy,v[1]);
            minz=std::min(minz,v[2]); maxz=std::max(maxz,v[2]);
        }
        p->cx=(minx+maxx)*.5f; p->cy=(miny+maxy)*.5f; p->cz=(minz+maxz)*.5f;
        p->half=std::max({maxx-minx,maxy-miny,maxz-minz})*.5f*1.05f;
        check(p->half>0, "Degenerate Flyover mesh");
        for (size_t r=0; r<mat.size()/20; ++r) for (int v=0; v<3; ++v) {
            float* o=sv.data()+(r*3+v)*7;
            size_t q=(r*3+v)*3;
            o[0]=splat[q]; o[1]=splat[q+1]; o[2]=splat[q+2];
            for (int c=0;c<4;++c) o[3+c]=mat[r*20+c]/255.f;
        }
        p->meshProgram=program(meshVs,meshFs); p->splatProgram=program(splatVs,splatFs);
        glGenTextures(1,&p->atlas); glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D,p->atlas);
        glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,aw,ah,0,GL_RGBA,GL_UNSIGNED_BYTE,atlas.data());
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
        glGenVertexArrays(1,&p->meshVao); glBindVertexArray(p->meshVao);
        glGenBuffers(1,&p->meshVbo); glBindBuffer(GL_ARRAY_BUFFER,p->meshVbo);
        glBufferData(GL_ARRAY_BUFFER,mesh.size()*sizeof(float),mesh.data(),GL_STATIC_DRAW);
        glEnableVertexAttribArray(0); glVertexAttribPointer(0,3,GL_FLOAT,GL_FALSE,20,nullptr);
        glEnableVertexAttribArray(1); glVertexAttribPointer(1,2,GL_FLOAT,GL_FALSE,20,reinterpret_cast<void*>(12));
        glGenVertexArrays(1,&p->splatVao); glBindVertexArray(p->splatVao);
        glGenBuffers(1,&p->splatVbo); glBindBuffer(GL_ARRAY_BUFFER,p->splatVbo);
        glBufferData(GL_ARRAY_BUFFER,sv.size()*sizeof(float),sv.data(),GL_STATIC_DRAW);
        glEnableVertexAttribArray(0); glVertexAttribPointer(0,3,GL_FLOAT,GL_FALSE,28,nullptr);
        glEnableVertexAttribArray(1); glVertexAttribPointer(1,4,GL_FLOAT,GL_FALSE,28,reinterpret_cast<void*>(12));
        p->meshCount=static_cast<GLsizei>(pi.size()); p->splatCount=static_cast<GLsizei>(splat.size()/3);
        check(glGetError()==GL_NO_ERROR,"Flyover upload failed");
        return reinterpret_cast<jlong>(p);
    } catch (const std::exception& e) { release(p); fail(env,e.what()); return 0; }
}

extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeFlyoverLayer_draw(JNIEnv* env,jclass,jlong handle,jint width,jint height,
        jfloat offsetX,jfloat offsetY,jfloat scale) {
    auto* p=reinterpret_cast<Layer*>(handle);
    if (!p || width<=0 || height<=0) return;
    constexpr float PI=3.14159265f, E=40.f*PI/180.f, A=45.f*PI/180.f;
    const float half=p->half/std::max(.01f,scale);
    const float dist=half/std::tan(45.f*PI/360.f)*1.4f;
    const float center[3]={p->cx+offsetX,p->cy+offsetY,p->cz};
    const float eye[3]={center[0]+dist*std::cos(E)*std::cos(A),
            center[1]+dist*std::cos(E)*std::sin(A),center[2]-dist*std::sin(E)};
    const float up[3]={0,0,-1}; float proj[16],view[16],mvp[16];
    perspective(45.f*PI/180.f,static_cast<float>(width)/height,half*.05f,dist+half*4.f,proj);
    lookAt(eye,center,up,view); multiply(proj,view,mvp);
    glViewport(0,0,width,height); glClearColor(20.f/255,20.f/255,40.f/255,1);
    glClear(GL_COLOR_BUFFER_BIT|GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glDisable(GL_CULL_FACE); glDisable(GL_BLEND);
    glDepthMask(GL_TRUE); glUseProgram(p->meshProgram);
    glUniformMatrix4fv(glGetUniformLocation(p->meshProgram,"uMVP"),1,GL_FALSE,mvp);
    glUniform1i(glGetUniformLocation(p->meshProgram,"uTex"),0);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D,p->atlas);
    glBindVertexArray(p->meshVao); glDrawArrays(GL_TRIANGLES,0,p->meshCount);
    glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(p->splatProgram);
    glUniformMatrix4fv(glGetUniformLocation(p->splatProgram,"uMVP"),1,GL_FALSE,mvp);
    glBindVertexArray(p->splatVao); glDepthMask(GL_FALSE);
    glDrawArrays(GL_TRIANGLES,0,p->splatCount);
    glDepthMask(GL_TRUE); glDisable(GL_BLEND);
    if (glGetError()!=GL_NO_ERROR) fail(env,"Flyover draw failed");
}

extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeFlyoverLayer_destroy(JNIEnv*,jclass,jlong handle) {
    release(reinterpret_cast<Layer*>(handle));
}

extern "C" JNIEXPORT void JNICALL
Java_com_iosmaps_renderer_demo_NativeFlyoverLayer_abandon(JNIEnv*,jclass,jlong handle) {
    // GLSurfaceView has already discarded this context and its GL names.
    delete reinterpret_cast<Layer*>(handle);
}
