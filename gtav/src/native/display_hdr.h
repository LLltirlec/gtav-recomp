// gtav - Auto HDR on Apple screens (display_hdr.mm): EDR availability, and
// how far above SDR white the screen can go right now.
#pragma once

namespace gtav::native::display_hdr {

#ifdef __APPLE__
bool ConfigureLayer(void* layer_ptr, bool hdr);

// Called on the window thread, before creating the swap chain.
bool Supported();

// The screen's EDR headroom (its brightest value with SDR white at 1.0; 1.0 on an SDR screen or at
// full brightness on some). Cheap: a value the main thread refreshes twice a second.
float Headroom();

// The main screen's width over its height (macOS; widescreen's aspect ratio).
float MainScreenAspect();
#else
inline bool Supported() { return false; }
inline float Headroom() { return 1.0f; }
inline float MainScreenAspect() { return 16.0f / 9.0f; }
#endif

}  // namespace gtav::native::display_hdr
