// gtav - frame-rate limit (--gtav_fps_limit).
//
// The game paces itself in sub_827B5878: while less than N/60 s (N = the int at 0x8391D9D4,
// 2 on the 360) passed since the last frame (timebase), it sleeps. N <= 0 skips the wait.
// --gtav_fps_limit=30 (default) leaves the game's limiter alone; any other value sets N = 0
// and, unless 0 (uncapped), paces frames here to that rate instead. The game itself is not
// the only limit: with the emulated GPU's vblank at 60 Hz (--vsync=true) other waits still
// tie it to the display, so uncapped play also wants --vsync=false.

#include "script/script.h"
#ifdef __APPLE__
#include "native/renderer.h"
#endif

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/input/mnk/mnk_input_driver.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <iterator>
#include <cstring>
#include <cstdint>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#include <timeapi.h>
#endif

REXCVAR_DEFINE_INT32(gtav_fps_limit, 30, "GTAV",
                     "Frame-rate limit: 30 = the game's own limiter, 0 = uncapped, other = that rate");
REXCVAR_DEFINE_BOOL(gtav_vehicle_30fps, true, "GTAV",
                    "In vehicles, use an adaptive cap away from the 60 FPS band where handling runs too fast "
                    "(issue #12). A lower global cap still applies.");
REXCVAR_DEFINE_INT32(gtav_vehicle_fps, 72, "GTAV",
                     "Frame rate in vehicles when gtav_vehicle_30fps is on: 30 = the game's own limiter (the Xbox). "
                     "Any rate the sleep limiter holds, away from ~60, drives like 30 (drive tests 11-21: 29-55 and "
                     "65-120 fps match; ~60 is ~50% faster, unlimited ~8%). 72: half a 144 Hz display, held on a base M5");
REXCVAR_DEFINE_INT32(gtav_vehicle_fps_low, 48, "GTAV",
                     "Vehicles: the steady rate used while the game cannot hold gtav_vehicle_fps (never the "
                     "~60 fps band where the handling runs ~50% fast; 48 = a third of 144 Hz)");
REXCVAR_DEFINE_INT32(gtav_fps_catchup, 1, "GTAV",
                     "Frame-rate limit: frames the game may run early to get back on schedule after a long one "
                     "(keeps the display's queued frame; 0: none)");
REXCVAR_DEFINE_BOOL(gtav_audio_unsync, true, "GTAV",
                    "Above 30 fps: stop the audio update waiting for the next 16 ms audio frame "
                    "(otherwise the game cannot exceed 62.5 fps)");
REXCVAR_DEFINE_BOOL(gtav_clock_carry, true, "GTAV",
                    "Above 30 fps: keep the fraction of a millisecond the game clocks drop every frame "
                    "(they ran slow, and stopped in slow motion: Mission Failed never moved on)");
REXCVAR_DEFINE_BOOL(gtav_no_power_throttling, true, "GTAV",
                    "Windows: opt out of power throttling (EcoQoS / efficiency cores, ignored timer "
                    "resolution) while the window is hidden, minimized or in the background");

