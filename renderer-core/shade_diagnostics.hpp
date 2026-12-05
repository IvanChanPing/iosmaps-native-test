#pragma once
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <EGL/egl.h>
#include <array>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <sstream>
#include <iomanip>

namespace iosmaps {
// Purpose: observe 3D submission cost without modifying rendering decisions.
// Invocation: Java frame boundaries and native pass scopes on the GL owner thread.
// Contract: fixed storage; asynchronous timestamps (elapsed fallback), no waits/finish/flush;
// exhausted/disjoint queries discard the whole GPU frame, never partial averages.
// CPU stages are exclusive wall time, GPU stages partition the command stream.
// Strings are produced only at the one-second report boundary. MAP is inactive.
// Verification: JNI syntax, real-fixture EGL comparison and optional-failure tests.
class ShadeDiagnostics {
public:
    enum Stage { Tile, Material, ShadowCollect, Shadow, DepthCollect, Depth,
        Downsample, Kernel, BlurX, BlurY, Ground, Ribbon, Building, Tree, Label, Other, Count };
    static constexpr int Slots=4, Segments=256;
    bool active=false, due=false;
    // Shared buffer checks receive probed errors at their original check sites.
    inline static thread_local ShadeDiagnostics* current=nullptr;
    static GLenum renderError() {return current?current->getError():glGetError();}
    int stage=Other;
    std::array<unsigned,Count> errors{};
    std::array<unsigned long long,Count> draws{},triangles{},runs{};
    unsigned long long casters=0,receivers=0,depthSubmissions=0;
    static long long now() { return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count(); }
    void begin(bool enabled) {
        current=this;active=enabled;if(!enabled)return;
        initialize();poll();
        frameCpu.fill(0);frameDraws.fill(0);frameTriangles.fill(0);frameStart=stamp=now();stage=Other;
        if(!reportAt)reportAt=frameStart;
        due=frameStart-reportAt>=1000000000LL;
        writing=-1;
        if(gpu)for(int i=0;i<Slots;i++)if(!slots[i].pending){writing=i;slots[i].used=0;slots[i].invalid=false;slots[i].issuedAt=frameStart;break;}
        if(gpu && writing<0)++dropped;
        openQuery();
    }
    // Purpose: partition nested/interleaved pass timing without per-item allocation.
    // Contract: unchanged stage is a no-op; caller restores prior stage on all exits.
    int enter(int next) {
        int previous=stage;if(!active || previous==next)return previous;
        closeSegment();stage=next;openQuery();return previous;
    }
    void addCounts(int pass,unsigned long long calls,unsigned long long n) {
        if(active){draws[pass]+=calls;triangles[pass]+=n;frameDraws[pass]+=calls;frameTriangles[pass]+=n;}
    }
    void count(unsigned long long n) { addCounts(stage,1,n); }
    void ran() {if(active)++runs[stage];}
    void error(GLenum e) {if(active && e!=GL_NO_ERROR)errors[stage]|=1u<<(e>=0x500 && e<=0x507?e-0x500:8);}
    // A pass probe must not hide an error from the renderer's next original check.
    // Keep at most the distinct GLES error flags; original check/drain sites use getError.
    void probe(bool force=false) {
        if(!active || (!due && !force))return;
        for(GLenum e=glGetError();e!=GL_NO_ERROR;e=glGetError()) {
            error(e);bool found=false;for(int i=0;i<errorCount;i++)found|=pendingErrors[i]==e;
            if(!found && errorCount<int(pendingErrors.size()))pendingErrors[errorCount++]=e;
        }
    }
    GLenum getError() {
        GLenum e;
        if(errorCount){e=pendingErrors[0];for(int i=1;i<errorCount;i++)pendingErrors[i-1]=pendingErrors[i];--errorCount;}
        else e=glGetError();
        error(e);return e;
    }
    void finish() {
        if(!active)return;
        closeSegment();
        const auto elapsed=now()-frameStart;
        ++frames;total+=elapsed;totalMax=std::max(totalMax,elapsed);
        const auto shadow=frameCpu[ShadowCollect]+frameCpu[Shadow];shadowTotal+=shadow;shadowMax=std::max(shadowMax,shadow);
        over16+=elapsed>16700000;over33+=elapsed>33000000;
        for(int i=0;i<Count;i++){cpu[i]+=frameCpu[i];cpuMax[i]=std::max(cpuMax[i],frameCpu[i]);
            drawMax[i]=std::max(drawMax[i],frameDraws[i]);triangleMax[i]=std::max(triangleMax[i],frameTriangles[i]);}
        if(writing>=0){auto& s=slots[writing];s.pending=s.used>0;if(s.invalid)++dropped;writing=-1;}
    }
    std::string report() {
        if(!active || !due)return {};
        std::ostringstream o;o<<std::fixed<<std::setprecision(3);
        o<<"DBG/perf3d frames="<<frames<<" cpuTotalMs(avg/max)="<<total/(1e6*frames)<<'/'<<totalMax/1e6
         <<" over16.7="<<over16<<" over33="<<over33<<" gpuFrames="<<gpuFrames<<" gpuDropped="<<dropped<<" disjoint="<<disjoint<<" invalidGpuFrames="<<invalidTimes;
        o<<" shadowCollect+PassCpuMs="<<shadowTotal/(1e6*frames)<<'/'<<shadowMax/1e6<<" gpuTotalSegmentsMs=";
        if(gpuFrames)o<<gpuTotal/(1e6*gpuFrames)<<'/'<<gpuTotalMax/1e6;else o<<"NA";
        if(!capReported){o<<" EXT_disjoint_timer_query="<<(extension?"present":"absent")<<" gpuTiming="<<(gpu?(timestamps?"timestamp-pairs":"elapsed-query"):"unavailable;CPU-wall-only")<<" queryBits="<<bits<<" timestampBits="<<timestampBits;capReported=true;}
        static const char* names[]={"tileUpload","materialResolve","shadowCollect","shadowPass","ssaoCollect","ssaoDepth",
            "downsample","kernel","blurX","blurY","ground","ribbon","building","tree","label","other"};
        for(int i=0;i<Count;i++) {
            o<<' '<<names[i]<<"={cpu:"<<cpu[i]/(1e6*frames)<<'/'<<cpuMax[i]/1e6<<",gpu:";
            if(gpuFrames)o<<gpuSum[i]/(1e6*gpuFrames)<<'/'<<gpuMax[i]/1e6;else o<<"NA";
            o<<",draw:"<<draws[i]<<",tri:"<<triangles[i]<<",drawAvgMax:"<<draws[i]/double(frames)<<'/'<<drawMax[i]
             <<",triAvgMax:"<<triangles[i]/double(frames)<<'/'<<triangleMax[i]
             <<",ran:"<<(runs[i]!=0 || draws[i]!=0)<<",glMask:0x"<<std::hex<<errors[i]<<std::dec<<'}';
        }
        o<<" shadowCasters="<<casters<<" depthSubmissions="<<depthSubmissions<<" receivers="<<receivers
         <<" counts=interval_totals times=per_frame_avg/max_ms glMaskBits=GL_0500..0507,other";
        frames=over16=over33=gpuFrames=dropped=disjoint=invalidTimes=0;total=totalMax=shadowTotal=shadowMax=gpuTotal=gpuTotalMax=0;
        cpu.fill(0);cpuMax.fill(0);gpuSum.fill(0);gpuMax.fill(0);draws.fill(0);triangles.fill(0);runs.fill(0);errors.fill(0);
        drawMax.fill(0);triangleMax.fill(0);
        casters=receivers=depthSubmissions=0;reportAt=now();return o.str();
    }
    void release(bool current) {
        if(current && queryOpen){if(!timestamps)stop(GL_TIME_ELAPSED_EXT);queryOpen=false;}
        if(current && generated)for(auto& s:slots)del(Segments*2,s.ids.data());
        generated=false;active=false;
        if(ShadeDiagnostics::current==this)ShadeDiagnostics::current=nullptr;
    }
    struct Scope {
        ShadeDiagnostics* d;int previous;
        Scope(ShadeDiagnostics* value,int next):d(value),previous(value?value->enter(next):0){}
        ~Scope(){if(d)d->enter(previous);}
    };
private:
    struct Slot {std::array<GLuint,Segments*2> ids{};std::array<int,Segments> stages{};int used=0;long long issuedAt=0;bool pending=false,invalid=false;};
    std::array<Slot,Slots> slots{};
    bool initialized=false,extension=false,gpu=false,generated=false,queryOpen=false,capReported=false;
    int bits=0,timestampBits=0,writing=-1,errorCount=0;
    bool timestamps=false;
    std::array<GLenum,16> pendingErrors{};
    long long frameStart=0,stamp=0,reportAt=0,total=0,totalMax=0;
    long long shadowTotal=0,shadowMax=0,gpuTotal=0,gpuTotalMax=0;
    unsigned long long frames=0,over16=0,over33=0,gpuFrames=0,dropped=0,disjoint=0,invalidTimes=0;
    std::array<long long,Count> frameCpu{},cpu{},cpuMax{},gpuSum{},gpuMax{};
    std::array<unsigned long long,Count> frameDraws{},frameTriangles{},drawMax{},triangleMax{};
    PFNGLGENQUERIESEXTPROC gen=nullptr;
    PFNGLDELETEQUERIESEXTPROC del=nullptr;
    PFNGLBEGINQUERYEXTPROC start=nullptr;
    PFNGLENDQUERYEXTPROC stop=nullptr;
    PFNGLGETQUERYIVEXTPROC query=nullptr;
    PFNGLGETQUERYOBJECTUIVEXTPROC available=nullptr;
    PFNGLGETQUERYOBJECTUI64VEXTPROC result=nullptr;
    PFNGLQUERYCOUNTEREXTPROC counter=nullptr;
    void initialize() {
        if(initialized)return;initialized=true;
        probe(true); // retain pre-existing rendering errors before optional query setup
        GLint n=0;glGetIntegerv(GL_NUM_EXTENSIONS,&n);
        for(int i=0;i<n;i++){auto s=reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS,i));if(s && !std::strcmp(s,"GL_EXT_disjoint_timer_query"))extension=true;}
        if(!extension)return;
        gen=reinterpret_cast<PFNGLGENQUERIESEXTPROC>(eglGetProcAddress("glGenQueriesEXT"));
        del=reinterpret_cast<PFNGLDELETEQUERIESEXTPROC>(eglGetProcAddress("glDeleteQueriesEXT"));
        start=reinterpret_cast<PFNGLBEGINQUERYEXTPROC>(eglGetProcAddress("glBeginQueryEXT"));
        stop=reinterpret_cast<PFNGLENDQUERYEXTPROC>(eglGetProcAddress("glEndQueryEXT"));
        query=reinterpret_cast<PFNGLGETQUERYIVEXTPROC>(eglGetProcAddress("glGetQueryivEXT"));
        available=reinterpret_cast<PFNGLGETQUERYOBJECTUIVEXTPROC>(eglGetProcAddress("glGetQueryObjectuivEXT"));
        result=reinterpret_cast<PFNGLGETQUERYOBJECTUI64VEXTPROC>(eglGetProcAddress("glGetQueryObjectui64vEXT"));
        counter=reinterpret_cast<PFNGLQUERYCOUNTEREXTPROC>(eglGetProcAddress("glQueryCounterEXT"));
        if(!gen || !del || !start || !stop || !query || !available || !result)return;
        query(GL_TIME_ELAPSED_EXT,GL_QUERY_COUNTER_BITS_EXT,&bits);
        query(GL_TIMESTAMP_EXT,GL_QUERY_COUNTER_BITS_EXT,&timestampBits);timestamps=counter && timestampBits>0;
        if(!bits && !timestamps)return;
        GLint existing=0;query(GL_TIME_ELAPSED_EXT,GL_CURRENT_QUERY_EXT,&existing);if(existing)return;
        for(auto& s:slots)gen(Segments*2,s.ids.data());generated=true;gpu=true;
        GLint ignored=0;glGetIntegerv(GL_GPU_DISJOINT_EXT,&ignored);
        // Query allocation refusal affects only profiling, not optional render effects.
        for(GLenum e=glGetError();e!=GL_NO_ERROR;e=glGetError()){error(e);gpu=false;}
    }
    void openQuery() {
        stamp=now();if(!gpu || writing<0)return;
        auto& s=slots[writing];if(s.used==Segments){s.invalid=true;return;}
        s.stages[s.used]=stage;
        if(timestamps)counter(s.ids[s.used*2],GL_TIMESTAMP_EXT);else start(GL_TIME_ELAPSED_EXT,s.ids[s.used*2]);
        queryOpen=true;
    }
    void closeSegment() {
        frameCpu[stage]+=now()-stamp;
        if(queryOpen){auto& s=slots[writing];if(timestamps)counter(s.ids[s.used*2+1],GL_TIMESTAMP_EXT);else stop(GL_TIME_ELAPSED_EXT);++s.used;queryOpen=false;}
    }
    void poll() {
        if(!gpu)return;
        GLint bad=0;glGetIntegerv(GL_GPU_DISJOINT_EXT,&bad);
        if(bad){++disjoint;for(auto& s:slots)if(s.pending)s.invalid=true;}
        for(auto& s:slots)if(s.pending){
            bool ready=true;for(int i=0;i<s.used && ready;i++)for(int k=0;k<(timestamps?2:1);k++){
                GLuint a=0;available(s.ids[i*2+k],GL_QUERY_RESULT_AVAILABLE_EXT,&a);if(!a){ready=false;break;}}
            if(!ready)continue;
            if(!s.invalid){
                std::array<long long,Count> sums{};GLuint64 sum=0;
                const auto age=static_cast<GLuint64>(now()-s.issuedAt);
                const int precision=timestamps?timestampBits:bits;
                bool invalid=precision<64 && age>=(GLuint64(1)<<precision);
                for(int i=0;i<s.used;i++){
                    GLuint64 n=0;result(s.ids[i*2],GL_QUERY_RESULT_EXT,&n);
                    if(timestamps){GLuint64 end=0;result(s.ids[i*2+1],GL_QUERY_RESULT_EXT,&end);n=end-n;if(timestampBits<64)n&=(GLuint64(1)<<timestampBits)-1;}
                    // A completed segment cannot outlive issue-to-read wall time.
                    // Reject corruption/wrap for the whole frame; never invent a GPU duration.
                    if(n>age || sum>age-n){invalid=true;break;}sum+=n;sums[s.stages[i]]+=n;
                }
                // Bracket retrieval as well as submission: a clock transition
                // during availability/result reads invalidates pending GPU frames.
                GLint changed=0;glGetIntegerv(GL_GPU_DISJOINT_EXT,&changed);
                if(changed){++disjoint;invalid=true;for(auto& pending:slots)if(pending.pending)pending.invalid=true;}
                if(invalid)++invalidTimes;
                else {for(int i=0;i<Count;i++){gpuSum[i]+=sums[i];gpuMax[i]=std::max(gpuMax[i],sums[i]);}
                    gpuTotal+=sum;gpuTotalMax=std::max(gpuTotalMax,static_cast<long long>(sum));++gpuFrames;}
            }
            s.pending=false;
        }
    }
};
}
