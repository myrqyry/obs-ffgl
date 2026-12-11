#include "ffgl_effect.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <vector>

#include <graphics/graphics.h>
#include <graphics/vec4.h>

#include <ffgl/FFGL.h>

#include <gl/gl_headers.h>

#include "ffgl_catalog.h"
#include "gl_state_guard.h"

namespace obsffgl {
namespace {

constexpr const char* kPluginKey = "ffgl_plugin";
constexpr const char* kWidthKey = "ffgl_width";
constexpr const char* kHeightKey = "ffgl_height";

/// Types that are a number the operator drags. Everything FFGL calls a colour
/// component or a position is one of these too — FFGL has no vector type, it
/// has four adjacent floats.
bool isSliderType(uint32_t type) {
  return type == FF_TYPE_STANDARD || type == FF_TYPE_RED || type == FF_TYPE_GREEN ||
         type == FF_TYPE_BLUE || type == FF_TYPE_ALPHA || type == FF_TYPE_HUE ||
         type == FF_TYPE_SATURATION || type == FF_TYPE_BRIGHTNESS || type == FF_TYPE_XPOS ||
         type == FF_TYPE_YPOS || type == FF_TYPE_INTEGER || type == FF_TYPE_OPTION;
}

bool isTextType(uint32_t type) { return type == FF_TYPE_TEXT || type == FF_TYPE_FILE; }

bool isToggleType(uint32_t type) { return type == FF_TYPE_BOOLEAN || type == FF_TYPE_EVENT; }

/// FFGL's texture handle, out of an OBS texture.
///
/// **`gs_texture_get_obj` returns a pointer to the GLuint, not the GLuint.**
/// On the D3D11 backend the same call returns the `ID3D11Texture2D*` itself,
/// so the signature reads as "the object" and the GL backend is the odd one
/// out — `gl-texture2d.c` ends with `return &tex2d->base.texture;`. libobs's
/// own EGL code dereferences it, which is the only documentation there is.
///
/// Getting this wrong does not crash. It hands FFGL a pointer value as a
/// texture name, GL finds no such texture, samples zero, and the plugin
/// renders a plausible black frame — indistinguishable from a plugin that
/// simply does not work.
GLuint glTextureName(gs_texture_t* texture) {
  if (texture == nullptr) return 0;
  void* object = gs_texture_get_obj(texture);
  if (object == nullptr) return 0;
  return *static_cast<GLuint*>(object);
}

}  // namespace

FfglEffect::FfglEffect(obs_source_t* self, Mode mode) : self_(self), mode_(mode) {}

void FfglEffect::resolveSourceSize(uint32_t& width, uint32_t& height) const {
  if (requestedWidth_ != 0 && requestedHeight_ != 0) {
    width = requestedWidth_;
    height = requestedHeight_;
    return;
  }
  // "Follow the canvas" is the default, because a generator almost always
  // wants to be the whole picture and an operator who changes the canvas
  // should not have to remember to change this too.
  obs_video_info video = {};
  if (obs_get_video_info(&video) && video.base_width != 0 && video.base_height != 0) {
    width = video.base_width;
    height = video.base_height;
    return;
  }
  width = 1920;
  height = 1080;
}

FfglEffect::~FfglEffect() {
  // Destruction arrives on whatever thread released the last reference, and
  // every one of these is a GL object. obs_enter_graphics makes the context
  // current; it is re-entrant, so doing it here is safe even when the caller
  // already holds it.
  obs_enter_graphics();
  destroyInstance();
  if (inputRender_ != nullptr) gs_texrender_destroy(inputRender_);
  if (outputTexture_ != nullptr) gs_texture_destroy(outputTexture_);
  if (linearOutput_) gs_effect_destroy(linearOutput_);
  obs_leave_graphics();
}

void FfglEffect::defaults(obs_data_t* settings, Mode mode) {
  obs_data_set_default_string(settings, kPluginKey, "");
  obs_data_set_default_int(settings, "ffgl_audio_mix", 0);
  if (mode == Mode::source) {
    obs_data_set_default_int(settings, kWidthKey, 0);
    obs_data_set_default_int(settings, kHeightKey, 0);
  }
}

std::string FfglEffect::paramKey(const oxbow::FfglParam& param, const std::string& id) {
  char key[64];
  std::snprintf(key, sizeof(key), "p_%s_%u", id.c_str(), param.index);
  return key;
}

void FfglEffect::update(obs_data_t* settings) {
  const std::string path = obs_data_get_string(settings, kPluginKey);
  if (path != requestedPath_) {
    requestedPath_ = path;
    requestedLibrary_ = requestLibrary(path);
  }

  if (mode_ == Mode::source) {
    requestedWidth_ = static_cast<uint32_t>(obs_data_get_int(settings, kWidthKey));
    requestedHeight_ = static_cast<uint32_t>(obs_data_get_int(settings, kHeightKey));
  }

  const int mix = static_cast<int>(obs_data_get_int(settings, "ffgl_audio_mix"));
  if (mix != audioMix_) {
    audioMix_ = mix;
    audio_ = mix >= 1 && mix <= MAX_AUDIO_MIXES ? acquireAudioSpectrum(mix - 1) : nullptr;
    spectrum_ = {};
  }
  if (library_ && loadedPath_ == requestedPath_) readParams(settings);
}

void FfglEffect::readParams(obs_data_t* settings) {
  const std::vector<oxbow::FfglParam>& params = library_->info().params;
  for (size_t i = 0; i < params.size() && i < paramValues_.size(); ++i) {
    const oxbow::FfglParam& param = params[i];
    const std::string key = paramKey(param, library_->info().uniqueId);

    // A key the operator has never touched is *absent*, and obs_data_get_*
    // answers 0 for absent — which would push 0 into every parameter of a
    // freshly added filter and wipe the plugin's own defaults. Ask first.
    if (!obs_data_has_user_value(settings, key.c_str())) {
      paramValues_[i] = param.defaultValue;
      textValues_[i] = param.defaultText;
      continue;
    }

    if (isTextType(param.type)) {
      textValues_[i] = obs_data_get_string(settings, key.c_str());
    } else if (isToggleType(param.type)) {
      paramValues_[i] = obs_data_get_bool(settings, key.c_str()) ? 1.0f : 0.0f;
    } else {
      paramValues_[i] = static_cast<float>(obs_data_get_double(settings, key.c_str()));
    }
  }
  paramsDirty_ = true;
}

obs_properties_t* FfglEffect::properties() {
  obs_properties_t* props = obs_properties_create();

  obs_property_t* list =
      obs_properties_add_list(props, kPluginKey, obs_module_text("Plugin"),
                              OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
  obs_property_list_add_string(list, obs_module_text("Plugin.None"), "");

  for (const CatalogEntry& entry : catalog()) {
    // In source mode offer only FF_SOURCE plugins. An effect listed there
    // would load and then render nothing, because there is no input for it to
    // work on — a failure with no visible cause.
    if (mode_ == Mode::source && !entry.isSource) continue;

    // The four-character id disambiguates the several plugins in this fleet
    // that ship two bundles differing only by a word ("Downpour" and
    // "Downpour Over").
    const std::string label = entry.name + "  [" + entry.uniqueId + "]";
    obs_property_list_add_string(list, label.c_str(), entry.path.c_str());
  }

  if (mode_ == Mode::source) {
    // 0 means "follow the canvas", which is why these are plain numbers
    // rather than a list of presets: a generator's size is a real choice and
    // the useful values are not a fixed set.
    obs_properties_add_int(props, kWidthKey, obs_module_text("Width"), 0, 16384, 2);
    obs_properties_add_int(props, kHeightKey, obs_module_text("Height"), 0, 16384, 2);
  }

  // Changing the plugin has to rebuild the rest of the dialog, because the
  // rest of the dialog *is* the plugin's parameters.
  obs_property_set_modified_callback(
      list, [](obs_properties_t*, obs_property_t*, obs_data_t*) { return true; });

  // Where we looked. A plugin that is installed but absent from the list is
  // the most likely first complaint, and this answers it without a round trip.
  std::string help = "Searched:\n";
  for (const std::string& path : searchPaths()) help += "  " + path + "\n";
  help += "\nSet OBS_FFGL_PATH to add directories.";
  obs_property_set_long_description(list, help.c_str());

  // UI reads the selected immutable metadata, not the render-owned instance.
  obs_data_t* settings = obs_source_get_settings(self_);
  auto selection = requestLibrary(obs_data_get_string(settings, kPluginKey));
  obs_data_release(settings);
  auto* selected = selection ? selection->ready.load(std::memory_order_acquire) : nullptr;
  if (!selected) return props;
  const auto& params = selected->info().params;
  if (std::any_of(params.begin(), params.end(), [](const auto& p) {
        return p.type == FF_TYPE_BUFFER && p.bufferUsage == FF_USAGE_FFT && p.bufferSize;
      })) {
    auto* audio = obs_properties_add_list(props, "ffgl_audio_mix", obs_module_text("AudioMix"),
                                           OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(audio, obs_module_text("AudioMix.Disabled"), 0);
    for (int i = 1; i <= MAX_AUDIO_MIXES; ++i) {
      std::string label = std::string(obs_module_text("AudioMix.Track")) + " " + std::to_string(i);
      obs_property_list_add_int(audio, label.c_str(), i);
    }
  }

  // Parameters go into the plugin's own groups, in the order the groups first
  // appear, so the dialog reads the way the plugin's author laid it out and
  // the way Resolume shows it. Anything ungrouped stays at the top level.
  std::vector<std::string> groupOrder;
  std::map<std::string, obs_properties_t*> groups;

  const oxbow::FfglInfo& info = selected->info();
  for (const oxbow::FfglParam& param : info.params) {
    obs_properties_t* target = props;
    if (!param.group.empty()) {
      auto existing = groups.find(param.group);
      if (existing == groups.end()) {
        groupOrder.push_back(param.group);
        existing = groups.emplace(param.group, obs_properties_create()).first;
      }
      target = existing->second;
    }
    addParamProperty(target, param, info.uniqueId);
  }

  for (const std::string& name : groupOrder) {
    obs_properties_add_group(props, name.c_str(), name.c_str(), OBS_GROUP_NORMAL,
                             groups[name]);
  }

  return props;
}

void FfglEffect::addParamProperty(obs_properties_t* props, const oxbow::FfglParam& param, const std::string& id) {
  const std::string key = paramKey(param, id);
  const char* label = param.name.c_str();

  if (isToggleType(param.type)) {
    obs_properties_add_bool(props, key.c_str(), label);
    return;
  }
  if (param.type == FF_TYPE_TEXT) {
    obs_properties_add_text(props, key.c_str(), label, OBS_TEXT_DEFAULT);
    return;
  }
  if (param.type == FF_TYPE_FILE) {
    obs_properties_add_path(props, key.c_str(), label, OBS_PATH_FILE, nullptr, nullptr);
    return;
  }

  // A real dropdown, with the plugin's own entries and the value each stands
  // for. FF_GET_RANGE is not answered for option parameters, so the 0..1 it
  // falls back to is meaningless here — Porthole's Quality reports 0..1 while
  // its elements run 0..4, and as a slider it was simply wrong.
  if (param.type == FF_TYPE_OPTION && !param.elements.empty()) {
    obs_property_t* list = obs_properties_add_list(
        props, key.c_str(), label, OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_FLOAT);
    for (size_t i = 0; i < param.elements.size(); ++i) {
      const double value = i < param.elementValues.size()
                               ? param.elementValues[i]
                               : static_cast<double>(i);
      obs_property_list_add_float(list, param.elements[i].c_str(), value);
    }
    return;
  }

  if (isSliderType(param.type)) {
    // The range is the plugin's own, from FF_GET_RANGE, and defaults to
    // 0..1 when the plugin does not answer — which is FFGL's normalised
    // convention and what Resolume shows.
    const float min = param.rangeMin;
    const float max = param.rangeMax > param.rangeMin ? param.rangeMax : param.rangeMin + 1.0f;
    const double step = (max - min) / 1000.0;
    obs_properties_add_float_slider(props, key.c_str(), label, min, max, step);
  }
}

void FfglEffect::destroyInstance() {
  // Guest DeInitGL can change bindings just like ProcessOpenGL.
  {
    GlStateGuard guard;
    instance_.reset();
  }
  library_ = nullptr;
  loadedPath_.clear();
  instanceWidth_ = 0;
  instanceHeight_ = 0;
}

bool FfglEffect::ensureInstance(uint32_t width, uint32_t height) {
  if (requestedPath_.empty()) {
    if (instance_ || library_) destroyInstance();
    return false;
  }

  if (loadedPath_ != requestedPath_) {
    if (instance_ || library_) destroyInstance();
    auto* ready = requestedLibrary_ ? requestedLibrary_->ready.load(std::memory_order_acquire) : nullptr;
    if (!ready) return false;
    reportedFailure_ = false;
    library_ = ready;

    loadedPath_ = requestedPath_;

    const std::vector<oxbow::FfglParam>& params = library_->info().params;
    paramValues_.assign(params.size(), 0.0f);
    textValues_.assign(params.size(), std::string());
    for (size_t i = 0; i < params.size(); ++i) {
      paramValues_[i] = params[i].defaultValue;
      textValues_[i] = params[i].defaultText;
    }
    // Seed "already pushed" with the plugin's own defaults, so the first frame
    // pushes *nothing* and only genuine changes — a saved scene, an operator
    // dragging a slider — ever reach the plugin.
    //
    // Pushing the harvested defaults back at the plugin is not the no-op it
    // looks like. The plugin's constructor has already set its own defaults;
    // what we harvested is our reading of them, and where the two disagree the
    // push silently replaces working values with wrong ones. Measured: doing
    // this to Porthole made it render at quarter scale in the corner of the
    // frame, while the identical bundle driven by oxbow — which pushes only
    // what `--set` names — fills the frame. Same rule the OFX bridge arrived
    // at independently: push only dirty values, and stay silent on the first
    // frame except for values that are genuinely off their defaults.
    paramPushed_ = paramValues_;
    textPushed_ = textValues_;
    paramsDirty_ = true;

    // Now that the parameter table exists, read the saved values into it.
    if (obs_data_t* settings = obs_source_get_settings(self_)) {
      readParams(settings);
      obs_data_release(settings);
    }
  }

  // FFGL plugins size their internal buffers from the viewport they were
  // instantiated with, so a resolution change is a teardown, not a resize.
  if (instance_ != nullptr && (instanceWidth_ != width || instanceHeight_ != height)) {
    GlStateGuard guard;
    instance_.reset();
  }

  if (instance_ == nullptr) {
    std::string error;
    {
      // InitGL may clear the active shader or VAO, including when a second
      // instance starts while libobs still caches those bindings.
      GlStateGuard guard;
      resetForPlugin();
      instance_ = library_->createInstance(width, height, error);
    }
    if (instance_ == nullptr) {
      if (!reportedFailure_) {
        blog(LOG_WARNING, "[obs-ffgl] %s: %s", loadedPath_.c_str(), error.c_str());
        reportedFailure_ = true;
      }
      return false;
    }
    instanceWidth_ = width;
    instanceHeight_ = height;
    paramsDirty_ = true;

    // A new instance has run its own constructor, so it is back at the
    // plugin's defaults — not at whatever the previous instance was showing.
    // Re-seed from those defaults so that everything the operator has actually
    // changed is pushed again, and nothing else is.
    const std::vector<oxbow::FfglParam>& params = library_->info().params;
    for (size_t i = 0; i < params.size() && i < paramPushed_.size(); ++i) {
      paramPushed_[i] = params[i].defaultValue;
      textPushed_[i] = params[i].defaultText;
    }
  }

  if (outputTexture_ != nullptr &&
      (gs_texture_get_width(outputTexture_) != width ||
       gs_texture_get_height(outputTexture_) != height)) {
    gs_texture_destroy(outputTexture_);
    outputTexture_ = nullptr;
  }
  if (outputTexture_ == nullptr) {
    outputTexture_ = gs_texture_create(width, height, GS_RGBA, 1, nullptr, GS_RENDER_TARGET);
    if (outputTexture_ == nullptr) return false;
  }

  if (inputRender_ == nullptr) {
    // FFGL samples the raw native texture, without libobs's linear
    // texture view. UNORM prevents an unintended sRGB decode in the guest.
    inputRender_ = gs_texrender_create(GS_RGBA_UNORM, GS_ZS_NONE);
    if (inputRender_ == nullptr) return false;
  }

  return true;
}

void FfglEffect::pushDirtyParams() {
  if (!paramsDirty_ || library_ == nullptr || instance_ == nullptr) return;

  const std::vector<oxbow::FfglParam>& params = library_->info().params;
  for (size_t i = 0; i < params.size(); ++i) {
    if (isTextType(params[i].type)) {
      if (textValues_[i] != textPushed_[i]) {
        instance_->setParamText(params[i].index, textValues_[i]);
        textPushed_[i] = textValues_[i];
      }
      continue;
    }
    // NaN never compares equal, which is what makes the "never pushed"
    // sentinel work without a second parallel array of flags.
    if (!(paramValues_[i] == paramPushed_[i])) {
      instance_->setParamFloat(params[i].index, paramValues_[i]);
      paramPushed_[i] = paramValues_[i];
    }
  }
  paramsDirty_ = false;
}

void FfglEffect::tick(float seconds) { time_ += seconds; }

// OBS asks a source how big it is *before* it has ever rendered, so these
// cannot report the live instance's size — that is still zero at the point it
// matters, and a source reporting 0x0 is never drawn and so never gets an
// instance. Resolve from the settings instead.
gs_color_space FfglEffect::colorSpace(size_t count, const gs_color_space* preferred) const {
  if (mode_ == Mode::filter) {
    if (auto* target = obs_filter_get_target(self_))
      return obs_source_get_color_space(target, count, preferred);
  }
  return GS_CS_SRGB;
}

uint32_t FfglEffect::width() const {
  if (mode_ != Mode::source) return instanceWidth_;
  uint32_t width = 0, height = 0;
  resolveSourceSize(width, height);
  return width;
}

uint32_t FfglEffect::height() const {
  if (mode_ != Mode::source) return instanceHeight_;
  uint32_t width = 0, height = 0;
  resolveSourceSize(width, height);
  return height;
}

void FfglEffect::render() {
  uint32_t width = 0;
  uint32_t height = 0;
  GLuint inputName = 0;
  const auto destinationSpace = gs_get_color_space();

  if (mode_ == Mode::source) {
    resolveSourceSize(width, height);
    // A source has nothing to fall back to: if it cannot render it draws
    // nothing at all, rather than skipping a filter that does not exist.
    if (width == 0 || height == 0 || !ensureInstance(width, height)) return;
  } else {
    obs_source_t* target = obs_filter_get_target(self_);
    if (target == nullptr) {
      obs_source_skip_video_filter(self_);
      return;
    }

    // The guest path has an 8-bit SDR capture and output. Do not silently
    // quantize extended-range or high-precision input into that path.
    const enum gs_color_space preferred[] = {GS_CS_SRGB, GS_CS_SRGB_16F,
                                             GS_CS_709_EXTENDED, GS_CS_709_SCRGB};
    if (obs_source_get_color_space(target, 4, preferred) != GS_CS_SRGB) {
      obs_source_skip_video_filter(self_);
      return;
    }
    width = obs_source_get_base_width(target);
    height = obs_source_get_base_height(target);
    if (width == 0 || height == 0 || !ensureInstance(width, height)) {
      obs_source_skip_video_filter(self_);
      return;
    }
  }

  // Convert SDR guest output to the linear destination only when required.
  // The raw FFGL texture is nonlinear, and premultiplied effect RGB must
  // be divided before (not after) applying the sRGB transfer function.
  if (destinationSpace != GS_CS_SRGB && !linearOutput_) {
    static const char* shader = R"(
uniform float4x4 ViewProj;
uniform texture2d image;
uniform float multiplier;
uniform bool divide_alpha;
sampler_state sam { Filter=Linear; AddressU=Clamp; AddressV=Clamp; };
struct Vertex { float4 pos:POSITION; float2 uv:TEXCOORD0; };
Vertex VS(Vertex v) { v.pos=mul(float4(v.pos.xyz,1.0),ViewProj); return v; }
float linear(float x) { return x<=0.04045 ? x/12.92 : pow((x+0.055)/1.055,2.4); }
float4 PS(Vertex v):TARGET {
  float4 c=image.Sample(sam,v.uv);
  if(divide_alpha) c.rgb=c.a>0.0 ? c.rgb/c.a : float3(0.0,0.0,0.0);
  c.rgb=float3(linear(c.r),linear(c.g),linear(c.b))*multiplier;
  return c;
}
technique Draw { pass { vertex_shader=VS(v); pixel_shader=PS(v); } }
)";
    char* error=nullptr;
    linearOutput_=gs_effect_create(shader,"ffgl-linear-output",&error);
    if(!linearOutput_)blog(LOG_WARNING,"[obs-ffgl] SDR output conversion failed: %s",error?error:"unknown");
    bfree(error);
    if(!linearOutput_) {
      if(mode_==Mode::filter)obs_source_skip_video_filter(self_);
      return;
    }
  }

  // ---- 1. the input, as a texture ----------------------------------------
  //
  // A filter is handed its target to draw, not a texture, so the only way to
  // get one is to render the target into our own. Blending is forced off for
  // that pass: the texture starts cleared to transparent black and we want the
  // target's own alpha in it, not the target composited over nothing.
  // **Not** `obs_source_video_render(target)`. That re-enters the filter
  // chain this filter is part of, OBS's re-entrancy guard declines to draw,
  // and the texrender comes back entirely black — whereupon a pass-through
  // plugin like Porthole faithfully outputs black and looks broken. The
  // symptom is three errors per frame, in OBS's log rather than ours:
  //
  //     effect_setval_inline: invalid param
  //     No vertex shader specified
  //     device_draw (GL) failed
  //
  // The supported way to get "everything below me" as a texture is to open
  // the filter properly and let OBS's own machinery render it *into* our
  // texrender: process_filter_begin, then process_filter_end inside the
  // texrender's scope.
  // A source plugin has no input; skip the capture entirely and leave the
  // texture handle at 0, which is what tells FFGL there are no input textures.
  if (mode_ == Mode::filter) {
    if (!obs_source_process_filter_begin(self_, GS_RGBA, OBS_NO_DIRECT_RENDERING)) {
      obs_source_skip_video_filter(self_);
      return;
    }

    gs_texrender_reset(inputRender_);
    if (!gs_texrender_begin(inputRender_, width, height)) {
      obs_source_skip_video_filter(self_);
      return;
    }

    struct vec4 clear;
    vec4_zero(&clear);
    gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);
    gs_ortho(0.0f, static_cast<float>(width), 0.0f, static_cast<float>(height), -100.0f, 100.0f);
    gs_blend_state_push();
    gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);
    obs_source_process_filter_end(self_, obs_get_base_effect(OBS_EFFECT_DEFAULT), width, height);
    gs_blend_state_pop();
    gs_texrender_end(inputRender_);

    inputName = glTextureName(gs_texrender_get_texture(inputRender_));
  }