namespace {

constexpr uint32_t kFrameIntervalVblanks = 0x8391D9D4;  // N: frame time in 1/60 s units
// The audio update (sub_831D8A68, run by the thread in sub_82488170 that the main loop waits on
// every frame) polls up to 1 s for the audio engine's next frame (768 samples at 48 kHz = 16 ms);
// the main loop therefore never exceeds 62.5 fps. When that poll times out the game sets this
// byte and stops waiting from then on: its own no-audio-sync fallback, set here instead.
constexpr uint32_t kAudioSyncTimedOut = 0x83D0D4CD;

void Store32(uint8_t* base, uint32_t addr, int32_t value) {
  uint8_t* p = base + addr;
  p[0] = uint8_t(uint32_t(value) >> 24), p[1] = uint8_t(value >> 16), p[2] = uint8_t(value >> 8);
  p[3] = uint8_t(value);
}

#ifdef _WIN32
// Windows rounds every host sleep (this limiter's and the guest's) up to the 15.6 ms system tick
// unless the process asks for 1 ms; at 60 fps that alone costs whole frames.
const bool g_timer_resolution = [] { return timeBeginPeriod(1) == TIMERR_NOERROR; }();

// Windows 11 power throttling: a process whose windows are hidden or minimized (or just not in
// front) may get EcoQoS (efficiency cores on hybrid CPUs, lower clocks) and has its timer
// resolution request ignored, so every guest sleep rounds up to 15.6 ms again. Opt out of both
// (--gtav_no_power_throttling; checked every frame so an A/B can flip it in one run).
void ApplyPowerThrottling() {
  static int applied = -1;
  int off = REXCVAR_GET(gtav_no_power_throttling) ? 1 : 0;
  if (off == applied) return;
  applied = off;
  PROCESS_POWER_THROTTLING_STATE state = {};
  state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
  state.ControlMask =
      off ? PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION : 0;
  state.StateMask = 0;  // with ControlMask 0: the system decides again
  SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
}
#else
void ApplyPowerThrottling() {}
#endif

// Vehicles: gtav_vehicle_fps while the game holds it, else gtav_vehicle_fps_low. Each frame's work
// (from the end of the previous frame's wait to this call) is measured: when most of the last
// second's frames could not have made the higher rate, the lower one for at least 3 s; back up
// when the work fits it with room to spare (a rate the game keeps missing sits near 60 fps, where
// the handling runs fast, and paces unevenly).
std::chrono::steady_clock::time_point g_work_start{};
double g_work_ms[64] = {};
uint32_t g_work_n = 0;
bool g_vehicle_low = false;
std::chrono::steady_clock::time_point g_low_since{};
int32_t VehicleRate() {
  const int32_t high = REXCVAR_GET(gtav_vehicle_fps), low = REXCVAR_GET(gtav_vehicle_fps_low);
  if (high <= 0 || low <= 0 || low >= high) return high;
  const uint32_t n = std::min<uint32_t>(g_work_n, 64);
  if (n < 32) return g_vehicle_low ? low : high;
  uint32_t over = 0, roomy = 0;
  const double high_ms = 1000.0 / high;
  for (uint32_t i = 0; i < n; i++) over += g_work_ms[i] > high_ms * 0.97, roomy += g_work_ms[i] < high_ms * 0.8;
  const auto now = std::chrono::steady_clock::now();
  if (!g_vehicle_low && over > n / 4) g_vehicle_low = true, g_low_since = now;
  else if (g_vehicle_low && roomy > n * 9 / 10 && now - g_low_since > std::chrono::seconds(3)) g_vehicle_low = false;
  return g_vehicle_low ? low : high;
}

// fwTimer::Update keeps eight clocks (GET_GAME_TIMER's among them), each {+0 time ms, +4 frame
// count, +8 previous time, +12 step s, +16 step ms, +20 1/step}, and advances a clock's time by
// -fctiwz(step * -1000.0f): the fraction of a millisecond is dropped every frame. At the 360's 30 fps
// that is small; uncapped every clock runs slow (144 fps: 6.94 ms frames count 6, ~13%) and in slow
// motion, where a scaled step is under 1 ms, the clocks stop. Mission Failed slows time and waits on
// the game timer, so above 30 fps it never moved on (WASTED was the script timers' version, #21,
// script_timer_fix.cpp). Each clock the update advanced (frame count +1, time + the truncated step)
// gets its dropped fraction carried and added back once it reaches a whole millisecond.
constexpr uint32_t kClockBase = 0x83DE0000;
constexpr uint32_t kClocks[] = {kClockBase - 9408, kClockBase - 9296, kClockBase - 9268, kClockBase - 9240,
                                kClockBase - 9212, kClockBase - 9184, kClockBase - 9124, kClockBase - 9092};
constexpr uint32_t kClockMinusMs = 0x8201CD20;  // float -1000.0, the factor the update truncates
constexpr size_t kNumClocks = std::size(kClocks);
uint32_t Load32(const uint8_t* base, uint32_t a) { uint32_t v; std::memcpy(&v, base + a, 4); return __builtin_bswap32(v); }
float LoadF32(const uint8_t* base, uint32_t a) { return std::bit_cast<float>(Load32(base, a)); }
float g_clock_carry[kNumClocks] = {};
uint32_t g_carried_ms = 0;  // added to the game timer since the last LogClockRate line

struct ClockSnapshot {
  uint32_t time[kNumClocks], frames[kNumClocks];
};
ClockSnapshot SnapshotClocks(const uint8_t* base) {
  ClockSnapshot s;
  for (size_t i = 0; i < kNumClocks; i++) s.time[i] = Load32(base, kClocks[i]), s.frames[i] = Load32(base, kClocks[i] + 4);
  return s;
}
// Every 3000 updates: how far the game clock (GET_GAME_TIMER's) moved against real time, and how
// much of that the carry added. At time scale 1 the two should match; without the carry the clock
// lagged by the dropped fractions.
void LogClockRate(const uint8_t* base) {
  using clock = std::chrono::steady_clock;
  static uint32_t updates = 0, game_start = 0;
  static clock::time_point real_start;
  const uint32_t game = Load32(base, kClockBase - 9240);
  if (updates++ == 0) {
    game_start = game, real_start = clock::now(), g_carried_ms = 0;
    return;
  }
  if (updates < 3000) return;
  const double real_ms = std::chrono::duration<double, std::milli>(clock::now() - real_start).count();
  REXLOG_INFO("[clock] game timer +{} ms in {:.0f} ms real over {} frames ({} ms carried)", game - game_start, real_ms,
              updates - 1, g_carried_ms);
  updates = 0;
  g_carried_ms = 0;
}
void CarryClocks(uint8_t* base, const ClockSnapshot& before) {
  static const bool factor_ok = [&] {  // the build this was read from
    const bool ok = LoadF32(base, kClockMinusMs) == -1000.0f;
    if (!ok) REXLOG_WARN("[clock] carry off: the factor at {:08X} is not -1000", kClockMinusMs);
    return ok;
  }();
  if (!factor_ok) return;
  LogClockRate(base);
  for (size_t i = 0; i < kNumClocks; i++) {
    const uint32_t a = kClocks[i];
    const uint32_t time = Load32(base, a);
    // The game's product in single precision, so the carry is exactly what fctiwz dropped.
    const float ms = -(LoadF32(base, a + 12) * -1000.0f);
    if (Load32(base, a + 4) != before.frames[i] + 1 || !(ms > 0.0f && ms < 1000.0f) ||
        time - before.time[i] != uint32_t(std::trunc(ms))) {
      g_clock_carry[i] = 0.0f;  // not advanced normally this frame (paused, reset): start over
      continue;
    }
    float& carry = g_clock_carry[i];
    carry += ms - std::trunc(ms);
    if (carry >= 1.0f) {
      const uint32_t extra = uint32_t(carry);
      carry -= float(extra);
      Store32(base, a, int32_t(time + extra));
      if (a == kClockBase - 9240) g_carried_ms += extra;
    }
  }
}

}  // namespace

