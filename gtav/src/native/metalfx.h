// gtav - MetalFX on the native renderer's Metal backend (--gtav_native_api=metal; metalfx.mm).
//
// Metal 4 effects use a GPU event bridge to Plume's command buffer. Older
// devices run MetalFX directly in the original command buffer.
#pragma once

#include <cstdint>
#include <cstdlib>

#include <plume_render_interface.h>

namespace gtav::native::metalfx {

inline bool FsrDebugView() {
  static const bool enabled = [] {
    const char* value = std::getenv("GTAV_FSR_FG_DEBUG");
    return value && *value == '1';
  }();
  return enabled;
}

// Temporal anti-aliasing (and upscaling when output is larger than color_width x color_height):
// the jittered scene colour, its depth (Depth32Float), camera motion in pixels (RG16Float, this
// frame's position to the previous frame's) and the jitter of this frame's draws, in pixels.
struct TemporalInputs {
  uint64_t frame_id = 0;  // guest frame, independent of the scaler's local history age
  plume::RenderTexture* color = nullptr;
  uint32_t color_width = 0, color_height = 0;
  plume::RenderTexture* depth = nullptr;
  plume::RenderTexture* motion = nullptr;
  plume::RenderTexture* output = nullptr;  // RENDER_TARGET | UNORDERED_ACCESS
  float jitter_x = 0, jitter_y = 0;
  bool reset = false;           // a camera cut: no history
  bool depth_reversed = false;  // 1 is near
  bool auto_exposure = true;
  float sharpness = 0;
};

// Frame generation (AMD FSR or Apple MetalFX): the frame between the previous
// and this one's HUD-less colour, with this frame's HUD (ui: the finished frame, colour and HUD
// composited) laid over it. Depth and motion as TemporalInputs, at input_width x input_height.
struct InterpolateInputs {
  uint64_t frame_id = 0, previous_id = 0;
  plume::RenderTexture* color = nullptr;  // this frame without the HUD
  plume::RenderTexture* prev_color = nullptr;
  plume::RenderTexture* ui = nullptr;  // this frame as shown
  plume::RenderTexture* depth = nullptr;
  plume::RenderTexture* motion = nullptr;
  plume::RenderTexture* output = nullptr;  // RENDER_TARGET | UNORDERED_ACCESS
  uint32_t input_width = 0, input_height = 0;
  float jitter_x = 0, jitter_y = 0;            // current frame's jitter; guest pixels to Apple MetalFX,
                                              //   render pixels to AMD FSR (FsrInterpolate)
  float prev_jitter_x = 0, prev_jitter_y = 0;  // previous frame's jitter in render pixels (AMD FSR)
  uint32_t frame_index = 0;  // consecutive interpolations since the last cut
  float delta_time = 1.0f / 30.0f;
  float near_plane = 0.1f, far_plane = 10000.0f, fov_degrees = 60.0f, aspect = 16.0f / 9.0f;
  bool reset = false;
  bool depth_reversed = false;
  float world_to_view[16] = {}, view_to_clip[16] = {};
  bool has_matrices = false;
  bool share_scaler = true;  // the frame's MetalFX temporal scaler made the color: chained with it
};
#ifdef __APPLE__
// The GPU samples BC (DXT) compressed textures (Macs; iPhones whose GPU reports it).
bool SupportsBC();

// src's top-left src_width x src_height upscaled into the whole of dst (a render target with
// UNORDERED_ACCESS) by MetalFX's spatial scaler. False: MetalFX cannot (the caller stretches).
// hdr_scene: the 3D scene before post-processing (linear HDR; a scaler of its own).
bool SpatialUpscale(plume::RenderCommandList* list, plume::RenderTexture* src, uint32_t src_width,
                    uint32_t src_height, plume::RenderTexture* dst, bool hdr_scene = false);

const char* Fsr4Issue();
bool Fsr4Scale(plume::RenderCommandList*, const TemporalInputs&, bool lite, bool ultra);
void ReleaseFsr4();
bool FsrScale(plume::RenderCommandList*, const TemporalInputs&, bool fsr3, float, float, float, int);
bool TemporalScale(plume::RenderCommandList* list, const TemporalInputs& in);
const char* FrameInterpolationIssue();
bool FrameInterpolationAvailable();
bool FsrInterpolate(plume::RenderCommandList* list, const InterpolateInputs& in);
bool Interpolate(plume::RenderCommandList* list, const InterpolateInputs& in);
#else
inline bool SupportsBC() { return false; }
inline const char* Fsr4Issue() { return "FSR 4 requires Metal on Apple Silicon."; }
inline bool Fsr4Scale(plume::RenderCommandList*, const TemporalInputs&, bool, bool) { return false; }
inline void ReleaseFsr4() {}
inline bool FsrScale(plume::RenderCommandList*, const TemporalInputs&, bool, float, float, float, int) { return false; }
inline bool TemporalScale(plume::RenderCommandList*, const TemporalInputs&) { return false; }
inline const char* FrameInterpolationIssue() { return "Requires Metal."; }
inline bool FrameInterpolationAvailable() { return false; }
inline bool FsrInterpolate(plume::RenderCommandList*, const InterpolateInputs&) { return false; }
inline bool Interpolate(plume::RenderCommandList*, const InterpolateInputs&) { return false; }
inline bool SpatialUpscale(plume::RenderCommandList*, plume::RenderTexture*, uint32_t, uint32_t,
                           plume::RenderTexture*, bool = false) {
  return false;
}
#endif

}  // namespace gtav::native::metalfx
