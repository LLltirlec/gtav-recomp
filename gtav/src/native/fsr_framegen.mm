// AMD FidelityFX FSR Frame Interpolation 3.1.6 and Optical Flow V5 on Metal.
// The renderer supplies two consecutive HUD-less frames, handles cuts, and
// presents the interpolated result before presenting the new game frame.
#include "metalfx.h"
#import <Metal/Metal.h>
#include <rex/logging.h>
#include <algorithm>
#include <cmath>
#include <memory>

namespace gtav::native::metalfx {
namespace {
#include "shaders/fsr2/framegen.inc"

// Pack the two luma planes into RG. Optical flow runs at a reduced resolution,
// independent of the scene upscaler. The game presents SDR before Auto HDR.
constexpr char prepareLuma[] = R"FSR(
#include <metal_stdlib>
using namespace metal;
kernel void CS(texture2d<float> current [[texture(0)]], texture2d<float> previous [[texture(1)]],
               texture2d<float, access::write> dst [[texture(2)]], uint2 p [[thread_position_in_grid]]) {
    constexpr sampler linear(coord::normalized, filter::linear, address::clamp_to_edge);
    float2 size(dst.get_width(), dst.get_height());
    float2 pos = (float2(p) + 0.5f) / size;
    float3 weights = float3(0.2126f, 0.7152f, 0.0722f);
    float2 luma = 0;
    int count = current.get_width() >= 4 * dst.get_width() ? 4 : 1;
    for (int i = 0; i < count; ++i) {
        float2 offset = count == 1 ? float2(0) : (float2(i & 1, i >> 1) - 0.5f) * 0.5f;
        float2 uv = pos + offset / size;
        luma += float2(dot(current.sample(linear, uv).rgb, weights),
                       dot(previous.sample(linear, uv).rgb, weights));
    }
    dst.write(float4(luma / float(count), 0, 0), p);
}
)FSR";

struct Constants {
  int render[2], display[2];
  float reciprocal[2], nearPlane, farPlane;
  int colorSize[2], mode, reset;
  float projection[4], delta;
  int hasHudless, distortion[2];
  float flowScale[2];
  int blockSize, flags, maximum[2], halfRes, instances;
  int rectBase[2], rectSize[2];
  float debug[3];
  unsigned transfer;
  float luminance[2], tanHalf;
  int pad;
  float jitter[2], motionScale[2];
  int colorBase[2];
  float prevJitter[2];  // previous frame's render-pixel jitter (the interpolate pass unjitters it)
};
static_assert(sizeof(Constants) == 192);
struct FlowConstants {
  int size[2], level, levels, frameIndex, transfer;
  float luminance[2];
};
static_assert(sizeof(FlowConstants) == 32);
using Texture = id<MTLTexture>;
using Encoder = id<MTLComputeCommandEncoder>;
using Buffer = id<MTLBuffer>;
constexpr int kFlowLevels = 4;
constexpr int kMaxMips = 11;
enum Pass { Dilate, Reproject, GameField, GamePyramid, FlowField, Disocclusion, InterpolateFrame,
            ColorPyramid, Fill, Search, Filter, Scale, Luma, DebugView, PassCount };

Texture MakeTexture(id<MTLDevice> device, MTLPixelFormat format, int w, int h, int levels = 1) {
  auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:w height:h mipmapped:NO];
  desc.storageMode = MTLStorageModePrivate;
  desc.mipmapLevelCount = levels;
  desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  return [device newTextureWithDescriptor:desc];
}

struct Pyramid {
  Texture texture, mip[kMaxMips];
  int levels = 0;
  bool init(id<MTLDevice> gpu, MTLPixelFormat format, int w, int h, int count) {
    levels = std::min(count, 1 + int(std::log2(std::min(w, h))));
    texture = MakeTexture(gpu, format, w, h, levels);
    if (!texture) return false;
    for (int i = 0; i < levels; ++i) {
      mip[i] = [texture newTextureViewWithPixelFormat:format textureType:MTLTextureType2D
                                              levels:NSMakeRange(i, 1) slices:NSMakeRange(0, 1)];
      if (!mip[i]) return false;
    }
    return true;
  }
};

struct Resources {
  int w, h, ow, oh, flowW, flowH;
  Texture vectors, depth, mask, interpolated;
  Buffer previousZ, halfwayZ, gameX, gameY, flowX, flowY;
  Pyramid games, colors, luma;
  Texture prediction[kFlowLevels], search[kFlowLevels], filtered[kFlowLevels];