namespace gtav {
void RadarZoomFrame(uint8_t* base);
}

REX_EXTERN(__imp__sub_827B5878);
REX_HOOK_RAW(sub_827B5878) {
  gtav::script::NoteFrame();
  {  // (the frame's work: since the end of the last frame's wait)
    const auto now = std::chrono::steady_clock::now();
    if (g_work_start.time_since_epoch().count())
      g_work_ms[g_work_n++ % 64] = std::chrono::duration<double, std::milli>(now - g_work_start).count();
  }
  struct WorkMark {
    ~WorkMark() { g_work_start = std::chrono::steady_clock::now(); }
  } work_mark;
  ApplyPowerThrottling();
  gtav::RadarZoomFrame(base);
  int32_t limit = REXCVAR_GET(gtav_fps_limit);
#ifdef __APPLE__
  // Two presents consume one simulation step. Bound the guest's rate to
  // the display budget, but keep the game's own timebase wait at 30 Hz.
  // Sleeping after sub_827B5878 adds variation to the camera timestep even
  // when Metal presents every frame on the correct refresh.
  const int32_t source = gtav::native::fsr_source_rate.load(std::memory_order_relaxed);
  if (source > 0) limit = limit > 0 ? std::min(limit, source) : source;
#endif
  if (REXCVAR_GET(gtav_vehicle_30fps)) {
    // The player's context comes from the game (pc_controls.cpp, also without keyboard/mouse).
    using C = rex::input::mnk::InputContext;
    switch (rex::input::mnk::GetGameplayContext()) {
      case C::kCar: case C::kBike: case C::kBicycle: case C::kBoat: case C::kAircraft: case C::kSub:
        {
          const int32_t target = VehicleRate();
          limit = limit > 0 && target > 0 ? std::min(limit, target) : target;
          if (limit <= 0 || (limit >= 56 && limit <= 64)) limit = 30;
        }
        break;
      default: break;
    }
  }
  if (limit == 30) {
    Store32(base, kFrameIntervalVblanks, 2);  // the 360's value (also after a switch from another limit)
    __imp__sub_827B5878(ctx, base);
    return;
  }
  Store32(base, kFrameIntervalVblanks, 0);
  if (REXCVAR_GET(gtav_audio_unsync)) base[kAudioSyncTimedOut] = 1;
  __imp__sub_827B5878(ctx, base);
  if (limit <= 0) return;
  using clock = std::chrono::steady_clock;
  static clock::time_point next = clock::now();
  auto period = std::chrono::nanoseconds(1000000000 / limit);
  auto now = clock::now();
  if (next > now) std::this_thread::sleep_until(next);
  const auto catchup = period * std::clamp(REXCVAR_GET(gtav_fps_catchup), 0, 3);
  next = std::max(next + period, clock::now() - catchup);
}

REX_EXTERN(__imp__sub_8352BEC8);
REX_HOOK_RAW(sub_8352BEC8) {
  if (!REXCVAR_GET(gtav_clock_carry)) {
    __imp__sub_8352BEC8(ctx, base);
    return;
  }
  const ClockSnapshot before = SnapshotClocks(base);
  __imp__sub_8352BEC8(ctx, base);
  CarryClocks(base, before);
}
