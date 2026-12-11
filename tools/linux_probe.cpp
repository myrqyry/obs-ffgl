// Isolated libobs qualification using unmodified Resolume SDK examples.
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
using Pixel=std::array<unsigned char,4>;
static std::vector<Pixel> capture(obs_source_t *s, unsigned w, unsigned h) {
  std::vector<Pixel> result;
  obs_enter_graphics();
  auto *target=gs_texrender_create(GS_RGBA,GS_ZS_NONE);
  auto *stage=gs_stagesurface_create(w,h,GS_RGBA);
  if(target && stage && gs_texrender_begin(target,w,h)) {
    vec4 clear{}; gs_clear(GS_CLEAR_COLOR,&clear,0,0);
    gs_projection_push(); gs_matrix_push(); gs_matrix_identity();
    gs_ortho(0,float(w),0,float(h),-100,100);
    gs_blend_state_push(); gs_blend_function(GS_BLEND_ONE,GS_BLEND_ZERO);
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
int main(int argc,char **argv) {
  if(argc!=5 || !obs_startup("en-US",nullptr,nullptr))return 2;
  obs_video_info v{}; v.graphics_module="libobs-opengl"; v.fps_num=30;v.fps_den=1;
  v.base_width=v.output_width=64;v.base_height=v.output_height=64;
  v.output_format=VIDEO_FORMAT_RGBA; v.scale_type=OBS_SCALE_DISABLE;
  if(obs_reset_video(&v)!=OBS_VIDEO_SUCCESS){obs_shutdown();return 3;}
  obs_module_t *module=nullptr;
  int rc=obs_open_module(&module,argv[1],argv[2]);
  if(rc!=MODULE_SUCCESS || !obs_init_module(module)){std::printf("module failure %d\n",rc);obs_shutdown();return 4;}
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
  if(props)obs_properties_destroy(props);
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
  if(filter){obs_source_filter_remove(source,filter);obs_source_release(filter);}
  obs_source_release(source);obs_shutdown();
  return filterCreated&&catalog&&gradient&&correct==4096&&changed>0?0:1;
}
