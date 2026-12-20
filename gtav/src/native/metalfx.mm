// gtav - MetalFX on the native renderer's Metal backend (see metalfx.h). Built with ARC.
#include "metalfx.h"
#include "shaders/visibility.h"
#include <cstring>
#include "metal4.h"
#import <simd/simd.h>

#import <Availability.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>

#include <mutex>

#include <rex/logging.h>

#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000 || __IPHONE_OS_VERSION_MAX_ALLOWED >= 260000
#define GTAV_HAS_METALFX_FRAME_INTERPOLATION 1
#endif

#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 270000 || __IPHONE_OS_VERSION_MAX_ALLOWED >= 270000
#define GTAV_FX27 1
#endif

namespace gtav::native::metalfx {

bool SupportsBC() {
  id<MTLDevice> device = MTLCreateSystemDefaultDevice();
  if (!device) return false;
  if (@available(iOS 16.4, macOS 11.0, *)) return device.supportsBCTextureCompression;
  return false;
}

namespace {

// The scaler of the last sizes and formats (making one costs milliseconds: kept while they hold).
struct SpatialState {
#ifdef GTAV_METAL4_FX
  id<MTLFXSpatialScalerBase> scaler = nil;
#else
  id<MTLFXSpatialScaler> scaler = nil;
#endif
  NSUInteger in_w = 0, in_h = 0, out_w = 0, out_h = 0;
  MTLPixelFormat in_format = MTLPixelFormatInvalid, out_format = MTLPixelFormatInvalid;
  bool metal4 = false;
  bool unsupported = false;
};
SpatialState g_spatial, g_spatial_scene;

struct TemporalState {
#ifdef GTAV_METAL4_FX
  id<MTLFXTemporalScalerBase> scaler = nil;
#else
  id<MTLFXTemporalScaler> scaler = nil;
#endif
  NSUInteger in_w = 0, in_h = 0, out_w = 0, out_h = 0;
  MTLPixelFormat color = MTLPixelFormatInvalid, depth = MTLPixelFormatInvalid, motion = MTLPixelFormatInvalid,
                 output = MTLPixelFormatInvalid;
  bool auto_exposure = true;
  id<MTLComputePipelineState> visibilityPass = nil;
  id<MTLTexture> mask = nil, surfaces[2] = {};
  unsigned surface = 0;
  float lastX = 0, lastY = 0;
  bool metal4 = false;
  bool unsupported = false;
};
TemporalState g_temporal;

#ifdef GTAV_HAS_METALFX_FRAME_INTERPOLATION
struct InterpolatorState {
  id scaler = nil;  // id<MTLFXFrameInterpolator> (macOS/iOS 26)
  NSUInteger in_w = 0, in_h = 0, out_w = 0, out_h = 0;
  MTLPixelFormat color = MTLPixelFormatInvalid, depth = MTLPixelFormatInvalid, motion = MTLPixelFormatInvalid,
                 ui = MTLPixelFormatInvalid, output = MTLPixelFormatInvalid;
  id shared = nil;  // the temporal scaler it was made with (MTLFXFrameInterpolatableScaler), or nil
  bool metal4 = false;
  bool unsupported = false;
};
InterpolatorState g_interpolator;
#endif
std::mutex g_mutex;

}  // namespace

bool SpatialUpscale(plume::RenderCommandList* list, plume::RenderTexture* src, uint32_t src_width,
                    uint32_t src_height, plume::RenderTexture* dst, bool hdr_scene) {
  std::lock_guard lock(g_mutex);
  auto& s = hdr_scene ? g_spatial_scene : g_spatial;
  if (s.unsupported) return false;
  id<MTLTexture> input = (__bridge id<MTLTexture>)src->getNativeHandle();
  id<MTLTexture> output = (__bridge id<MTLTexture>)dst->getNativeHandle();
  if (!input || !output) return false;
  if (!s.scaler || s.in_w != input.width || s.in_h != input.height || s.out_w != output.width ||
      s.out_h != output.height || s.in_format != input.pixelFormat || s.out_format != output.pixelFormat) {
    if (![MTLFXSpatialScalerDescriptor supportsDevice:input.device]) {
      s.unsupported = true;
      return false;
    }
    MTLFXSpatialScalerDescriptor* desc = [MTLFXSpatialScalerDescriptor new];
    desc.inputWidth = input.width;
    desc.inputHeight = input.height;
    desc.outputWidth = output.width;
    desc.outputHeight = output.height;
    desc.colorTextureFormat = input.pixelFormat;
    desc.outputTextureFormat = output.pixelFormat;
    desc.colorProcessingMode = hdr_scene ? MTLFXSpatialScalerColorProcessingModeHDR
                                         : MTLFXSpatialScalerColorProcessingModePerceptual;  // the presented (LDR) frame
    auto create = [&]() -> id {
      s.metal4 = false;
#ifdef GTAV_METAL4_FX
      if (@available(macOS 26.0, *)) {
        auto compiler = Metal4::Get(input.device).compiler;
        if (compiler && [MTLFXSpatialScalerDescriptor supportsMetal4FX:input.device]) {
          if (auto effect = [desc newSpatialScalerWithDevice:input.device compiler:compiler]) {
            s.metal4 = true;
            REXLOG_INFO("[metal] Metal 4 SpatialScaler");
            return effect;
          }
        }
      }
#endif
      return [desc newSpatialScalerWithDevice:input.device];
    };
    s.scaler = create();
    if (!s.scaler) return false;
    s.in_w = input.width, s.in_h = input.height, s.out_w = output.width, s.out_h = output.height;
    s.in_format = input.pixelFormat, s.out_format = output.pixelFormat;
  }
  id<MTLCommandBuffer> cb = (__bridge id<MTLCommandBuffer>)list->beginExternalEncoding();
  if (!cb) return false;
  s.scaler.colorTexture = input;
  s.scaler.outputTexture = output;
  s.scaler.inputContentWidth = std::min<NSUInteger>(src_width, input.width);
  s.scaler.inputContentHeight = std::min<NSUInteger>(src_height, input.height);
#ifdef GTAV_METAL4_FX
  if (@available(macOS 26.0, *)) {
    if (s.metal4) return Metal4::Encode(cb, (id<MTL4FXSpatialScaler>)s.scaler, {input, output});
  }
#endif
  [(id<MTLFXSpatialScaler>)s.scaler encodeToCommandBuffer:cb];
  return true;
}

bool TemporalScale(plume::RenderCommandList* list, const TemporalInputs& in) {
  std::lock_guard lock(g_mutex);
  auto& t = g_temporal;
  if (t.unsupported) return false;
  id<MTLTexture> color = (__bridge id<MTLTexture>)in.color->getNativeHandle();
  id<MTLTexture> depth = (__bridge id<MTLTexture>)in.depth->getNativeHandle();
  id<MTLTexture> motion = (__bridge id<MTLTexture>)in.motion->getNativeHandle();
  id<MTLTexture> output = (__bridge id<MTLTexture>)in.output->getNativeHandle();
  if (!color || !depth || !motion || !output) return false;
  const NSUInteger in_w = std::min<NSUInteger>(in.color_width, color.width);
  const NSUInteger in_h = std::min<NSUInteger>(in.color_height, color.height);
  bool fresh = false;
  if (!t.scaler || t.in_w != in_w || t.in_h != in_h || t.out_w != output.width || t.out_h != output.height ||
      t.color != color.pixelFormat || t.depth != depth.pixelFormat || t.motion != motion.pixelFormat ||
      t.output != output.pixelFormat || t.auto_exposure != in.auto_exposure) {
    if (![MTLFXTemporalScalerDescriptor supportsDevice:color.device]) {
      t.unsupported = true;
      return false;
    }
    MTLFXTemporalScalerDescriptor* desc = [MTLFXTemporalScalerDescriptor new];
    desc.inputWidth = in_w;
    desc.inputHeight = in_h;
    desc.outputWidth = output.width;
    desc.outputHeight = output.height;
    desc.colorTextureFormat = color.pixelFormat;
    desc.depthTextureFormat = depth.pixelFormat;
    desc.motionTextureFormat = motion.pixelFormat;
    desc.outputTextureFormat = output.pixelFormat;
    desc.autoExposureEnabled = in.auto_exposure;  // the scene is HDR, before the game's tone mapping
    // Current-to-previous motion is unjittered, in render pixels.
#ifdef GTAV_FX27
    if (@available(macOS 27.0, iOS 27.0, *)) {
      desc.jitteredMotionVectorsEnabled = NO;
      desc.outputResolutionMotionVectorsEnabled = NO;
    }
#endif
    if (@available(macOS 14.4, iOS 17.4, *)) {
      if (!t.visibilityPass) {
        NSError* error = nil;
        auto lib = [color.device newLibraryWithSource:[NSString stringWithUTF8String:visibility] options:nil error:&error];
        auto fn = [lib newFunctionWithName:@"CS"];
        if (fn) t.visibilityPass = [color.device newComputePipelineStateWithFunction:fn error:&error];
      }
      auto texture = [&](MTLPixelFormat format) {
        auto spec = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:in_w height:in_h mipmapped:NO];
        spec.storageMode = MTLStorageModePrivate;
        spec.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        return [color.device newTextureWithDescriptor:spec];
      };
      t.mask = texture(MTLPixelFormatR8Unorm);
      for (auto& tex : t.surfaces) tex = texture(MTLPixelFormatRG16Float);
      if (t.visibilityPass && t.mask && t.surfaces[0] && t.surfaces[1]) {
        desc.reactiveMaskTextureEnabled = YES;
        desc.reactiveMaskTextureFormat = MTLPixelFormatR8Unorm;
      } else t.mask = nil;
    }
    auto create = [&]() -> id {
      t.metal4 = false;
#ifdef GTAV_METAL4_FX
      if (@available(macOS 26.0, *)) {
        auto compiler = Metal4::Get(color.device).compiler;
        if (compiler && [MTLFXTemporalScalerDescriptor supportsMetal4FX:color.device]) {
          if (auto effect = [desc newTemporalScalerWithDevice:color.device compiler:compiler]) {
            t.metal4 = true;
            REXLOG_INFO("[metal] Metal 4 TemporalScaler");
            return effect;
          }
        }
      }
#endif
      return [desc newTemporalScalerWithDevice:color.device];
    };
    t.scaler = create();
    if (@available(macOS 14.4, iOS 17.4, *)) {
      if (!t.scaler && t.mask) {
        t.mask = nil;
        desc.reactiveMaskTextureEnabled = NO;
        desc.reactiveMaskTextureFormat = MTLPixelFormatInvalid;
        t.scaler = create();
      }
    }
    if (!t.scaler) {
      return false;
    }
    REXLOG_INFO("[metal] Temporal scaler {}x{} -> {}x{}, reactive mask {}", in_w, in_h, output.width, output.height, t.mask != nil);
    t.in_w = in_w, t.in_h = in_h, t.out_w = output.width, t.out_h = output.height;
    t.color = color.pixelFormat, t.depth = depth.pixelFormat, t.motion = motion.pixelFormat, t.output = output.pixelFormat;
    t.auto_exposure = in.auto_exposure;
    fresh = true;
  }
  id<MTLCommandBuffer> cb = (__bridge id<MTLCommandBuffer>)list->beginExternalEncoding();
  if (!cb) return false;
  auto s = t.scaler;
  if (@available(macOS 14.4, iOS 17.4, *)) {
    if (t.mask) {
      auto enc = [cb computeCommandEncoder];
      const float shift[] = {t.lastX - in.jitter_x, t.lastY - in.jitter_y, fresh || in.reset ? 1.f : 0.f, 0};
      [enc setComputePipelineState:t.visibilityPass];
      [enc setBytes:shift length:sizeof(shift) atIndex:0];
      [enc setTexture:depth atIndex:0]; [enc setTexture:motion atIndex:1];
      [enc setTexture:t.surfaces[t.surface] atIndex:2]; [enc setTexture:t.surfaces[t.surface ^ 1] atIndex:3];
      [enc setTexture:t.mask atIndex:4]; [enc setTexture:color atIndex:5];
      [enc dispatchThreads:MTLSizeMake(in_w,in_h,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
      [enc endEncoding];
      t.surface ^= 1;
      t.lastX = in.jitter_x;
      t.lastY = in.jitter_y;
      s.reactiveMaskTexture = t.mask;
    }
  }
  s.preExposure = 1.f;
  s.colorTexture = color;
  s.depthTexture = depth;
  s.motionTexture = motion;
  s.outputTexture = output;
  s.inputContentWidth = in_w;
  s.inputContentHeight = in_h;
  s.jitterOffsetX = in.jitter_x;
  s.jitterOffsetY = in.jitter_y;
  s.motionVectorScaleX = 1.0f;
  s.motionVectorScaleY = 1.0f;
  s.depthReversed = in.depth_reversed;
  s.reset = in.reset || fresh;
#ifdef GTAV_METAL4_FX
  if (@available(macOS 26.0, *)) {
    if (t.metal4) return Metal4::Encode(cb, (id<MTL4FXTemporalScaler>)s, {color, depth, motion, t.mask, output});
  }
#endif
  [(id<MTLFXTemporalScaler>)s encodeToCommandBuffer:cb];
  return true;
}

// @available specifies a minimum. Later releases use the same device capability check.
const char* FrameInterpolationIssue() {
#ifdef GTAV_HAS_METALFX_FRAME_INTERPOLATION
  if (@available(macOS 26.0, iOS 26.0, *)) {
    static const bool available = [] {
      id<MTLDevice> device = MTLCreateSystemDefaultDevice();
      return device != nil && [MTLFXFrameInterpolatorDescriptor supportsDevice:device];
    }();
    return available ? nullptr : "MetalFX interpolation is unsupported on this GPU.";
  }
  return "MetalFX interpolation requires macOS or iOS 26 or newer.";
#else
  return "This build needs the macOS or iOS 26 SDK or newer for interpolation.";
#endif
}

bool FrameInterpolationAvailable() { return FrameInterpolationIssue() == nullptr; }

bool Interpolate(plume::RenderCommandList* list, const InterpolateInputs& in) {
#ifdef GTAV_HAS_METALFX_FRAME_INTERPOLATION
  std::lock_guard lock(g_mutex);
  auto& t = g_interpolator;
  if (t.unsupported) return false;
  if (@available(macOS 26.0, iOS 26.0, *)) {
    id<MTLTexture> color = (__bridge id<MTLTexture>)in.color->getNativeHandle();
    id<MTLTexture> prev = (__bridge id<MTLTexture>)in.prev_color->getNativeHandle();
    id<MTLTexture> ui = (__bridge id<MTLTexture>)in.ui->getNativeHandle();
    id<MTLTexture> depth = (__bridge id<MTLTexture>)in.depth->getNativeHandle();
    id<MTLTexture> motion = (__bridge id<MTLTexture>)in.motion->getNativeHandle();
    id<MTLTexture> output = (__bridge id<MTLTexture>)in.output->getNativeHandle();
    if (!color || !prev || !ui || !depth || !motion || !output) return false;
    const NSUInteger in_w = std::min<NSUInteger>(in.input_width, depth.width);
    const NSUInteger in_h = std::min<NSUInteger>(in.input_height, depth.height);
    bool fresh = false;
    // The temporal scaler of this frame, when it produced the frame at these sizes: shared with the
    // interpolator (Apple's chaining contract: one jitter, depth and motion convention).
    id shared = nil;
    if (in.share_scaler && g_temporal.scaler && g_temporal.in_w == in_w && g_temporal.in_h == in_h &&
        g_temporal.out_w == output.width && g_temporal.out_h == output.height &&
        [g_temporal.scaler conformsToProtocol:@protocol(MTLFXFrameInterpolatableScaler)])
      shared = g_temporal.scaler;
    if (!t.scaler || t.in_w != in_w || t.in_h != in_h || t.out_w != output.width || t.out_h != output.height ||
        t.color != color.pixelFormat || t.depth != depth.pixelFormat || t.motion != motion.pixelFormat ||
        t.ui != ui.pixelFormat || t.output != output.pixelFormat || t.shared != shared) {
      t.scaler = nil;
      if (![MTLFXFrameInterpolatorDescriptor supportsDevice:color.device]) {
        t.unsupported = true;
        return false;
      }
      MTLFXFrameInterpolatorDescriptor* desc = [MTLFXFrameInterpolatorDescriptor new];
      desc.inputWidth = in_w;
      desc.inputHeight = in_h;
      desc.outputWidth = output.width;
      desc.outputHeight = output.height;
      desc.colorTextureFormat = color.pixelFormat;
      desc.depthTextureFormat = depth.pixelFormat;
      desc.motionTextureFormat = motion.pixelFormat;
      desc.uiTextureFormat = ui.pixelFormat;
      desc.outputTextureFormat = output.pixelFormat;
#ifdef GTAV_FX27
      if (@available(macOS 27.0, iOS 27.0, *)) {
        desc.requiresPrevColorTexture = YES;
        desc.distortionTextureEnabled = NO;
      }
#endif
      if (shared) desc.scaler = shared;
      auto create = [&]() -> id {
        t.metal4 = false;
#ifdef GTAV_METAL4_FX
        if (@available(macOS 26.0, *)) {
          auto compiler = Metal4::Get(color.device).compiler;
          if (compiler && [MTLFXFrameInterpolatorDescriptor supportsMetal4FX:color.device] && (!desc.scaler || g_temporal.metal4)) {
            if (auto effect = [desc newFrameInterpolatorWithDevice:color.device compiler:compiler]) {
              t.metal4 = true;
              REXLOG_INFO("[metal] Metal 4 FrameInterpolator");
              return effect;
            }
          }
        }
#endif
        if (desc.scaler && g_temporal.metal4) return nil;  // retry standalone
        return [desc newFrameInterpolatorWithDevice:color.device];
      };
      t.scaler = create();
      if (!t.scaler && shared) {  // (not accepted: on its own)
        desc.scaler = nil;
        shared = nil;
        t.scaler = create();
      }
      if (!t.scaler) {
        t.unsupported = true;
        return false;
      }
      t.shared = shared;
      REXLOG_INFO("[metal] MetalFX frame interpolator {}x{} -> {}x{}, {}", in_w, in_h, output.width, output.height,
                  shared ? "chained with the temporal scaler" : "on its own");
      t.in_w = in_w, t.in_h = in_h, t.out_w = output.width, t.out_h = output.height;
      t.color = color.pixelFormat, t.depth = depth.pixelFormat, t.motion = motion.pixelFormat;
      t.ui = ui.pixelFormat, t.output = output.pixelFormat;
      fresh = true;
    }
    id<MTLCommandBuffer> cb = (__bridge id<MTLCommandBuffer>)list->beginExternalEncoding();
    if (!cb) return false;
    id<MTLFXFrameInterpolatorBase> s = t.scaler;
    s.colorTexture = color;
    s.prevColorTexture = prev;
    s.depthTexture = depth;
    s.motionTexture = motion;
    s.uiTexture = ui;
    s.uiTextureComposited = YES;  // the finished frame: MetalFX takes the HUD out of it against colorTexture
    s.outputTexture = output;
    s.motionVectorScaleX = 1.0f;
    s.motionVectorScaleY = 1.0f;
    s.jitterOffsetX = in.jitter_x;
    s.jitterOffsetY = in.jitter_y;
    s.deltaTime = in.delta_time;
    s.nearPlane = in.near_plane;
    s.farPlane = in.far_plane;
    s.fieldOfView = in.fov_degrees;
    s.aspectRatio = in.aspect;
    s.depthReversed = in.depth_reversed;
#ifdef GTAV_FX27
    if (@available(macOS 27.0, iOS 27.0, *)) {
      s.contentWidth = in_w;
      s.contentHeight = in_h;
      // Two identities mean no camera data. Do not reuse the last valid
      // transform when the guest omits its inverse view during a cut.
      simd_float4x4 view = matrix_identity_float4x4, projection = matrix_identity_float4x4;
      if (in.has_matrices) {
        std::memcpy(&view, in.world_to_view, sizeof(view));
        std::memcpy(&projection, in.view_to_clip, sizeof(projection));
      }
      s.worldToViewMatrix = view;
      s.viewToClipMatrix = projection;
    }
#endif
    s.shouldResetHistory = in.reset || fresh;
#ifdef GTAV_METAL4_FX
    if (@available(macOS 26.0, *)) {
      if (t.metal4) return Metal4::Encode(cb, (id<MTL4FXFrameInterpolator>)s, {color, prev, ui, depth, motion, output});
    }
#endif
    [(id<MTLFXFrameInterpolator>)s encodeToCommandBuffer:cb];
    return true;
  }
  t.unsupported = true;
#else
  (void)list;
  (void)in;
#endif
  return false;
}

}  // namespace gtav::native::metalfx