  // ---- 2. point OBS at our output, then ask GL what that means ------------
  //
  // Rather than manage an FBO ourselves, let libobs make and bind one — then
  // read the binding back. That keeps libobs's `cur_fbo` shadow and reality
  // in agreement, which a private FBO would not, and it is safe because
  // `device_set_render_target` binds eagerly (gl-subsystem.c: `set_target` ->
  // `set_current_fbo` -> `gl_bind_framebuffer`), not at the next draw.
  gs_texture_t* previousTarget = gs_get_render_target();
  gs_zstencil_t* previousZs = gs_get_zstencil_target();
  gs_set_render_target_with_color_space(outputTexture_, nullptr, GS_CS_SRGB);

  GLint hostFbo = 0;
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &hostFbo);

  // libobs binds only GL_DRAW_FRAMEBUFFER (gl-subsystem.c: `gl_bind_framebuffer
  // (GL_DRAW_FRAMEBUFFER, …)`), leaving GL_READ_FRAMEBUFFER pointing at
  // whatever OBS last read from. oxbow's working host binds GL_FRAMEBUFFER,
  // which is both. Match it: an FFGL plugin is entitled to assume the two
  // agree, and the SDK's own scoped-binding helpers save and restore with
  // GL_FRAMEBUFFER.
  // Bind both targets inside the guard so the prior read FBO is restored.

  // ---- 3. run the plugin --------------------------------------------------
  bool rendered = false;
  {
    GlStateGuard guard;
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(hostFbo));
    resetForPlugin();

    pushDirtyParams();
    // A contested snapshot leaves the last consistent frame intact by design.
    (void)readAudioSpectrum(audio_, spectrum_);
    for (const auto& param : library_->info().params) {
      if (param.type != FF_TYPE_BUFFER || param.bufferUsage != FF_USAGE_FFT) continue;
      for (uint32_t i = 0; i < param.bufferSize; ++i)
        instance_->setParamElement(param.index, i, spectrumElement(spectrum_, i, param.bufferSize));
    }
    if (library_->info().supportsSetTime) instance_->setTime(time_);

    glViewport(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height));

    // OBS_FFGL_DEBUG=2: paint the target magenta first. If the readback below
    // still shows magenta, our own writes reach this framebuffer and the
    // plugin drew nothing; if it shows black, the framebuffer we think we are
    // handing over is not the one being read. The two look identical from the
    // outside and have completely different causes.
    const char* debug = std::getenv("OBS_FFGL_DEBUG");
    const char debugMode = debug != nullptr ? debug[0] : '0';

    if (debugMode == '2' || debugMode == '3') {
      glClearColor(1.0f, 0.0f, 1.0f, 1.0f);
      glClear(GL_COLOR_BUFFER_BIT);
    }

    // oxbow clears before every effect in its chain. Match it: FFGL plugins
    // that composite over their target (the fleet's "… Over" variants) read
    // what is already there, so an uncleared buffer is stale frame data.
    if (debugMode != '2' && debugMode != '3') {
      glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
      glClear(GL_COLOR_BUFFER_BIT);
    }

    if (debugMode == '3') {
      // Mode 3 skips the plugin altogether, so what reaches the screen is the
      // magenta above and nothing else. Magenta on screen means every part of
      // this path works except FFGL: the render target, the framebuffer we
      // hand over, the readback, and the draw back into OBS. Black on screen
      // means the fault is ours and no amount of staring at plugins will find
      // it.
      rendered = true;
    } else {
      // A source plugin is told it has no input textures at all. Handing one
      // to a plugin that declares FF_SOURCE makes the host disagree with the
      // plugin about how many inputs are in play, which oxbow avoids the same
      // way.
      const bool isSource = library_->info().type == FF_SOURCE;
      rendered = instance_->process(isSource ? 0 : inputName, width, height,
                                    static_cast<uint32_t>(hostFbo));
    }
  }

  // OBS_FFGL_DEBUG=4 writes the input texture and the plugin's output to
  // /tmp as PPMs, once. A picture settles in one look what pixel statistics
  // argue about for an hour — in particular whether the input the plugin was
  // handed contained anything at all.
  if (const char* debug = std::getenv("OBS_FFGL_DEBUG")) {
    static bool dumped = false;
    if (debug[0] == '4' && !dumped) {
      dumped = true;
      std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4);

      auto writePpm = [&](const char* path) {
        FILE* file = std::fopen(path, "wb");
        if (file == nullptr) return;
        std::fprintf(file, "P6\n%u %u\n255\n", width, height);
        for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i) {
          std::fwrite(&pixels[i * 4], 1, 3, file);
        }
        std::fclose(file);
      };

      // The plugin's output, straight out of the framebuffer it drew into.
      glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(hostFbo));
      glReadPixels(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height), GL_RGBA,
                   GL_UNSIGNED_BYTE, pixels.data());
      writePpm("/tmp/obs-ffgl-output.ppm");

      // The input, read back through a scratch FBO — the only way to see a
      // texture's contents without a shader.
      GLuint scratch = 0;
      glGenFramebuffers(1, &scratch);
      glBindFramebuffer(GL_READ_FRAMEBUFFER, scratch);
      glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, inputName,
                             0);
      const GLenum inputStatus = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER);
      std::fill(pixels.begin(), pixels.end(), 0);
      glReadPixels(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height), GL_RGBA,
                   GL_UNSIGNED_BYTE, pixels.data());
      writePpm("/tmp/obs-ffgl-input.ppm");
      glDeleteFramebuffers(1, &scratch);

      blog(LOG_INFO, "[obs-ffgl] debug: dumped PPMs; inputFboStatus=0x%x err=0x%x", inputStatus,
           glGetError());
    }
  }

  // OBS_FFGL_DEBUG=1 reads the centre pixel straight out of the framebuffer
  // the plugin just drew into, before anything else can touch it. It is the
  // only way to tell "the plugin rendered black" apart from "the plugin
  // rendered fine and we drew the wrong thing afterwards" — the two are
  // identical from outside.
  if (std::getenv("OBS_FFGL_DEBUG") != nullptr) {
    glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(hostFbo));
    uint8_t pixel[4] = {};
    glReadPixels(static_cast<GLint>(width / 2), static_cast<GLint>(height / 2), 1, 1, GL_RGBA,
                 GL_UNSIGNED_BYTE, pixel);
    const GLenum status = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER);
    GLint viewport[4] = {};
    glGetIntegerv(GL_VIEWPORT, viewport);
    blog(LOG_INFO,
         "[obs-ffgl] debug: fbo=%d status=0x%x input=%u centre=%u,%u,%u,%u rendered=%d "
         "frame=%ux%u instance=%ux%u outTex=%ux%u viewportNow=%d,%d,%d,%d",
         hostFbo, status, inputName, pixel[0], pixel[1], pixel[2], pixel[3], rendered ? 1 : 0,
         width, height, instanceWidth_, instanceHeight_,
         outputTexture_ != nullptr ? gs_texture_get_width(outputTexture_) : 0,
         outputTexture_ != nullptr ? gs_texture_get_height(outputTexture_) : 0, viewport[0],
         viewport[1], viewport[2], viewport[3]);
  }

  gs_set_render_target_with_color_space(previousTarget, previousZs, destinationSpace);

  if (!rendered) {
    if (!reportedFailure_) {
      blog(LOG_WARNING, "[obs-ffgl] %s: ProcessOpenGL failed", loadedPath_.c_str());
      reportedFailure_ = true;
    }
    if (mode_ == Mode::filter) obs_source_skip_video_filter(self_);
    return;
  }

  // ---- 4. hand the result back to OBS -------------------------------------
  // obs_source_draw sets the effect's "image" parameter itself, which is the
  // documented way for a source to put a texture on screen. Setting it by hand
  // and calling gs_draw_sprite works too, but duplicates logic that libobs
  // changes between versions for no gain here.
  gs_effect_t* draw = obs_get_base_effect(OBS_EFFECT_DEFAULT);
  // FFGL effects return premultiplied pixels. OBS's normal source/filter
  // composition expects straight alpha here; otherwise it multiplies twice.
  const bool divide = mode_ == Mode::filter && library_->info().type != FF_SOURCE;
  if(destinationSpace != GS_CS_SRGB) {
    const bool previous = gs_framebuffer_srgb_enabled();
    gs_enable_framebuffer_srgb(false);
    gs_effect_set_texture(gs_effect_get_param_by_name(linearOutput_,"image"),outputTexture_);
    gs_effect_set_bool(gs_effect_get_param_by_name(linearOutput_,"divide_alpha"),divide);
    gs_effect_set_float(gs_effect_get_param_by_name(linearOutput_,"multiplier"),
      destinationSpace==GS_CS_709_SCRGB ? obs_get_video_sdr_white_level()/80.0f : 1.0f);
    while(gs_effect_loop(linearOutput_,"Draw"))gs_draw_sprite(outputTexture_,0,width,height);
    gs_enable_framebuffer_srgb(previous);
    return;
  }
  const char* technique = divide ? "DrawAlphaDivide" : "Draw";
  while (gs_effect_loop(draw, technique)) {
    obs_source_draw(outputTexture_, 0, 0, width, height, false);
  }
}

}  // namespace obsffgl
