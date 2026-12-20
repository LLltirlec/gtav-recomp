// Direct FSR4Mac 4.1.x integration for our ordered Metal command stream.
#include "metalfx.h"
#include "paths.h"
#include <rex/logging.h>

#if GTAV_HAVE_FSR4 && defined(__arm64__)
#include "metal4.h"
#include <fsr411_runtime.h>
#include <atomic>

namespace gtav::native::metalfx {
namespace {
std::filesystem::path FindAssets() {
  const char* home = std::getenv("HOME");
  auto support = home ? std::filesystem::path(home) / "Library/Application Support/GTAV Recomp/fsr4" : ExeDir() / "fsr4";
  for (const auto& root : {ExeDir() / "fsr4", support,
                           std::filesystem::path("/Applications/FSR4Mac.app/Contents/Resources/NativeRuntime")}) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(root / "build/runtime-msl-v1", ec) &&
        std::filesystem::is_regular_file(root / "src/fsr41x/shaders/fsr411_helpers.metal", ec))
      return root;
  }
  return {};
}
const auto& Assets() {
  static const auto root = FindAssets();
  return root;
}
struct Session {
  id<MTLDevice> device;
  fsr411::Runtime runtime;
  fsr411::View view;
  int lastMode = -1;
  explicit Session(id<MTLDevice> gpu)
      : device(gpu), runtime(gpu, Assets().string(), (Assets() / "build").string()) {}
};
std::unique_ptr<Session> session;
std::atomic<bool> failed{false};
}  // namespace

const char* Fsr4Issue() {
  if (@available(macOS 26.0, *)) {
    if (Assets().empty()) return "Install FSR4Mac models in ~/Library/Application Support/GTAV Recomp/fsr4 and restart.";
    if (failed) return "FSR 4 failed to encode. See gtav.log. Change preset to retry.";
    return nullptr;
  }
  return "FSR 4 requires macOS 26 or newer.";
}

void ReleaseFsr4() {
  session.reset();
  failed = false;
}

bool Fsr4Scale(plume::RenderCommandList* list, const TemporalInputs& in, bool lite, bool ultra) {
  if (Fsr4Issue()) return false;
  @autoreleasepool {
    fsr411::Frame f;
    f.color = (__bridge id<MTLTexture>)in.color->getNativeHandle();
    f.depth = (__bridge id<MTLTexture>)in.depth->getNativeHandle();
    f.motion = (__bridge id<MTLTexture>)in.motion->getNativeHandle();
    f.output = (__bridge id<MTLTexture>)in.output->getNativeHandle();
    auto surface = [](id<MTLTexture> tex) {
      return Fsr4InputSurface{uint32_t(tex.width), uint32_t(tex.height), 0, 0};
    };
    auto& d = f.input;
    d.rw = in.color_width;
    d.rh = in.color_height;
    d.uw = uint32_t(f.output.width);
    d.uh = uint32_t(f.output.height);
    d.geometry = {surface(f.color), surface(f.depth), surface(f.motion), surface(f.output), d.rw, d.rh};
    d.jitterX = in.jitter_x;
    d.jitterY = in.jitter_y;
    d.mvScaleX = d.mvScaleY = d.preExposure = 1.f;
    d.depthReversed = in.depth_reversed;
    d.autoExposure = 1;
    d.reset = in.reset || !session || session->device != f.color.device;
    fsr411::Options options;
    options.allowCompile = false;  // packaged graphs only, no command-line tools
    options.modelLite = lite;
    options.rcas = in.sharpness > 0;
    options.sharpness = in.sharpness;
    options.profile = lite ? fsr411::Profile::Int8Lite : fsr411::Profile::ExactFast;
    options.ultraPerformance = ultra;
    options.pixelFix = lite;  // wider filter when Lite rejects history
    std::string error;
    @try {
      if (!session || session->device != f.color.device)
        session = std::make_unique<Session>(f.color.device);
      auto cb = (__bridge id<MTLCommandBuffer>)list->beginExternalEncoding();
      if (!cb) return false;
      bool encoded = false;
#ifdef GTAV_METAL4_FX
      if (@available(macOS 26.0, *)) {
        if (Metal4::Get(f.color.device).compiler) {
          encoded = Metal4::Submit(cb, {f.color, f.depth, f.motion, f.output}, [&](id<MTL4CommandBuffer> work) {
            return session->runtime.encode(work, session->view, f, options, error);
          });
          if (encoded && session->lastMode < 0) REXLOG_INFO("[fsr4] Metal 4 argument tables and residency");
        }
      }
#endif
      if (!encoded) encoded = session->runtime.encode(cb, session->view, f, options, error);
      if (encoded) {
        auto& view = session->view;
        const int mode = (lite ? 1 : 0) + (ultra ? 2 : 0);
        if (mode != session->lastMode || view.encodes % 600 == 0)
          REXLOG_INFO("[fsr4] {} {} {}x{} -> {}x{}, encoded {}, neural runs {}",
                      lite ? "4.1.2 Lite" : "4.1.1 Full", view.backendLabel,
                      d.rw, d.rh, d.uw, d.uh, view.encodes, view.neuralRuns);
        session->lastMode = mode;
        return true;
      }
    } @catch (NSException* exception) {
      error = exception.reason.UTF8String ?: "Metal exception";
    }
    REXLOG_WARN("[fsr4] {}. Falling back to FSR 2", error);
    failed = true;
    return false;
  }
}
}  // namespace gtav::native::metalfx
#else
namespace gtav::native::metalfx {
const char* Fsr4Issue() { return "FSR 4 requires an Apple Silicon build with FSR4Mac and macOS SDK 26+."; }
bool Fsr4Scale(plume::RenderCommandList*, const TemporalInputs&, bool, bool) { return false; }
void ReleaseFsr4() {}
}
#endif
