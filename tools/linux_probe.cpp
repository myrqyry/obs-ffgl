// Isolated libobs qualification using unmodified Resolume SDK examples.
#include <GL/glew.h>
#include "gl_state_guard.h"
#include <obs.h>
#include <obs-module.h>
#include <graphics/graphics.h>
#include <graphics/vec4.h>
#include <array>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <thread>
#include <chrono>
#include <cmath>
#include <util/platform.h>
using Pixel=std::array<unsigned char,4>;
static std::vector<Pixel> capture(obs_source_t *s, unsigned w, unsigned h, bool composite=false) {
  std::vector<Pixel> result;
  obs_enter_graphics();
  auto *target=gs_texrender_create(GS_RGBA,GS_ZS_NONE);
  auto *stage=gs_stagesurface_create(w,h,GS_RGBA);
  if(target && stage && gs_texrender_begin(target,w,h)) {
    vec4 clear{}; if(composite)vec4_set(&clear,0.2f,0.4f,0.6f,1.0f); gs_clear(GS_CLEAR_COLOR,&clear,0,0);
    gs_projection_push(); gs_matrix_push(); gs_matrix_identity();
    gs_ortho(0,float(w),0,float(h),-100,100);
    gs_blend_state_push();
    if(composite)gs_blend_function_separate(GS_BLEND_SRCALPHA,GS_BLEND_INVSRCALPHA,GS_BLEND_ONE,GS_BLEND_INVSRCALPHA);
    else gs_blend_function(GS_BLEND_ONE,GS_BLEND_ZERO);
    obs_source_video_render(s);
    gs_blend_state_pop(); gs_matrix_pop(); gs_projection_pop();
    gs_texrender_end(target);
    gs_stage_texture(stage,gs_texrender_get_texture(target));
    uint8_t *data=nullptr; uint32_t pitch=0;
    if(gs_stagesurface_map(stage,&data,&pitch)) {
      for(unsigned y=0;y<h;y++) for(unsigned x=0;x<w;x++) {
        auto *p=data+y*pitch+4*x; result.push_back({p[0],p[1],p[2],p[3]});
      }
      gs_stagesurface_unmap(stage);
    }
  }
  if(stage)gs_stagesurface_destroy(stage);
  if(target)gs_texrender_destroy(target);
  obs_leave_graphics();
  return result;
}
static bool guardCheck() {
  obs_enter_graphics();
  GLfloat original[4]{}, after[4]{};
  glGetFloatv(GL_COLOR_CLEAR_VALUE, original);
  glClearColor(0.125f,0.25f,0.5f,0.75f);
  GLint oldRead=0, nowRead=0;
  glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING,&oldRead);
  GLuint guestFbo=0;
  glGenFramebuffers(1,&guestFbo);
  {
    obsffgl::GlStateGuard guard;
    glBindFramebuffer(GL_READ_FRAMEBUFFER,guestFbo);
    glClearColor(1.f,0.f,1.f,0.f);
  }
  glGetFloatv(GL_COLOR_CLEAR_VALUE,after);
  glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING,&nowRead);
  const bool clearOk=after[0]==0.125f && after[1]==0.25f && after[2]==0.5f && after[3]==0.75f;
  const bool readOk=nowRead==oldRead;
  glBindFramebuffer(GL_READ_FRAMEBUFFER,oldRead);
  glDeleteFramebuffers(1,&guestFbo);
  glClearColor(original[0],original[1],original[2],original[3]);
  obs_leave_graphics();
  std::printf("FFGL_GL_STATE clear=%d read_fbo=%d\n",clearOk,readOk);
  return clearOk&&readOk;
}
static std::vector<uint8_t> captureExtended(obs_source_t* source, gs_color_space space=GS_CS_709_EXTENDED) {
  std::vector<uint8_t> bytes;
  obs_enter_graphics();
  auto* target=gs_texrender_create(GS_RGBA16F,GS_ZS_NONE);
  auto* stage=gs_stagesurface_create(64,64,GS_RGBA16F);
  if(target&&stage&&gs_texrender_begin_with_color_space(target,64,64,space)) {
    vec4 clear{};gs_clear(GS_CLEAR_COLOR,&clear,0,0);
    gs_projection_push();gs_matrix_push();gs_matrix_identity();
    gs_ortho(0,64,0,64,-100,100);
    gs_blend_state_push();gs_blend_function(GS_BLEND_ONE,GS_BLEND_ZERO);
    obs_source_video_render(source);
    gs_blend_state_pop();gs_matrix_pop();gs_projection_pop();
    gs_texrender_end(target);
    gs_stage_texture(stage,gs_texrender_get_texture(target));
    uint8_t* data=nullptr;uint32_t pitch=0;
    if(gs_stagesurface_map(stage,&data,&pitch)) {
      for(unsigned y=0;y<64;y++)bytes.insert(bytes.end(),data+y*pitch,data+y*pitch+64*8);
      gs_stagesurface_unmap(stage);
    }
  }
  if(stage)gs_stagesurface_destroy(stage);
  if(target)gs_texrender_destroy(target);
  obs_leave_graphics();
  return bytes;
}
static void nextFrame() {
  std::this_thread::sleep_for(std::chrono::milliseconds(120));
}
static bool compare(const std::vector<Pixel>& a,const std::vector<Pixel>& b,int delta) {
  if(a.empty() || a.size()!=b.size())return false;
  for(size_t i=0;i<a.size();++i) {
    if(std::abs(int(b[i][0])-std::clamp(int(a[i][0])+delta,0,255))>2)return false;
    for(int c=1;c<4;c++)if(std::abs(int(a[i][c])-int(b[i][c]))>2)return false;
  }
  return true;
}
static obs_source_t* gradientSource(const char* name,const char* path,unsigned w,unsigned h) {
  auto* settings=obs_data_create();
  obs_data_set_string(settings,"ffgl_plugin",path);
  obs_data_set_int(settings,"ffgl_width",w);
  obs_data_set_int(settings,"ffgl_height",h);
  auto* result=obs_source_create("ffgl_source",name,settings,nullptr);
  obs_data_release(settings);
  return result;
}
// Paced, warm source-chain benchmark. No per-frame staging/readback.
// GL timestamp pairs are collected after the run, not synchronously in render.
static bool benchmarkPhase(obs_source_t* source,unsigned w,unsigned h,unsigned frames,const char* phase) {
  using Clock=std::chrono::steady_clock;
  std::vector<GLuint> queries(2*frames);
  std::vector<double> cpu,gpu;
  cpu.reserve(frames);gpu.reserve(frames);
  obs_enter_graphics();
  auto* target=gs_texrender_create(GS_RGBA,GS_ZS_NONE);
  GLint timestampBits=0;
  const bool supported=(GLEW_VERSION_3_3||GLEW_ARB_timer_query) &&
    glQueryCounter && glGetQueryObjectui64v;
  if(supported)glGetQueryiv(GL_TIMESTAMP,GL_QUERY_COUNTER_BITS,&timestampBits);
  const bool gpuTiming=supported && timestampBits>0 && !std::getenv("OBS_FFGL_BENCH_CPU_ONLY");
  if(gpuTiming)glGenQueries(GLsizei(queries.size()),queries.data());
  obs_leave_graphics();
  bool ok=target!=nullptr && (!gpuTiming ||
    std::all_of(queries.begin(),queries.end(),[](GLuint q){return q!=0;}));
  auto draw=[&](unsigned frame,bool measure) {
    obs_enter_graphics();
    const auto start=Clock::now();
    if(measure&&gpuTiming)glQueryCounter(queries[2*frame],GL_TIMESTAMP);
    gs_texrender_reset(target);
    bool drawn=gs_texrender_begin(target,w,h);
    if(drawn) {
      vec4 clear{};gs_clear(GS_CLEAR_COLOR,&clear,0,0);
      gs_projection_push();gs_matrix_push();gs_matrix_identity();
      gs_ortho(0,float(w),0,float(h),-100,100);
      gs_blend_state_push();gs_blend_function(GS_BLEND_ONE,GS_BLEND_ZERO);
      obs_source_video_render(source);
      gs_blend_state_pop();gs_matrix_pop();gs_projection_pop();
      gs_texrender_end(target);
    }
    if(measure&&drawn) {
      if(gpuTiming)glQueryCounter(queries[2*frame+1],GL_TIMESTAMP);
      cpu.push_back(std::chrono::duration<double,std::milli>(Clock::now()-start).count());
    }
    glFlush();
    obs_leave_graphics();
    return drawn;
  };
  if(ok) {
    for(unsigned i=0;i<8;i++) {
      ok &= draw(0,false);
      std::this_thread::sleep_for(std::chrono::milliseconds(17));
    }
    auto deadline=Clock::now();
    for(unsigned i=0;i<frames&&ok;i++) {
      ok &= draw(i,true);
      deadline+=std::chrono::microseconds(16667);
      if(deadline<Clock::now())deadline=Clock::now()+std::chrono::microseconds(16667);
      std::this_thread::sleep_until(deadline);
    }
    // Wait only after measurement, with a bounded deadline.
    auto until=Clock::now()+std::chrono::seconds(3);
    for(unsigned i=0;i<frames&&ok&&gpuTiming;i++) {
      GLint ready=0;
      do {
        obs_enter_graphics();
        glGetQueryObjectiv(queries[2*i+1],GL_QUERY_RESULT_AVAILABLE,&ready);
        obs_leave_graphics();
        if(!ready)std::this_thread::sleep_for(std::chrono::milliseconds(2));
      } while(!ready&&Clock::now()<until);
      if(!ready){std::fprintf(stderr,"GPU query timed out at frame %u\n",i);ok=false;break;}
      GLuint64 begin=0,end=0;
      obs_enter_graphics();
      glGetQueryObjectui64v(queries[2*i],GL_QUERY_RESULT,&begin);
      glGetQueryObjectui64v(queries[2*i+1],GL_QUERY_RESULT,&end);
      obs_leave_graphics();
      if(!begin||end<=begin){std::fprintf(stderr,"Invalid GPU timestamp at frame %u\n",i);ok=false;break;}
      gpu.push_back(double(end-begin)/1e6);
    }
  }
  obs_enter_graphics();
  if(gpuTiming)glDeleteQueries(GLsizei(queries.size()),queries.data());
  if(target)gs_texrender_destroy(target);
  obs_leave_graphics();
  if(!ok||cpu.size()!=frames||(gpuTiming&&gpu.size()!=frames))return false;
  std::sort(cpu.begin(),cpu.end());std::sort(gpu.begin(),gpu.end());
  auto p95=[](const auto& v){return v[size_t(0.95*(v.size()-1))];};
  if(!gpuTiming) {
    std::printf("FFGL_BENCH %ux%u phase=%s n=%u cpu_p50=%.4f cpu_p95=%.4f gpu=unavailable\n",
                w,h,phase,frames,cpu[cpu.size()/2],p95(cpu));
    return true;
  }
  std::printf("FFGL_BENCH %ux%u phase=%s n=%u cpu_p50=%.4f cpu_p95=%.4f gpu_p50=%.4f gpu_p95=%.4f gpu_max=%.4f\n",
              w,h,phase,frames,cpu[cpu.size()/2],p95(cpu),gpu[gpu.size()/2],p95(gpu),gpu.back());
  return true;
}
static bool benchmark(const char* gradient,const char* guest,unsigned w,unsigned h,unsigned frames) {
  auto* source=gradientSource("Benchmark gradient",gradient,w,h);
  if(!source)return false;
  // Populate the worker cache before timing.
  auto* props=obs_source_properties(source);
  if(props)obs_properties_destroy(props);
  bool ok=benchmarkPhase(source,w,h,frames,"gradient");
  auto* settings=obs_data_create();
  obs_data_set_string(settings,"ffgl_plugin",guest);
  obs_data_set_double(settings,"p_MB01_0",0.75);
  obs_data_set_double(settings,"p_MB01_3",0.65);
  obs_data_set_double(settings,"p_MB01_23",1.0);
  auto* filter=obs_source_create("ffgl_effect","Benchmark effect",settings,nullptr);
  obs_data_release(settings);
  if(filter) {
    obs_source_filter_add(source,filter);
    props=obs_source_properties(filter);
    if(props)obs_properties_destroy(props);
    ok &= benchmarkPhase(source,w,h,frames,"macroblock");
    // One final readback proves the guest did not silently bypass.
    auto wet=capture(source,w,h);
    obs_source_filter_remove(source,filter);
    auto dry=capture(source,w,h);
    size_t different=0, visible=0;
    if(wet.size()==dry.size())for(size_t i=0;i<wet.size();i++) {
      const auto& p=wet[i];const auto& q=dry[i];
      if(p[3]>250 && std::max({p[0],p[1],p[2]})>8)++visible;
      if(std::max({std::abs(int(p[0])-q[0]),std::abs(int(p[1])-q[1]),
                   std::abs(int(p[2])-q[2])})>2)++different;
    }
    bool changed=wet.size()==size_t(w)*h && wet.size()==dry.size() &&
      different>wet.size()/100 && visible>wet.size()/100;
    std::printf("FFGL_BENCH_OUTPUT %ux%u changed=%d\n",w,h,changed);
    ok &= changed;
    obs_source_release(filter);
  } else ok=false;
  obs_source_release(source);
  return ok;
}
static const char* hdrName(void*) { return "Qualification extended-range color"; }
static uint32_t hdrSize(void*) { return 64; }
static gs_color_space hdrSpace(void*,size_t,const gs_color_space*) { return GS_CS_709_EXTENDED; }
static void* hdrCreate(obs_data_t*,obs_source_t*) {
  // IEEE binary16: RGB 2.0, 0.5, 0.25, alpha 1.0, beyond SDR white.
  std::array<uint16_t,64*64*4> pixels{};
  for(size_t i=0;i<pixels.size();i+=4) {
    pixels[i]=0x4000;pixels[i+1]=0x3800;pixels[i+2]=0x3400;pixels[i+3]=0x3c00;
  }
  const uint8_t* data=reinterpret_cast<const uint8_t*>(pixels.data());
  obs_enter_graphics();
  auto* texture=gs_texture_create(64,64,GS_RGBA16F,1,&data,0);
  obs_leave_graphics();
  return texture;
}
static void hdrDestroy(void* data) {
  obs_enter_graphics();gs_texture_destroy(static_cast<gs_texture_t*>(data));obs_leave_graphics();
}
static void hdrRender(void* data,gs_effect_t*) {
  auto* effect=obs_get_base_effect(OBS_EFFECT_DEFAULT);
  while(gs_effect_loop(effect,"Draw"))obs_source_draw(static_cast<gs_texture_t*>(data),0,0,64,64,false);
}
static const char* toneName(void*) { return "Qualification tone"; }
static void* toneCreate(obs_data_t*,obs_source_t* source) { return source; }
static void toneDestroy(void*) {}
static void feedTone(obs_source_t* source,float amplitude) {
  std::array<float,480> pcm{};
  obs_source_audio audio{};
  audio.data[0]=reinterpret_cast<const uint8_t*>(pcm.data());
  audio.frames=pcm.size(); audio.speakers=SPEAKERS_MONO;
  audio.format=AUDIO_FORMAT_FLOAT_PLANAR; audio.samples_per_sec=48000;
  for(int block=0;block<70;block++) {
    for(size_t i=0;i<pcm.size();i++)pcm[i]=amplitude*std::sin(2.0*3.141592653589793*120.0*(block*480+i)/48000.0);
    audio.timestamp=os_gettime_ns();
    obs_source_output_audio(source,&audio);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}
int main(int argc,char **argv) {
  if((argc!=5 && argc!=6) || !obs_startup("en-US",nullptr,nullptr))return 2;
  if(const char* data=std::getenv("OBS_FFGL_TEST_CORE_DATA"))obs_add_data_path(data);
  obs_audio_info ai{}; ai.samples_per_sec=48000; ai.speakers=SPEAKERS_STEREO;
  if(!obs_reset_audio(&ai)){obs_shutdown();return 6;}
  obs_source_info toneInfo{};
  toneInfo.id="ffgl_test_tone";toneInfo.type=OBS_SOURCE_TYPE_INPUT;
  toneInfo.output_flags=OBS_SOURCE_AUDIO;toneInfo.get_name=toneName;
  toneInfo.create=toneCreate;toneInfo.destroy=toneDestroy;
  obs_register_source(&toneInfo);
  obs_video_info v{};
  const char* renderer=std::getenv("OBS_FFGL_TEST_GRAPHICS_MODULE");
  v.graphics_module=renderer?renderer:"libobs-opengl"; v.fps_num=std::getenv("OBS_FFGL_BENCH")?60:30;v.fps_den=1;
  v.base_width=v.output_width=64;v.base_height=v.output_height=64;
  v.output_format=VIDEO_FORMAT_RGBA; v.scale_type=OBS_SCALE_DISABLE;
  if(obs_reset_video(&v)!=OBS_VIDEO_SUCCESS){obs_shutdown();return 3;}
  obs_source_info hdrInfo{};
  hdrInfo.id="ffgl_test_hdr";hdrInfo.type=OBS_SOURCE_TYPE_INPUT;
  hdrInfo.output_flags=OBS_SOURCE_VIDEO|OBS_SOURCE_CUSTOM_DRAW|OBS_SOURCE_SRGB;
  hdrInfo.get_name=hdrName;hdrInfo.create=hdrCreate;hdrInfo.destroy=hdrDestroy;
  hdrInfo.get_width=hdrSize;hdrInfo.get_height=hdrSize;
  hdrInfo.video_get_color_space=hdrSpace;hdrInfo.video_render=hdrRender;
  obs_register_source(&hdrInfo);
  obs_module_t *module=nullptr;
  int rc=obs_open_module(&module,argv[1],argv[2]);
  if(rc!=MODULE_SUCCESS || !obs_init_module(module)){std::printf("module failure %d\n",rc);obs_shutdown();return 4;}
  if(const char* mode=std::getenv("OBS_FFGL_BENCH")) {
    bool ok=false;
    if(argc==6 && std::string(mode)=="smoke")ok=benchmark(argv[3],argv[5],64,64,12);
    else if(argc==6 && std::string(mode)=="hd")ok=benchmark(argv[3],argv[5],1920,1080,120);
    else if(argc==6 && std::string(mode)=="4k")ok=benchmark(argv[3],argv[5],3840,2160,120);
    obs_shutdown();return ok?0:7;
  }
  const bool glState=guardCheck();
  obs_data_t *settings=obs_data_create();
  obs_data_set_string(settings,"ffgl_plugin",argv[3]);
  obs_data_set_int(settings,"ffgl_width",64); obs_data_set_int(settings,"ffgl_height",64);
  auto *source=obs_source_create("ffgl_source","Gradient",settings,nullptr);
  obs_data_release(settings);
  if(!source){obs_shutdown();return 5;}
  auto *props=obs_source_properties(source);
  auto *list=props?obs_properties_get(props,"ffgl_plugin"):nullptr;
  bool catalog=false;
  if(list)for(size_t i=0;i<obs_property_list_item_count(list);i++)
    if(std::string(obs_property_list_item_string(list,i))==argv[3])catalog=true;
  const bool metadata=props && obs_properties_get(props,"p_RS01_3");
  if(props)obs_properties_destroy(props);
  std::printf("FFGL_METADATA before_render=%d\n",metadata);
  auto a=capture(source,64,64);
  bool gradient=a.size()==4096;
  if(gradient)for(unsigned y=0;y<64;y++)for(unsigned x=0;x<64;x++){
    const auto p=a[y*64+x];
    const int blue=int((x+0.5)*255/64+0.5);
    gradient &= std::abs(int(p[0])-(255-blue))<=2 && p[1]>=253 &&
                std::abs(int(p[2])-blue)<=2 && p[3]>=253;
  }
  settings=obs_data_create();
  obs_data_set_string(settings,"ffgl_plugin",argv[4]);
  obs_data_set_double(settings,"p_RE01_0",0.75);
  auto *filter=obs_source_create("ffgl_effect","AddSubtract",settings,nullptr);
  obs_data_release(settings);
  if(filter)obs_source_filter_add(source,filter);
  auto b=capture(source,64,64);
  unsigned correct=0,changed=0;
  if(a.size()==b.size())for(size_t i=0;i<a.size();i++){
    int expected=std::min(255,int(a[i][0])+128);
    if(std::abs(int(b[i][0])-expected)<=2 && std::abs(int(a[i][1])-int(b[i][1]))<=2 &&
       std::abs(int(a[i][2])-int(b[i][2]))<=2 && std::abs(int(a[i][3])-int(b[i][3]))<=2)++correct;
    if(a[i]!=b[i])++changed;
  }
  if(a.size()==4096 && b.size()==4096)for(int x: {0,8,16,32,48,55,63}) {
    auto p=a[32*64+x], q=b[32*64+x];
    std::printf("sample %d: %d,%d,%d,%d -> %d,%d,%d,%d\n",x,p[0],p[1],p[2],p[3],q[0],q[1],q[2],q[3]);
  }
  std::printf("FFGL_LINUX catalog=%d gradient=%d pixels=%zu effect_correct=%u changed=%u\n",catalog,gradient,a.size(),correct,changed);
  const bool filterCreated=filter!=nullptr;
  bool live=false, independent=false, resized=false, bypass=false, restored=false;
  auto* other=gradientSource("Second gradient",argv[3],64,64);
  if(filter && other) {
    settings=obs_data_create();
    obs_data_set_double(settings,"p_RE01_0",0.25);
    obs_source_update(filter,settings);obs_data_release(settings);
    nextFrame();
    live=compare(a,capture(source,64,64),-128);
    independent=compare(a,capture(other,64,64),0);
    settings=obs_data_create();
    obs_data_set_int(settings,"ffgl_width",96);
    obs_data_set_int(settings,"ffgl_height",48);
    obs_source_update(source,settings);obs_data_release(settings);
    nextFrame();
    auto* wide=gradientSource("Wide reference",argv[3],96,48);
    if(wide) {
      auto expected=capture(wide,96,48);
      resized=obs_source_get_width(source)==96 && obs_source_get_height(source)==48 &&
              compare(expected,capture(source,96,48),-128);
      settings=obs_data_create();
      obs_data_set_string(settings,"ffgl_plugin","/nonexistent/ffgl-test.so");
      obs_source_update(filter,settings);obs_data_release(settings);
      nextFrame();
      bypass=compare(expected,capture(source,96,48),0);
      settings=obs_data_create();
      obs_data_set_string(settings,"ffgl_plugin",argv[4]);
      obs_source_update(filter,settings);obs_data_release(settings);
      nextFrame();
      restored=compare(expected,capture(source,96,48),-128);
      obs_source_release(wide);
    }
  }
  bool extendedOk=false;
  auto* extended=obs_source_create("ffgl_test_hdr","Extended-range source",nullptr,nullptr);
  if(extended) {
    const auto before=captureExtended(extended);
    settings=obs_data_create();
    obs_data_set_string(settings,"ffgl_plugin",argv[4]);
    obs_data_set_double(settings,"p_RE01_0",0.75);
    auto* fx=obs_source_create("ffgl_effect","Extended canvas effect",settings,nullptr);
    obs_data_release(settings);
    if(fx) {
      obs_source_filter_add(extended,fx);
      const auto after=captureExtended(extended);
      extendedOk=before.size()==64*64*8 && before==after &&
        before[0]==0 && before[1]==0x40;
      std::printf("FFGL_EXTENDED bypass=%d bytes=%zu\n",extendedOk,after.size());
      obs_source_filter_remove(extended,fx);obs_source_release(fx);
    }
    obs_source_release(extended);
  }
  bool sdrExtendedOk=false;
  auto* sdrOnHdr=gradientSource("SDR on extended canvas",argv[3],64,64);
  if(sdrOnHdr) {
    settings=obs_data_create();
    obs_data_set_string(settings,"ffgl_plugin",argv[4]);
    obs_data_set_double(settings,"p_RE01_0",0.75);
    auto* fx=obs_source_create("ffgl_effect","SDR on HDR effect",settings,nullptr);
    obs_data_release(settings);
    if(fx) {
      obs_source_filter_add(sdrOnHdr,fx);
      nextFrame();
      const auto sdr=capture(sdrOnHdr,64,64);
      // Check both libobs's negotiated HDR composition and the direct
      // high-precision SDR target. The latter used to bypass the effect.
      auto half=[](uint16_t x) {
        const int e=(x>>10)&31, m=x&1023;
        return (x&0x8000?-1.:1.)*std::ldexp(e?1.+m/1024.:m/1024.,e?e-15:-14);
      };
      sdrExtendedOk=sdr.size()==4096;
      for(auto space:{GS_CS_SRGB_16F,GS_CS_709_EXTENDED}) {
        const auto hdr=captureExtended(sdrOnHdr,space);
        bool match=sdr.size()==4096&&hdr.size()==4096*8;
        for(size_t i=0;i<sdr.size()&&match;i++)
          for(size_t c=0;c<4;c++) {
            double v=sdr[i][c]/255.;
            if(c<3)v=v<=0.04045?v/12.92:std::pow((v+0.055)/1.055,2.4);
            const auto j=i*8+c*2;
            match &= std::abs(v-half(uint16_t(hdr[j])|(uint16_t(hdr[j+1])<<8)))<0.004;
          }
        std::printf("FFGL_SDR_DEST space=%d linear=%d\n",int(space),match);
        sdrExtendedOk &= match;
      }
      obs_source_filter_remove(sdrOnHdr,fx);obs_source_release(fx);
    }
    obs_source_release(sdrOnHdr);
  }
  std::printf("FFGL_SDR_EXTENDED linear=%d\n",sdrExtendedOk);
  bool alphaOk=false;
  auto* alphaSource=gradientSource("Alpha gradient",argv[3],64,64);
  if(alphaSource) {
    settings=obs_data_create();
    obs_data_set_double(settings,"p_RS01_3",0.5);
    obs_data_set_double(settings,"p_RS01_7",0.5);
    obs_source_update(alphaSource,settings);obs_data_release(settings);
    nextFrame();
    const auto plain=capture(alphaSource,64,64);
    const auto plainComposite=capture(alphaSource,64,64,true);
    settings=obs_data_create();
    obs_data_set_string(settings,"ffgl_plugin",argv[4]);
    obs_data_set_double(settings,"p_RE01_0",0.5);
    auto* af=obs_source_create("ffgl_effect","Alpha filter",settings,nullptr);
    obs_data_release(settings);
    if(af) {
      obs_source_filter_add(alphaSource,af);
      const auto neutral=capture(alphaSource,64,64);
      const bool alphaPresent=plain.size()==4096 && std::all_of(plain.begin(),plain.end(),[](const Pixel& p){return std::abs(int(p[3])-128)<=2;});
      bool neutralOk=compare(plain,neutral,0);
      const bool compositeOk=compare(plainComposite,capture(alphaSource,64,64,true),0);
      settings=obs_data_create();
      obs_data_set_double(settings,"p_RE01_0",0.75);
      obs_source_update(af,settings);obs_data_release(settings);
      nextFrame();
      auto wet=capture(alphaSource,64,64);
      bool wetOk=compare(plain,wet,128);
      if(plain.size()==4096 && neutral.size()==4096 && wet.size()==4096) {
        auto p=plain[32], q=neutral[32], r=wet[32];
        std::printf("ALPHA_SAMPLE %u,%u,%u,%u -> %u,%u,%u,%u -> %u,%u,%u,%u\n",p[0],p[1],p[2],p[3],q[0],q[1],q[2],q[3],r[0],r[1],r[2],r[3]);
      }
            settings=obs_data_create();
      obs_data_set_double(settings,"p_RS01_3",0.0);
      obs_data_set_double(settings,"p_RS01_7",0.0);
      obs_source_update(alphaSource,settings);obs_data_release(settings);
      nextFrame();
      const auto zero=capture(alphaSource,64,64);
      const auto zeroComposite=capture(alphaSource,64,64,true);
      const bool zeroOk=zero.size()==4096 && zeroComposite.size()==4096 &&
        std::all_of(zero.begin(),zero.end(),[](const Pixel& p){return p==Pixel{0,0,0,0};}) &&
        std::all_of(zeroComposite.begin(),zeroComposite.end(),[](const Pixel& p){
          return std::abs(int(p[0])-51)<=1 && std::abs(int(p[1])-102)<=1 && std::abs(int(p[2])-153)<=1 && p[3]==255;
        });
      alphaOk=alphaPresent&&neutralOk&&wetOk&&compositeOk&&zeroOk;
      std::printf("FFGL_ALPHA_COMPOSITE neutral=%d zero=%d\n",compositeOk,zeroOk);
      std::printf("FFGL_ALPHA present=%d neutral=%d wet=%d\n",alphaPresent,neutralOk,wetOk);
      obs_source_filter_remove(alphaSource,af);obs_source_release(af);
    }
    obs_source_release(alphaSource);
  }
  bool generatorAlphaOk=false;
  auto* generatorParent=gradientSource("Generator filter parent",argv[3],64,64);
  auto* generatorReference=gradientSource("Generator alpha reference",argv[3],64,64);
  if(generatorParent&&generatorReference) {
    settings=obs_data_create();
    obs_data_set_string(settings,"ffgl_plugin",argv[3]);
    obs_data_set_double(settings,"p_RS01_3",0.5);
    obs_data_set_double(settings,"p_RS01_7",0.5);
    obs_source_update(generatorReference,settings);
    auto* generatorFilter=obs_source_create("ffgl_effect","Generator alpha filter",settings,nullptr);
    obs_data_release(settings);
    if(generatorFilter) {
      obs_source_filter_add(generatorParent,generatorFilter);
      nextFrame();
      generatorAlphaOk=compare(capture(generatorReference,64,64),capture(generatorParent,64,64),0)
        && compare(capture(generatorReference,64,64,true),capture(generatorParent,64,64,true),0);
      obs_source_filter_remove(generatorParent,generatorFilter);obs_source_release(generatorFilter);
    }
  }
  if(generatorParent)obs_source_release(generatorParent);
  if(generatorReference)obs_source_release(generatorReference);
  std::printf("FFGL_GENERATOR_ALPHA match=%d\n",generatorAlphaOk);
  bool coldOk=true;
  if(const char* slow=std::getenv("OBS_FFGL_SLOW_FIXTURE")) {
    auto* coldSource=gradientSource("Cold load source",argv[3],64,64);
    coldOk=false;
    if(coldSource) {
      const auto baseline=capture(coldSource,64,64);
      settings=obs_data_create();
      obs_data_set_string(settings,"ffgl_plugin",slow);
      obs_data_set_double(settings,"p_RE01_0",0.75);
      const auto start=std::chrono::steady_clock::now();
      auto* cold=obs_source_create("ffgl_effect","Cold effect",settings,nullptr);
      obs_data_release(settings);
      if(cold) {
        obs_source_filter_add(coldSource,cold);
        auto pending=capture(coldSource,64,64);
        auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-start).count();
        bool passThrough=compare(baseline,pending,0);
        // Change the selection during the pending load. A completed stale
        // request must never replace the currently selected library.
        settings=obs_data_create();
        obs_data_set_string(settings,"ffgl_plugin",argv[4]);
        obs_data_set_double(settings,"p_RE01_0",0.25);
        obs_source_update(cold,settings);obs_data_release(settings);
        nextFrame();
        bool switched=compare(baseline,capture(coldSource,64,64),-128);
        std::this_thread::sleep_for(std::chrono::milliseconds(850));
        bool staleIgnored=compare(baseline,capture(coldSource,64,64),-128);
        settings=obs_data_create();
        obs_data_set_string(settings,"ffgl_plugin",slow);
        obs_data_set_double(settings,"p_RE01_0",0.75);
        obs_source_update(cold,settings);obs_data_release(settings);
        bool ready=false;
        for(int i=0;i<30&&!ready;i++) {
          nextFrame();
          ready=compare(baseline,capture(coldSource,64,64),128);
        }
        coldOk=ms<400&&passThrough&&ready&&switched&&staleIgnored;
        std::printf("FFGL_LOAD_SWITCH immediate=%d stale_ignored=%d\n",switched,staleIgnored);
        std::printf("FFGL_COLD_LOAD first_ms=%lld pending_bypass=%d eventually_ready=%d\n",(long long)ms,passThrough,ready);
        obs_source_filter_remove(coldSource,cold);
        obs_source_release(cold);
      }
      obs_source_release(coldSource);
    }
  }
  bool external=true;
  if(argc==6 && other) {
    const auto baseline=capture(other,64,64);
    external=baseline.size()==4096;
    settings=obs_data_create();
    obs_data_set_string(settings,"ffgl_plugin",argv[5]);
    obs_data_set_double(settings,"p_MB01_0",1.0);
    obs_data_set_double(settings,"p_MB01_3",1.0);
    obs_data_set_double(settings,"p_MB01_23",0.0);
    auto* mb=obs_source_create("ffgl_effect","Macroblock",settings,nullptr);
    obs_data_release(settings);
    if(mb) {
      obs_source_filter_add(other,mb);
      const auto dry=capture(other,64,64);
      settings=obs_data_create();
      obs_data_set_double(settings,"p_MB01_23",1.0);
      obs_source_update(mb,settings);obs_data_release(settings);
      nextFrame();
      const auto wet=capture(other,64,64);
      unsigned altered=0;
      bool opaque=wet.size()==4096;
      if(wet.size()==baseline.size())for(size_t i=0;i<wet.size();i++) {
        if(wet[i]!=baseline[i])++altered;
        opaque &= wet[i][3]>=253;
      }
      // One full-frame chroma and luma cell gives spatially constant color.
      bool flat=!wet.empty() && std::all_of(wet.begin(),wet.end(),[&](const Pixel& p){
        for(int c=0;c<4;c++)if(std::abs(int(p[c])-int(wet[0][c]))>2)return false;
        return true;
      });
      const bool dryOk=compare(baseline,dry,0);
      const bool colored=!wet.empty()&&(wet[0][0]+wet[0][1]+wet[0][2]>100);
      external &= dryOk && flat && opaque && colored && altered>4000;
      std::printf("FFGL_MACROBLOCK dry=%d flat=%d opaque=%d colored=%d changed=%u\n",dryOk,flat,opaque,colored,altered);
      // Test through OBS's actual mix, not a fabricated FFT injected into the guest.
      settings=obs_data_create();
      obs_data_set_double(settings,"p_MB01_0",0.0);
      obs_data_set_double(settings,"p_MB01_3",0.0);
      obs_data_set_double(settings,"p_MB01_14",1.0);
      obs_data_set_double(settings,"p_MB01_15",1.0);
      obs_data_set_double(settings,"p_MB01_18",0.0);
      obs_data_set_int(settings,"ffgl_audio_mix",1);
      obs_source_update(mb,settings);obs_data_release(settings);
      auto* tone=obs_source_create("ffgl_test_tone","Test tone",nullptr,nullptr);
      auto* audioProps=obs_source_properties(mb);
      const bool audioControl=audioProps && obs_properties_get(audioProps,"ffgl_audio_mix");
      if(audioProps)obs_properties_destroy(audioProps);
      bool audioOk=false;
      if(tone) {
        obs_source_set_audio_mixers(tone,1);
        obs_set_output_source(0,tone);
        feedTone(tone,0.0f);nextFrame();
        const auto silent=capture(other,64,64);
        feedTone(tone,0.8f);
        const auto sounding=capture(other,64,64);
        unsigned difference=0;
        if(silent.size()==4096&&sounding.size()==4096)
          for(size_t i=0;i<silent.size();i++)if(silent[i]!=sounding[i])++difference;
        // Disable smoothing for the track isolation check; select a track
        // that the tone is explicitly not routed to.
        settings=obs_data_create();
        obs_data_set_int(settings,"ffgl_audio_mix",2);
        obs_data_set_double(settings,"p_MB01_19",0.0);
        obs_source_update(mb,settings);obs_data_release(settings);
        feedTone(tone,0.8f);
        const bool isolated=compare(baseline,capture(other,64,64),0);
        settings=obs_data_create();
        obs_data_set_int(settings,"ffgl_audio_mix",1);
        obs_source_update(mb,settings);obs_data_release(settings);
        feedTone(tone,0.8f);
        const bool reenabled=!compare(baseline,capture(other,64,64),0);
        settings=obs_data_create();
        obs_data_set_int(settings,"ffgl_audio_mix",0);
        obs_source_update(mb,settings);obs_data_release(settings);
        feedTone(tone,0.8f);
        const bool disabled=compare(baseline,capture(other,64,64),0);
        audioOk=audioControl&&compare(baseline,silent,0)&&difference>512&&isolated&&reenabled&&disabled;
        std::printf("FFGL_AUDIO_ROUTING control=%d isolated=%d reenabled=%d disabled=%d\n",audioControl,isolated,reenabled,disabled);
        std::printf("FFGL_AUDIO silence=%d tone_changed=%u\n",compare(baseline,silent,0),difference);
        obs_set_output_source(0,nullptr);obs_source_release(tone);
      }
      external &= audioOk;
      obs_source_filter_remove(other,mb);obs_source_release(mb);
    } else external=false;
  } else if(argc==6)external=false;
  if(other)obs_source_release(other);
  std::printf("FFGL_LIFECYCLE live=%d independent=%d resize=%d bypass=%d restored=%d\n",
              live,independent,resized,bypass,restored);
  if(filter){obs_source_filter_remove(source,filter);obs_source_release(filter);}
  obs_source_release(source);obs_shutdown();
  return filterCreated&&catalog&&metadata&&gradient&&correct==4096&&changed>0&&live&&independent&&resized&&bypass&&restored&&alphaOk&&generatorAlphaOk&&extendedOk&&sdrExtendedOk&&glState&&coldOk&&external?0:1;
}
