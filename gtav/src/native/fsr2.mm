// AMD FidelityFX FSR 2.2.1 on Metal. The game's own tone mapping follows this pass.
#include "metalfx.h"
#import <Metal/Metal.h>
#include <rex/logging.h>
#include <cmath>

namespace gtav::native::metalfx {
namespace {
#include "shaders/fsr2/passes.inc"

// Only the shading-change mip is consumed with fixed exposure. Average log
// luminance directly over each 32x32 footprint instead of building unused mips.
constexpr char luminance[] = R"FSR(
#include <metal_stdlib>
using namespace metal;
kernel void CS(texture2d<float, access::read> color [[texture(0)]],
               texture2d<float, access::write> result [[texture(1)]],
               uint2 tile [[threadgroup_position_in_grid]], uint lane [[thread_index_in_threadgroup]]) {
    threadgroup float sums[64];
    float sum = 0;
    for (uint i = lane; i < 1024; i += 64) {
        float3 rgb = color.read(tile * 32 + uint2(i % 32, i / 32)).rgb;
        sum += log(max(1e-4f, dot(rgb, float3(0.2126f, 0.7152f, 0.0722f))));
    }
    sums[lane] = sum;
    for (uint step = 32; step; step >>= 1) {
        threadgroup_barrier(mem_flags::mem_threadgroup);
        if (lane < step) sums[lane] += sums[lane + step];
    }
    if (!lane) result.write(float4(sums[0] / 1024), tile);
}
)FSR";

// The game supplies rigid transforms, but no per-bone motion. Reject history
// where a moving silhouette covers the background or reveals a new surface.
// Compare in unjittered coordinates, with motion in current-to-previous pixels.
constexpr char visibility[] = R"FSR(
#include <metal_stdlib>
using namespace metal;
kernel void CS(depth2d<float> depth [[texture(0)]], texture2d<float> motion [[texture(1)]],
               texture2d<float> previous [[texture(2)]], texture2d<float, access::write> current [[texture(3)]],
               texture2d<float, access::write> mask [[texture(4)]], texture2d<float> color [[texture(5)]],
               constant float4& shift [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {
    float z = depth.read(p);
    float3 rgb = max(color.read(p).rgb, 0.f);
    float luma = log2(0.01f + dot(rgb, float3(0.2126f,0.7152f,0.0722f)));
    current.write(float4(z, luma, 0, 0), p);
    float2 pos = float2(p) + 0.5f + motion.read(p).xy + shift.xy;
    float2 size = float2(previous.get_width(), previous.get_height());
    float reactive = 1.f;
    if (shift.z == 0 && all(pos >= 0.f) && all(pos < size)) {
        float2 old = previous.read(uint2(pos)).xy;
        float change = abs(old.x - z) / max(max(old.x, z), 1e-5f);
        // Ignore small depth changes from camera translation. Large changes
        // take precedence over color similarity at the edge of a silhouette.
        // A jittered edge can straddle two texels even with a static camera.
        // Look for the same surface inside the reprojected bilinear footprint
        // before rejecting its history. Do not average foreground/background Z.
        if (change > 0.015f) {
            int2 origin = int2(floor(pos - 0.5f));
            for (int i = 0; i < 4; ++i) {
                int2 q = clamp(origin + int2(i & 1, i >> 1), int2(0), int2(size) - 1);
                float2 sampleData = previous.read(uint2(q)).xy;
                float relative = abs(sampleData.x - z) / max(max(sampleData.x, z), 1e-5f);
                if (relative < change) {
                    old = sampleData;
                    change = relative;
                }
            }
        }
        reactive = smoothstep(0.10f, 0.35f, change);
        float contrast = smoothstep(0.8f, 2.5f, abs(luma - old.y));
        reactive = max(reactive, contrast * smoothstep(0.015f, 0.10f, change));
    }
    mask.write(float4(reactive), p);
}
)FSR";

struct Constants {
  int render[2], maximum[2], display[2], input[2], mip[2], level, frame;
  float projection[4], jitter[2], motion[2], scale[2], cancellation[2];
  float exposure, previous, tan_half, phases, delta, dynamic, meters, pad;
};
static_assert(sizeof(Constants) == 128);
using Texture = id<MTLTexture>;
struct State {
  id<MTLDevice> device;
  id<MTLComputePipelineState> pipelines[6];
  id<MTLSamplerState> linear;
  Texture vectors[2], history[2], locks[2], luma[2];
  Texture surfaces[2], reactive;
  float lastX = 0, lastY = 0;
  Texture depth, lockInput, masks, prepared, newLocks, light, zero;
  id<MTLBuffer> nearest;
  int width = 0, height = 0, outWidth = 0, outHeight = 0, frame = 0;

  bool compile(id<MTLDevice> gpu) {
    const char* sources[] = {luminance, reconstruct_previous_depth, depth_clip, lock, accumulate, visibility};
    for (int i = 0; i < 6; ++i) {
      NSError* error = nil;
      auto library = [gpu newLibraryWithSource:[NSString stringWithUTF8String:sources[i]] options:nil error:&error];
      auto function = [library newFunctionWithName:@"CS"];
      if (function) pipelines[i] = [gpu newComputePipelineStateWithFunction:function error:&error];
      if (!function || !pipelines[i]) {
        REXLOG_WARN("[fsr2] Metal pass {} failed: {}", i, error.localizedDescription.UTF8String ?: "missing CS");
        return false;
      }
    }
    auto sampler = [MTLSamplerDescriptor new];
    sampler.minFilter = sampler.magFilter = MTLSamplerMinMagFilterLinear;
    linear = [gpu newSamplerStateWithDescriptor:sampler];
    if (!linear) return false;
    device = gpu;
    return true;
  }

  bool resize(int w, int h, int ow, int oh) {
    width = 0;
    auto make = [&](MTLPixelFormat format, int x, int y) {
      auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:x height:y mipmapped:NO];
      desc.storageMode = MTLStorageModePrivate;
      desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
      return [device newTextureWithDescriptor:desc];
    };
    for (int i = 0; i < 2; ++i) {
      surfaces[i] = make(MTLPixelFormatRG16Float, w, h);
      vectors[i] = make(MTLPixelFormatRG16Float, w, h);
      history[i] = make(MTLPixelFormatRGBA16Float, ow, oh);
      locks[i] = make(MTLPixelFormatRG16Float, ow, oh);
      luma[i] = make(MTLPixelFormatRGBA8Unorm, ow, oh);
      if (!surfaces[i] || !vectors[i] || !history[i] || !locks[i] || !luma[i]) return false;
    }
    reactive = make(MTLPixelFormatR8Unorm, w, h);
    depth = make(MTLPixelFormatR32Float, w, h);
    lockInput = make(MTLPixelFormatR16Float, w, h);
    masks = make(MTLPixelFormatRG8Unorm, w, h);
    prepared = make(MTLPixelFormatRGBA16Float, w, h);
    newLocks = make(MTLPixelFormatR32Float, ow, oh);
    light = make(MTLPixelFormatR16Float, w / 32, h / 32);
    zero = make(MTLPixelFormatR8Unorm, w, h);
    nearest = [device newBufferWithLength:size_t(w)*h*4 options:MTLResourceStorageModePrivate];

    if (!reactive || !depth || !lockInput || !masks || !prepared || !newLocks || !light || !zero || !nearest) return false;
    width = w; height = h; outWidth = ow; outHeight = oh;
    return true;
  }
};
}  // namespace

