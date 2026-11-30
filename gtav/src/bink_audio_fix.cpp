#include <rex/hook.h>
#include <rex/cvar.h>
#include <rex/logging.h>

#include <atomic>
#include <chrono>
#include <cstdint>

REXCVAR_DEFINE_BOOL(gtav_bink_audio_fix, true, "Audio", "Restore native spatial Bink audio routing");

REX_EXTERN(__imp__sub_822A25D8);
REX_EXTERN(__imp__sub_82F5BDC8);
REX_EXTERN(__imp__sub_822BD260);
REX_EXTERN(__imp__sub_831240E0);
REX_EXTERN(__imp__sub_8312FDA8);
REX_EXTERN(__imp__sub_82EE8C78);

namespace {

using Clock = std::chrono::steady_clock;
constexpr uint32_t kMovieState = 0x839F6490;
constexpr uint32_t kMovieType = 0x839F6498;
constexpr uint32_t kMovieObject = 0x839F64A4;
constexpr uint32_t kMovieResource = 0x839F5008;
constexpr uint32_t kHandoverRequest = 0x839F64A3;
constexpr uint32_t kAudioBackend = 0x83D04410;
constexpr uint32_t kAudioInitialized = 0x83CB3455;
constexpr uint32_t kSpatialRouting = 0x83CB3454;
constexpr uint32_t kCallbackGetter = 0x83E56014;
constexpr uint32_t kOpenCallback = 0x83E56018;
constexpr uint32_t kActiveStreams = 0x83E5601C;
constexpr uint32_t kResourceKeys = 0x83CB4654;
constexpr uint32_t kTVChannel = 0x83BED500;
constexpr uint32_t kTVFrontend = 0x83BED4C7;
constexpr uint32_t kTVEntity = 0x83BF5D5C;
constexpr uint32_t kTVOff = 0xFFFFFFFF;

std::atomic_flag busy = ATOMIC_FLAG_INIT;
struct Guard {
  bool held = !busy.test_and_set(std::memory_order_acquire);
  ~Guard() { if (held) busy.clear(std::memory_order_release); }
};

struct Logo {
  uint32_t object = 0;
  uint32_t resource = 0;
  uint32_t handle = 0;
  Clock::time_point idle_since{};
  Clock::time_point stop_requested_at{};
  bool stop_requested = false;
  bool cleanup_requested = false;
};
Logo logo;
bool attempted = false;
struct TVPause {
  bool active = false;
  Clock::time_point candidate_since{};
  Clock::time_point paused_at{};
  bool tried = false;
};
TVPause tv;

uint32_t Read32(const uint8_t* base, uint32_t addr) {
  const auto* p = base + addr;
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

void Write32(uint8_t* base, uint32_t addr, uint32_t value) {
  auto* p = base + addr;
  p[0] = uint8_t(value >> 24);
  p[1] = uint8_t(value >> 16);
  p[2] = uint8_t(value >> 8);
  p[3] = uint8_t(value);
}

bool Heap(uint32_t address) {
  return address >= 0xC0000000 && address < 0xE0000000 && !(address & 3);
}

bool DirectBackend(const uint8_t* base) {
  if (base[kSpatialRouting] || base[kAudioInitialized] != 1 ||
      !Read32(base, kAudioBackend) || Read32(base, kCallbackGetter) != 0x838A9A30 ||
      Read32(base, kOpenCallback) != 0x838A98C0) return false;
  for (uint32_t i = 0; i < 4; ++i)
    if (Read32(base, kResourceKeys + i * 16)) return false;
  return true;
}

bool CanHandover(const uint8_t* base) {
  return DirectBackend(base) && base[kHandoverRequest] == 1 &&
      !Read32(base, kMovieState) && !Read32(base, kMovieObject) &&
      !Read32(base, kMovieResource) && !Read32(base, kActiveStreams);
}

bool ValidStack(const PPCContext& ctx) {
  return ctx.r1.u32 >= 0x1000 && !(ctx.r1.u32 & 15);
}

void CallOriginal(void (*fn)(PPCContext&, uint8_t*), PPCContext& ctx, uint8_t* base,
                  uint32_t r3, uint32_t r4) {
  PPCContext saved = ctx;
  ctx.r1.u64 = uint64_t(ctx.r1.u32) - 0x70;
  ctx.r3.u64 = r3;
  ctx.r4.u64 = r4;
  fn(ctx, base);
  ctx = saved;
}

void TryHandover(PPCContext& ctx, uint8_t* base) {
  if (attempted || !CanHandover(base)) return;
  attempted = true;
  PPCContext saved = ctx;
  ctx.r1.u64 = uint64_t(ctx.r1.u32) - 0x70;
  __imp__sub_8312FDA8(ctx, base);
  ctx = saved;
  if (base[kSpatialRouting] == 1 && base[kAudioInitialized] == 1 &&
      Read32(base, kCallbackGetter) == 0x83128738 &&
      Read32(base, kOpenCallback) == 0x83128568) {
    base[kHandoverRequest] = 0;
    REXLOG_INFO("[bink audio] native spatial backend selected");
  } else {
    if (Read32(base, kCallbackGetter) == 0x838A9A30 &&
        Read32(base, kOpenCallback) == 0x838A98C0) base[kSpatialRouting] = 0;
    REXLOG_WARN("[bink audio] native backend handover did not validate");
  }
}

bool AbandonedLogo(const uint8_t* base) {
  if (!logo.object || logo.cleanup_requested) return false;
  if (Read32(base, kMovieObject) != logo.object ||
      Read32(base, kMovieResource) != logo.resource) {
    logo = {};
    return false;
  }
  const uint32_t type = Read32(base, kMovieType);
  if (!DirectBackend(base) || base[kHandoverRequest] || Read32(base, kMovieState) ||
      (type != 1 && type != 3) || base[logo.object + 0x83] != 1 ||
      base[logo.object + 0x86] != 0) {
    logo.idle_since = {};
    return false;
  }
  const uint32_t handle = Read32(base, logo.object);
  if (!Heap(handle) || (logo.handle && handle != logo.handle)) {
    logo = {};
    return false;
  }
  logo.handle = handle;
  const uint8_t playing = base[logo.object + 0x85];
  if (playing > 1) {
    logo.idle_since = {};
    return false;
  }
  if (logo.idle_since == Clock::time_point{}) logo.idle_since = Clock::now();
  return true;
}

void SuspendTV(uint8_t* base) {
  if (tv.tried) return;
  const uint32_t channel = Read32(base, kTVChannel);
  const uint32_t streams = Read32(base, kActiveStreams);
  const bool abandoned = AbandonedLogo(base);
  const bool pending = DirectBackend(base) && base[kHandoverRequest] == 1 &&
      !Read32(base, kMovieState) && !Read32(base, kMovieObject) && !Read32(base, kMovieResource);
  if ((!abandoned && !pending) || channel > 2 || base[kTVFrontend] ||
      !Read32(base, kTVEntity) || streams > 3) {
    tv.candidate_since = {};
    return;
  }
  const auto now = Clock::now();
  if (tv.candidate_since == Clock::time_point{}) tv.candidate_since = now;
  if (now - tv.candidate_since < std::chrono::seconds(8)) return;
  tv.tried = true;
  tv.active = true;
  tv.paused_at = Clock::now();
  REXLOG_INFO("[bink audio v6] suspended TV channel {} for native handover", channel);
}

void RecoverLogo(PPCContext& ctx, uint8_t* base) {
  if (!AbandonedLogo(base) || Read32(base, kActiveStreams) != 1 ||
      Read32(base, kTVChannel) != kTVOff) return;
  const uint32_t type = Read32(base, kMovieType);
  const auto now = Clock::now();
  if (now - logo.idle_since < std::chrono::seconds(8)) return;
  const uint8_t playing = base[logo.object + 0x85];
  if (playing == 1 && !logo.stop_requested) {
    logo.stop_requested = true;
    CallOriginal(__imp__sub_831240E0, ctx, base, logo.object, 0);
    logo.stop_requested_at = Clock::now();
    REXLOG_INFO("[bink audio v6] native startup movie stop returned (type {})", type);
  } else if (playing == 0) {
    if (logo.stop_requested && now - logo.stop_requested_at < std::chrono::milliseconds(500)) return;
    logo.cleanup_requested = true;
    if (type == 1) Write32(base, kMovieType, 3);
    CallOriginal(__imp__sub_822BD260, ctx, base, 0, 0xFFFFFFFF);
    if (type == 1) {
      if (Read32(base, kMovieType) == 3) {
        Write32(base, kMovieType, type);
      } else {
        REXLOG_WARN("[bink audio v6] movie type changed during native cleanup; not restoring stale value");
      }
    }
    REXLOG_INFO("[bink audio v6] native startup movie cleanup returned: state={} object={:#x} resource={:#x} request={} streams={}",
                Read32(base, kMovieState), Read32(base, kMovieObject), Read32(base, kMovieResource),
                unsigned(base[kHandoverRequest]), Read32(base, kActiveStreams));
  }
}

void UpdateAudio(PPCContext& ctx, uint8_t* base) {
  if (!ValidStack(ctx) || !REXCVAR_GET(gtav_bink_audio_fix)) return;
  Guard guard;
  if (guard.held) TryHandover(ctx, base);
}

void UpdateTV(PPCContext& ctx, uint8_t* base) {
  if (!ValidStack(ctx)) {
    __imp__sub_82F5BDC8(ctx, base);
    return;
  }
  Guard guard;
  if (!guard.held) {
    __imp__sub_82F5BDC8(ctx, base);
    return;
  }
  const bool enabled = REXCVAR_GET(gtav_bink_audio_fix);
  if (enabled && !attempted) TryHandover(ctx, base);
  if (tv.active && (!enabled || attempted || base[kSpatialRouting] == 1 ||
                    Clock::now() - tv.paused_at >= std::chrono::seconds(20))) {
    tv.active = false;
    const uint32_t channel = Read32(base, kTVChannel);
    if (channel <= 2 && !base[kTVFrontend] && Read32(base, kTVEntity))
      CallOriginal(__imp__sub_82EE8C78, ctx, base, channel, 0);
    REXLOG_INFO("[bink audio v6] released TV suspension (spatial={})", unsigned(base[kSpatialRouting]));
  }
  if (enabled && !attempted && !base[kSpatialRouting]) SuspendTV(base);
  const uint32_t channel = Read32(base, kTVChannel);
  if (tv.active && channel != kTVOff &&
      (channel > 2 || base[kTVFrontend] || !Read32(base, kTVEntity))) {
    tv.active = false;
    REXLOG_WARN("[bink audio v6] TV suspension cancelled: channel or attachment changed");
  }
  const bool mask = tv.active && channel != kTVOff;
  if (mask) CallOriginal(__imp__sub_82EE8C78, ctx, base, kTVOff, 0);
  if (enabled && !attempted) RecoverLogo(ctx, base);
  __imp__sub_82F5BDC8(ctx, base);
  if (mask && Read32(base, kTVChannel) == kTVOff) Write32(base, kTVChannel, channel);
}

}

REX_HOOK_RAW(sub_822BD260) {
  const bool opening = (ctx.r3.u32 & 0xFF) != 0;
  const bool startup = opening && uint32_t(ctx.lr) == 0x822F2D3C;
  __imp__sub_822BD260(ctx, base);
  if (!REXCVAR_GET(gtav_bink_audio_fix)) return;
  Guard guard;
  if (!guard.held || attempted) return;
  if (startup && DirectBackend(base)) {
    const uint32_t object = Read32(base, kMovieObject);
    const uint32_t resource = Read32(base, kMovieResource);
    logo = {};
    if (Heap(object) && Heap(resource)) {
      logo.object = object;
      logo.resource = resource;
      const uint32_t handle = Read32(base, object);
      if (Heap(handle)) logo.handle = handle;
      REXLOG_INFO("[bink audio v6] captured startup movie object={:#x}", object);
    }
  } else if (opening || !Read32(base, kMovieObject)) {
    logo = {};
  }
}

REX_HOOK_RAW(sub_822A25D8) {
  __imp__sub_822A25D8(ctx, base);
  UpdateAudio(ctx, base);
}

REX_HOOK_RAW(sub_82F5BDC8) {
  UpdateTV(ctx, base);
}
