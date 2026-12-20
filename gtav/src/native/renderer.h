// gtav - native renderer front end (Plume, Vulkan first).
//
// --gtav_native=off|shadow. In shadow mode the D3D hooks keep calling through, so the emulated
// renderer still drives the game window; the native renderer replays each guest frame into a
// second window for side-by-side comparison. Guest threads only record into a frame packet;
// a dedicated render thread owns every Plume object.

#pragma once

#include <cstdint>
#ifdef __APPLE__
#include <atomic>
#endif

namespace gtav::native {

#ifdef __APPLE__
// Source cadence for the guest limiter. Zero while interpolation is inactive.
inline std::atomic<int32_t> fsr_source_rate{0};
#endif

// True when the native renderer is enabled (any mode other than off).
bool Active();

// Widescreen (--gtav_widescreen): the aspect ratio the game was given at start (its 16:9 constant
// patched to the screen's), which the picture then fills; 16/9 when off.
float WidescreenAspect();
void SetWidescreenAspect(float aspect);

struct FramePacket;

// Hands a finished guest frame to the render thread (never blocks; drops frames when behind).
void Submit(FramePacket&& frame);
// Guest Swap of frame_index (before its PM4 swap packet is written): the command processor's
// matching swap waits until the renderer recorded that frame (--gtav_native=on).
void NoteGuestSwap(uint64_t frame_index);

// An emptied packet whose buffers kept their capacity (a fresh one when none was returned yet):
// the capture side reuses packets instead of regrowing a multi-MB arena every frame.
FramePacket TakeSpare();

// Capture bundle (controller L3 + R3, a four-finger tap, ` on a keyboard): logs/capture/<frame>/
// with the frame as shown (the window's whole picture, in SDR), the
// game's frame, info.txt (camera, sizes, settings), the replay of the frames before and
// a frame dump of the next one.
void RequestCapture();

}  // namespace gtav::native