  bool init(id<MTLDevice> gpu) {
    // Optical flow only supplements the game vectors. At 900p and above,
    // reserve more GPU time for the base frame and full-resolution synthesis.
    int divisor = ow * oh >= 1600 * 900 ? 4 : 2;
    flowW = ow / divisor;
    flowH = oh / divisor;
    auto field = [&](int x, int y) {
      return [gpu newBufferWithLength:size_t(x)*y*4 options:MTLResourceStorageModePrivate];
    };
    vectors = MakeTexture(gpu, MTLPixelFormatRG16Float, w, h);
    depth = MakeTexture(gpu, MTLPixelFormatR32Float, w, h);
    mask = MakeTexture(gpu, MTLPixelFormatRG8Unorm, w, h);
    interpolated = MakeTexture(gpu, MTLPixelFormatRGBA16Float, ow, oh);
    previousZ = field(w,h); halfwayZ = field(w,h);
    gameX = field(w,h); gameY = field(w,h);
    if (!vectors || !depth || !mask || !interpolated || !previousZ || !halfwayZ || !gameX || !gameY) return false;
    if (!games.init(gpu, MTLPixelFormatRGBA16Float, w/2, h/2, 11) ||
        !colors.init(gpu, MTLPixelFormatRGBA16Float, ow/2, oh/2, 10) ||
        !luma.init(gpu, MTLPixelFormatRG8Unorm, flowW, flowH, kFlowLevels)) return false;
    for (int i = 0; i < kFlowLevels; ++i) {
      int x = (luma.mip[i].width + 7) / 8, y = (luma.mip[i].height + 7) / 8;
      if (!i) { flowX = field(x,y); flowY = field(x,y); }
      prediction[i] = MakeTexture(gpu, MTLPixelFormatRG16Sint, x, y);
      search[i] = MakeTexture(gpu, MTLPixelFormatRG16Sint, x, y);
      filtered[i] = MakeTexture(gpu, MTLPixelFormatRG16Sint, x, y);
      if (!prediction[i] || !search[i] || !filtered[i]) return false;
    }
    return flowX && flowY;
  }
};

struct State {
  id<MTLDevice> device;
  id<MTLComputePipelineState> pipelines[PassCount];
  id<MTLSamplerState> linear;
  std::shared_ptr<Resources> resources;

  bool compile(id<MTLDevice> gpu) {
    const char* sources[PassCount] = {reconstruct_and_dilate, reconstruct_previous_depth, game_motion_vector_field,
        compute_game_vector_field_inpainting_pyramid, optical_flow_vector_field, disocclusion_mask,
        interpolate, compute_inpainting_pyramid, inpainting, compute_optical_flow_advanced,
        filter_optical_flow, scale_optical_flow_advanced, prepareLuma, debug_view};
    for (int i = 0; i < PassCount; ++i) {
      if (i == DebugView && !FsrDebugView()) continue;
      NSError* error = nil;
      auto library = [gpu newLibraryWithSource:[NSString stringWithUTF8String:sources[i]] options:nil error:&error];
      auto function = [library newFunctionWithName:@"CS"];
      if (function) pipelines[i] = [gpu newComputePipelineStateWithFunction:function error:&error];
      if (!function || !pipelines[i]) {
        REXLOG_WARN("[fsr-fg] Metal pass {} failed: {}", i, error.localizedDescription.UTF8String ?: "missing CS");
        return false;
      }
    }
    // AMD's 64-thread SAD reduction supports one or two SIMD groups.
    auto lanes = pipelines[Search].threadExecutionWidth;
    if (lanes != 32 && lanes != 64) return false;
    auto desc = [MTLSamplerDescriptor new];
    desc.minFilter = desc.magFilter = MTLSamplerMinMagFilterLinear;
    linear = [gpu newSamplerStateWithDescriptor:desc];
    if (!linear) return false;
    device = gpu;
    return true;
  }
};
}  // namespace

