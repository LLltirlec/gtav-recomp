// gtav - hardware ray-traced sun shadows on Metal (raytrace.mm; macOS and iOS, Metal only).
//
// The world the frame draws (its G-buffer and shadow-cascade draws: float3 positions, not skinned)
// goes into acceleration structures: one per mesh, cached by content, and one for the scene,
// rebuilt every frame from the draws' world matrices (gWorld, VS c0-c3). GTA V's deferred sun
// shadow pass (ps 5416149F, a full-screen draw multiplying the cascades' shadow factor into a
// G-buffer target the sun lighting reads) is replaced by ray-traced visibility: several rays per
// pixel towards the sun's disc (soft shadows that sharpen towards the contact), accumulated over
// frames and filtered, multiplied into the same target.

#pragma once

#include <cstdint>
#include <functional>
#include <vector>

#include <plume_render_interface.h>

namespace gtav::native::raytrace {

// The device has hardware ray tracing (and --gtav_rt_shadows is on).
// --gtav_rt_hybrid: BeginSunShadows/FinishSunShadows in place of ApplySunShadows.

// A mesh's texture: what a ray hitting it sees (its colour); a cut-out's alpha (foliage, fences)
// also lets rays pass where it is under the reference.
struct Material {
  void* texture = nullptr;  // MTLTexture (retained by the mesh)
  uint64_t texture_key = 0;
  int uv_element = -1;      // (the caller's: the vertex element its texture coordinates are in)
  float alpha_ref = 0.5f;
  bool cutout = false;      // alpha tested (else the texture only colours what rays hit)
  bool glass = false;       // see-through: rays pass, dimmed and tinted by its alpha and colour
};

// A mesh instance of this frame (world: the row-vector world matrix, gWorld). `fill` gives its
// positions (xyz floats), triangle list indices and, with a material, texture coordinates (uv
// floats per vertex) the first time the mesh is seen; false: unusable.
using FillFn = std::function<bool(std::vector<float>& positions, std::vector<uint32_t>& indices,
                                  std::vector<float>* uvs)>;
// Whether the next AddInstance/AddDynamic calls' objects cast shadows (the game draws them into
// its shadow maps); non-casters still occlude ambient light, bounce light and reflections.
// A mesh whose vertices move (skinned peds and vehicles): this frame's positions (xyz, before
// `world`), its triangle list indices and, with a material, texture coordinates. In this frame's
// scene only; its structure is refitted while the key's vertex and index counts stay the same.

struct ShadowInputs {
  plume::RenderTexture* target = nullptr;  // the shadow pass's render target (multiplied in)
  plume::RenderTexture* depth = nullptr;   // the scene's depth (reversed: near 1)
  uint32_t width = 0, height = 0;          // the target's pixels used (the scene's size)
  float view_proj[16] = {};                // this frame's (row vectors, as GTA's shaders)
  float prev_view_proj[16] = {};           // the previous frame's
  bool history = false;                    // prev_view_proj is valid (no camera cut)
  float sun_dir[3] = {0, 0, 1};            // towards the sun, world space
  float eye[3] = {};                       // the camera, world space
  uint64_t frame = 0;
  uint32_t write_mask = 0xF;               // the pass's channels (plume bits: 1 R, 2 G, 4 B, 8 A)
};
// Builds the frame's acceleration structures and multiplies the sun's visibility into the target.
// False: nothing done (the caller lets the game's own shadow pass draw).

// The same, combined with the game's cascades: BeginSunShadows before the game's pass draws (keeps
// the target's channels), FinishSunShadows after it (the cascades' factor is what the pass
// multiplied in). The cascades keep what the acceleration structures do not hold (skinned peds and
// vehicles, alpha-tested foliage) and give way where the world's own ray-traced shadow is.
// False: nothing done (no FinishSunShadows).

// A local light (point or spot) about to draw additively into `target`: its soft visibility over
// its screen rectangle into the target's alpha (the light draws must then blend src * dst alpha).
// The first light saves the target's alpha, EndLights puts it back. False: not shadowed (draw
// it as is).
struct LightInputs {
  plume::RenderTexture* target = nullptr;
  plume::RenderTexture* depth = nullptr;
  uint32_t width = 0, height = 0;
  float view_proj[16] = {};
  float light[4] = {};  // xyz the light, w its range
  float dir[3] = {0, 0, -1};  // where a spot light points
  int type = 0;               // GTA's (c141.x): 2 spot, 4 point
  float strength = 1.0f;      // its colour's brightness x intensity (c140): faint fill lights cast none
  bool dual = false;          // a vehicle's headlights: two lamps (c146, c147) for one light
  float lamp_a[3] = {}, lamp_b[3] = {};
  float cone_cos = -2.0f;     // a spot's widest edge (cosine, from c142): nothing past it is lit by it
  uint64_t frame = 0;
};
// Whether the light gets a shadow (checked before the pass is touched; ShadowLight then draws it).
// Every light the frame draws (also those not shadowed): what lights the rays' hits off screen.
// color: the light's colour times its intensity; cone: GTA's c142 (y: the cosine of a spot's edge).

// Ray-traced ambient occlusion written over GTA's SSAO result (its 640x360 target's red channel,
// after the game's last SSAO draw). False: nothing done.
struct AoInputs {
  plume::RenderTexture* target = nullptr;  // the SSAO target
  plume::RenderTexture* depth = nullptr;   // the scene's depth
  uint32_t width = 0, height = 0;          // the target's pixels used
  uint32_t depth_width = 0, depth_height = 0;  // the depth's pixels used (the scene's size)
  float view_proj[16] = {}, prev_view_proj[16] = {};
  bool history = false;
  uint64_t frame = 0;
};
// The scene's depth kept for the indirect pass when the sun's shadow pass did not keep it (rain,
// where the game has no shadow pass), whether or not ambient occlusion runs.
// The G-buffer's specular target (EDRAM 480: R intensity, G gloss), kept for this frame's
// reflections (in every weather: the sun's shadow pass does not run in rain).
// (resolved per tile: the source pixels x, y, w, h go to dx, dy of the kept copy)

// Ray-traced indirect light and reflections added to the lit scene (the resolved HDR scene the
// post-processing is about to read). False: nothing done.
struct IndirectInputs {
  plume::RenderTexture* scene = nullptr;   // the lit scene (read and rewritten in place)
  plume::RenderTexture* albedo = nullptr;  // the G-buffer's diffuse colour
  plume::RenderTexture* depth = nullptr;
  uint32_t width = 0, height = 0;          // the scene's pixels used
  uint32_t depth_width = 0, depth_height = 0;  // the depth's (the sun pass's scene size)
  float sun_dir[3] = {0, 0, 1};            // (surfaces drawn after the sun's pass: water, glass)
  float lighting[12] = {};                 // the sun's colour, the ambient above, below (rays' hits)
  float view_proj[16] = {}, prev_view_proj[16] = {};
  bool history = false;
  uint64_t frame = 0;
};

// Ends the frame's instance list (after ApplySunShadows or when it did not run).
#ifdef __APPLE__
bool Available();
bool Hybrid();
void AddInstance(uint64_t key, const float world[16], const Material* material, const FillFn& fill);
void SetCaster(bool caster);
void AddDynamic(uint64_t key, const float world[16], const Material* material, const std::vector<float>& positions,
                const std::vector<uint32_t>& indices, const std::vector<float>* uvs);
bool ApplySunShadows(plume::RenderCommandList* list, const ShadowInputs& in);
bool BeginSunShadows(plume::RenderCommandList* list, const ShadowInputs& in);
void FinishSunShadows(plume::RenderCommandList* list);
bool AcceptLight(const LightInputs& in);
bool ShadowLight(plume::RenderCommandList* list, const LightInputs& in);
void AddLight(const float pos[3], float range, const float color[3], int type, const float dir[3], float cone_cos);
void EndLights(plume::RenderCommandList* list);
bool AmbientOcclusion(plume::RenderCommandList* list, const AoInputs& in);
void KeepDepth(plume::RenderCommandList* list, plume::RenderTexture* scene_depth, uint64_t frame);
void KeepSpecular(plume::RenderCommandList* list, plume::RenderTexture* specular, uint64_t frame, const uint32_t rect[4],
                  const uint32_t at[2], uint32_t full_w, uint32_t full_h);
bool Indirect(plume::RenderCommandList* list, const IndirectInputs& in);
void EndFrame();
#else
inline bool Available() { return false; }
inline bool Hybrid() { return false; }
inline void AddInstance(uint64_t, const float*, const Material*, const FillFn&) {}
inline void SetCaster(bool) {}
inline void AddDynamic(uint64_t, const float*, const Material*, const std::vector<float>&, const std::vector<uint32_t>&, const std::vector<float>*) {}
inline bool ApplySunShadows(plume::RenderCommandList*, const ShadowInputs&) { return false; }
inline bool BeginSunShadows(plume::RenderCommandList*, const ShadowInputs&) { return false; }
inline void FinishSunShadows(plume::RenderCommandList*) {}
inline bool AcceptLight(const LightInputs&) { return false; }
inline bool ShadowLight(plume::RenderCommandList*, const LightInputs&) { return false; }
inline void AddLight(const float*, float, const float*, int, const float*, float) {}
inline void EndLights(plume::RenderCommandList*) {}
inline bool AmbientOcclusion(plume::RenderCommandList*, const AoInputs&) { return false; }
inline void KeepDepth(plume::RenderCommandList*, plume::RenderTexture*, uint64_t) {}
inline void KeepSpecular(plume::RenderCommandList*, plume::RenderTexture*, uint64_t, const uint32_t*, const uint32_t*, uint32_t, uint32_t) {}
inline bool Indirect(plume::RenderCommandList*, const IndirectInputs&) { return false; }
inline void EndFrame() {}
#endif

}  // namespace gtav::native::raytrace