bool Fsr2Scale(plume::RenderCommandList* list, const TemporalInputs& in, float nearPlane, float farPlane,
               float fov, int phases) {
  // One scene, serialized on the renderer's command queue.
  static State s{};
  Texture color = (__bridge Texture)in.color->getNativeHandle();
  Texture depth = (__bridge Texture)in.depth->getNativeHandle();
  Texture motion = (__bridge Texture)in.motion->getNativeHandle();
  Texture out = (__bridge Texture)in.output->getNativeHandle();
  int w = in.color_width, h = in.color_height, ow = int(out.width), oh = int(out.height);
  if (!color || !depth || !motion || w < 32 || h < 32 || ow < w || oh < h) return false;
  bool reset = in.reset;
  if (s.device != color.device) {
    s = State{};
    if (!s.compile(color.device)) return false;
  }
  if (s.width != w || s.height != h || s.outWidth != ow || s.outHeight != oh) {
    if (!s.resize(w, h, ow, oh)) return false;
    REXLOG_INFO("[fsr2] AMD FSR 2.2.1 Metal {}x{} -> {}x{}, {} jitter phases", w,h,ow,oh,phases);
    reset = true;
  }
  id<MTLCommandBuffer> cb = (__bridge id<MTLCommandBuffer>)list->beginExternalEncoding();
  if (!cb) return false;
  if (reset) {
    // A command buffer retains the clear source until the GPU has finished.
    id<MTLBuffer> zeros = [s.device newBufferWithLength:size_t(ow*8+255)*oh options:MTLResourceStorageModePrivate];
    if (!zeros) return false;
    s.frame = 0;
    auto blit = [cb blitCommandEncoder];
    [blit fillBuffer:s.nearest range:NSMakeRange(0,s.nearest.length) value:0];
    [blit fillBuffer:zeros range:NSMakeRange(0,zeros.length) value:0];
    auto clear = [&](Texture tex, int bytes) {
      NSUInteger pitch = (tex.width * bytes + 255) & ~NSUInteger(255);
      [blit copyFromBuffer:zeros sourceOffset:0 sourceBytesPerRow:pitch sourceBytesPerImage:pitch*tex.height
                sourceSize:MTLSizeMake(tex.width,tex.height,1) toTexture:tex destinationSlice:0
          destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
    };
    clear(s.zero,1); clear(s.newLocks,4); clear(s.history[1],8);
    clear(s.locks[1],4); clear(s.luma[1],4); clear(s.vectors[1],4);
    [blit endEncoding];
  }
  int cur = s.frame & 1, prev = cur ^ 1;
  float ty = std::tan(fov * 0.00872664626f), tx = ty * w / h;
  float q = nearPlane / (farPlane - nearPlane);
  Constants c{{w,h},{w,h},{ow,oh},{int(color.width),int(color.height)},{w/32,h/32},4,s.frame,
              {-q,q*farPlane,tx,ty},{in.jitter_x,in.jitter_y},{1.f/w,1.f/h},{float(w)/ow,float(h)/oh},
              {},1,1,tx,float(phases),1.f/30,0,1,0};
  auto begin = [&](int pass) {
    auto enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:s.pipelines[pass]];
    [enc setBytes:&c length:sizeof(c) atIndex:1];
    [enc setSamplerState:s.linear atIndex:1];
    return enc;
  };
  auto dispatch = [](id<MTLComputeCommandEncoder> enc, int x, int y) {
    [enc dispatchThreads:MTLSizeMake(x,y,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
    [enc endEncoding];
  };
  auto enc = begin(0);
  [enc setTexture:color atIndex:0]; [enc setTexture:s.light atIndex:1];
  [enc dispatchThreadgroups:MTLSizeMake(w/32,h/32,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
  [enc endEncoding];

  enc = begin(1);
  [enc setBuffer:s.nearest offset:0 atIndex:12];
  [enc setTexture:motion atIndex:0]; [enc setTexture:depth atIndex:1];
  [enc setTexture:color atIndex:2]; [enc setTexture:s.zero atIndex:3];
  [enc setTexture:s.vectors[cur] atIndex:13]; [enc setTexture:s.depth atIndex:14];
  [enc setTexture:s.lockInput atIndex:15];
  dispatch(enc,w,h);

  enc = begin(5);
  const float shift[] = {s.lastX - in.jitter_x, s.lastY - in.jitter_y, reset ? 1.f : 0.f, 0};
  [enc setBytes:shift length:sizeof(shift) atIndex:0];
  [enc setTexture:depth atIndex:0]; [enc setTexture:motion atIndex:1];
  [enc setTexture:s.surfaces[prev] atIndex:2]; [enc setTexture:s.surfaces[cur] atIndex:3];
  [enc setTexture:s.reactive atIndex:4]; [enc setTexture:color atIndex:5];
  dispatch(enc,w,h);
  s.lastX = in.jitter_x;
  s.lastY = in.jitter_y;

  enc = begin(2);
  [enc setBuffer:s.nearest offset:0 atIndex:0];
  [enc setTexture:s.vectors[cur] atIndex:1]; [enc setTexture:s.depth atIndex:2];
  [enc setTexture:s.reactive atIndex:3]; [enc setTexture:s.reactive atIndex:4];
  [enc setTexture:s.vectors[prev] atIndex:5]; [enc setTexture:motion atIndex:6];
  [enc setTexture:color atIndex:7]; [enc setTexture:s.zero atIndex:9];
  [enc setTexture:s.masks atIndex:12]; [enc setTexture:s.prepared atIndex:13];
  dispatch(enc,w,h);

  enc = begin(3);
  [enc setBuffer:s.nearest offset:0 atIndex:13];
  [enc setTexture:s.lockInput atIndex:0]; [enc setTexture:s.newLocks atIndex:12];
  dispatch(enc,w,h);

  enc = begin(4);
  [enc setTexture:s.zero atIndex:0]; [enc setTexture:s.masks atIndex:1];
  [enc setTexture:s.vectors[cur] atIndex:2]; [enc setTexture:s.history[prev] atIndex:3];
  [enc setTexture:s.locks[prev] atIndex:4]; [enc setTexture:s.prepared atIndex:5];
  [enc setTexture:s.light atIndex:8]; [enc setTexture:s.luma[prev] atIndex:10];
  [enc setTexture:s.history[cur] atIndex:12]; [enc setTexture:s.locks[cur] atIndex:13];
  [enc setTexture:out atIndex:14]; [enc setTexture:s.newLocks atIndex:15];
  [enc setTexture:s.luma[cur] atIndex:16];
  [enc dispatchThreadgroups:MTLSizeMake((ow+7)/8,(oh+7)/8,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
  [enc endEncoding];
  ++s.frame;
  return true;
}
}  // namespace gtav::native::metalfx