bool FsrInterpolate(plume::RenderCommandList* list, const InterpolateInputs& in) {
  if (in.previous_id + 1 != in.frame_id) return false;
  static State s{};
  @autoreleasepool {
    Texture color = (__bridge Texture)in.color->getNativeHandle();
    Texture prev = (__bridge Texture)in.prev_color->getNativeHandle();
    Texture ui = (__bridge Texture)in.ui->getNativeHandle();
    Texture depth = (__bridge Texture)in.depth->getNativeHandle();
    Texture motion = (__bridge Texture)in.motion->getNativeHandle();
    Texture out = (__bridge Texture)in.output->getNativeHandle();
    int w = in.input_width, h = in.input_height, ow = int(out.width), oh = int(out.height);
    if (!color || !prev || !ui || !depth || !motion || !out || w < 32 || h < 32 || ow < 64 || oh < 64 ||
        color.width != out.width || color.height != out.height || motion.width < w || motion.height < h ||
        depth.width < w || depth.height < h || !in.depth_reversed) return false;
    if (s.device != color.device) {
      s = State{};
      if (!s.compile(color.device)) return false;
    }
    auto r = s.resources;
    if (!r || r->w != w || r->h != h || r->ow != ow || r->oh != oh) {
      r = std::make_shared<Resources>();
      r->w = w; r->h = h; r->ow = ow; r->oh = oh;
      if (!r->init(color.device)) return false;
      s.resources = r;
      REXLOG_INFO("[fsr-fg] AMD Frame Interpolation 3.1.6 {}x{}, Optical Flow V5 {}x{}, {} levels",
                  ow, oh, r->flowW, r->flowH, kFlowLevels);
    }
    id<MTLCommandBuffer> cb = (__bridge id<MTLCommandBuffer>)list->beginExternalEncoding();
    if (!cb) return false;
    [cb addCompletedHandler:^(id<MTLCommandBuffer> completed) {
      // Plume uses unretained references. Hold both the private surfaces and
      // the external inputs if the next frame changes resolution or provider.
      (void)r; (void)color; (void)prev; (void)ui; (void)depth; (void)motion; (void)out;
      if (completed.error) REXLOG_WARN("[fsr-fg] {}", completed.error.localizedDescription.UTF8String);
    }];

    float ty = std::tan(in.fov_degrees * 0.00872664626f), tx = ty * w / h;
    float q = in.near_plane / (in.far_plane - in.near_plane);
    Constants c{{w,h},{ow,oh},{1.f/ow,1.f/oh},in.near_plane,in.far_plane,{ow,oh},0,0,
                {-q,q*in.far_plane,tx,ty},in.delta_time*1000.f,1,{1,1},{1.f/r->flowW,1.f/r->flowH},8,0,
                {w,h},1,1,{},{ow,oh},{},0,{0,1},tx,0,{in.jitter_x,in.jitter_y},{1.f/w,1.f/h},{},
                {in.prev_jitter_x,in.prev_jitter_y}};
    auto begin = [&](Pass pass) {
      auto enc = [cb computeCommandEncoder];
      [enc setComputePipelineState:s.pipelines[pass]];
      [enc setBytes:&c length:sizeof(c) atIndex:20];
      [enc setSamplerState:s.linear atIndex:0];
      return enc;
    };
    auto dispatch = [](Encoder enc, int x, int y) {
      [enc dispatchThreads:MTLSizeMake(x,y,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
      [enc endEncoding];
    };
    auto blit = [cb blitCommandEncoder];
    for (Buffer buffer : {r->previousZ, r->halfwayZ, r->gameX, r->gameY, r->flowX, r->flowY})
      [blit fillBuffer:buffer range:NSMakeRange(0, buffer.length) value:0];
    [blit endEncoding];

    auto enc = begin(Luma);
    [enc setTexture:color atIndex:0]; [enc setTexture:prev atIndex:1];
    [enc setTexture:r->luma.mip[0] atIndex:2];
    dispatch(enc,r->flowW,r->flowH);
    blit = [cb blitCommandEncoder];
    [blit generateMipmapsForTexture:r->luma.texture];
    [blit endEncoding];

    // The guest signals camera cuts. Both frames are available immediately,
    // so the optical-flow history warmup of the streaming API is unnecessary.
    for (int i = kFlowLevels-1; i >= 0; --i) {
      FlowConstants of{{r->flowW,r->flowH},i,kFlowLevels,6,0,{0,1}};
      int x = r->filtered[i].width, y = r->filtered[i].height;
      enc = begin(Search);
      [enc setBytes:&of length:sizeof(of) atIndex:20];
      [enc setTexture:r->luma.mip[i] atIndex:0]; [enc setTexture:r->prediction[i] atIndex:6];
      [enc setTexture:r->search[i] atIndex:12];
      [enc dispatchThreadgroups:MTLSizeMake((x+1)/2,(y+1)/2,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
      [enc endEncoding];
      enc = begin(Filter);
      [enc setTexture:r->search[i] atIndex:0]; [enc setTexture:r->filtered[i] atIndex:12];
      dispatch(enc,x,y);
      if (!i) break;
      enc = begin(Scale);
      [enc setBytes:&of length:sizeof(of) atIndex:20];
      [enc setTexture:r->luma.mip[i] atIndex:0]; [enc setTexture:r->filtered[i] atIndex:2];
      [enc setTexture:r->prediction[i-1] atIndex:12];
      [enc dispatchThreads:MTLSizeMake(r->prediction[i-1].width,r->prediction[i-1].height,4)
        threadsPerThreadgroup:MTLSizeMake(4,4,4)];
      [enc endEncoding];
    }

    enc = begin(Dilate);
    [enc setTexture:motion atIndex:0]; [enc setTexture:depth atIndex:1];
    [enc setBuffer:r->previousZ offset:0 atIndex:12];
    [enc setTexture:r->vectors atIndex:13]; [enc setTexture:r->depth atIndex:14];
    dispatch(enc,w,h);

    enc = begin(Reproject);
    [enc setTexture:r->vectors atIndex:0]; [enc setTexture:r->depth atIndex:1];
    [enc setBuffer:r->halfwayZ offset:0 atIndex:12];
    dispatch(enc,w,h);

    // Finish the primary field before tracing secondary vectors into gaps.
    // Otherwise the number of steps depends on threadgroup scheduling.
    for (int pass = 0; pass < 2; ++pass) {
      c.mode = pass;
      enc = begin(GameField);
      [enc setTexture:r->vectors atIndex:0]; [enc setTexture:r->depth atIndex:1];
      [enc setTexture:prev atIndex:2]; [enc setTexture:color atIndex:3];
      [enc setBuffer:r->gameX offset:0 atIndex:12]; [enc setBuffer:r->gameY offset:0 atIndex:13];
      dispatch(enc,w,h);
    }
    c.mode = 0;

    auto reduce = [&](Pass pass, const Pyramid& pyramid) {
      for (int level = 0; level < pyramid.levels; ++level) {
        auto e = begin(pass);
        if (pass == GamePyramid) {
          [e setBuffer:r->gameX offset:0 atIndex:0]; [e setBuffer:r->gameY offset:0 atIndex:1];
        } else [e setTexture:r->interpolated atIndex:0];
        [e setBytes:&level length:sizeof(level) atIndex:22];
        [e setTexture:level ? pyramid.mip[level-1] : color atIndex:9];
        [e setTexture:pyramid.mip[level] atIndex:26];
        dispatch(e,pyramid.mip[level].width,pyramid.mip[level].height);
      }
    };
    reduce(GamePyramid,r->games);

    enc = begin(FlowField);
    [enc setTexture:r->filtered[0] atIndex:0];
    [enc setTexture:prev atIndex:3]; [enc setTexture:color atIndex:4];
    [enc setBuffer:r->flowX offset:0 atIndex:12]; [enc setBuffer:r->flowY offset:0 atIndex:13];
    dispatch(enc,r->filtered[0].width,r->filtered[0].height);

    enc = begin(Disocclusion);
    [enc setBuffer:r->gameX offset:0 atIndex:0]; [enc setBuffer:r->gameY offset:0 atIndex:1];
    [enc setBuffer:r->previousZ offset:0 atIndex:2]; [enc setBuffer:r->halfwayZ offset:0 atIndex:4];
    [enc setTexture:r->depth atIndex:3]; [enc setTexture:r->games.texture atIndex:5];
    [enc setTexture:r->mask atIndex:12];
    dispatch(enc,w,h);

    enc = begin(InterpolateFrame);
    // AMD's second counter is FrameIndexSinceLastReset, not the guest ID.
    const uint32_t counters[] = {0, in.frame_index};
    [enc setBuffer:r->gameX offset:0 atIndex:0]; [enc setBuffer:r->gameY offset:0 atIndex:1];
    [enc setBuffer:r->flowX offset:0 atIndex:2]; [enc setBuffer:r->flowY offset:0 atIndex:3];
    [enc setTexture:prev atIndex:4]; [enc setTexture:color atIndex:5]; [enc setTexture:r->mask atIndex:6];
    [enc setTexture:r->games.texture atIndex:7]; [enc setBytes:counters length:sizeof(counters) atIndex:8];
    [enc setTexture:r->interpolated atIndex:12];
    dispatch(enc,ow,oh);
    reduce(ColorPyramid,r->colors);

    enc = begin(Fill);
    [enc setTexture:r->colors.texture atIndex:1]; [enc setTexture:ui atIndex:2];
    [enc setTexture:color atIndex:3]; [enc setTexture:r->interpolated atIndex:4]; [enc setTexture:out atIndex:12];
    dispatch(enc,ow,oh);
    if (FsrDebugView()) {
      // SDK debug view leaves the middle row showing the interpolated result.
      enc = begin(DebugView);
      [enc setBuffer:r->gameX offset:0 atIndex:0]; [enc setBuffer:r->gameY offset:0 atIndex:1];
      [enc setBuffer:r->flowX offset:0 atIndex:2]; [enc setBuffer:r->flowY offset:0 atIndex:3];
      [enc setTexture:r->mask atIndex:4]; [enc setTexture:ui atIndex:5];
      [enc setTexture:r->games.texture atIndex:6]; [enc setTexture:color atIndex:7];
      [enc setTexture:out atIndex:12];
      dispatch(enc,ow,oh);
      if (in.frame_index == 1 || in.frame_id % 60 == 0)
        REXLOG_INFO("[fsr-fg] debug view: history {}, scene + motion + depth {}, scale ({}, {})",
                    in.previous_id, in.frame_id, c.motionScale[0], c.motionScale[1]);
    }
    return true;
  }
}
}  // namespace gtav::native::metalfx
