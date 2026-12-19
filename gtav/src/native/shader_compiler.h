// gtav - background compiler for shaders without precompiled SPIR-V (see shader_compiler.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "shader_cache_version.h"

namespace gtav::native {
// The tile classification variant's suffix (shader_compiler.cpp kVariants, backend.cpp
// TileOverride). Android's adds a third edit (#94), so it has a name of its own: made again over an
// existing "_tiles2".
#ifdef __ANDROID__
inline constexpr const char* kTileVariantSuffix = "_tiles3";
#else
inline constexpr const char* kTileVariantSuffix = "_tiles2";
#endif



// Called for every shader the game creates; queues the ones without SPIR-V.
void OnShaderCreated(const uint8_t* container, size_t size, uint64_t hash, bool pixel);

// Bumped whenever a new SPIR-V file landed: cached misses should be looked up again.
uint64_t CompileGeneration();

// The background compiler found or wrote <name>.spv (no disk access).
bool ShaderOnDisk(const std::string& name);

// Render thread: <name> (e.g. "ps_<HASH>") was created by the game but its SPIR-V is still being
// made: move it to the front of the queue and wait for it (up to timeout_ms). True once the .spv is
// on disk; false at once for shaders the compiler never saw or that failed.
// A first launch compiles every shader while the game boots; skipping draws then lost the ones the
// game makes only once (lighting stayed black for the whole session: issues #4, #10).
bool WaitForShader(const std::string& name, int timeout_ms);

// Shaders queued or compiling (the first-launch status line).
uint32_t PendingShaders();

// For the settings menu and bug reports.
struct ShaderStats {
  uint32_t created = 0;            // shaders the game created this run
  uint32_t ready = 0;              // of those, with SPIR-V (found on disk or compiled)
  uint32_t compiled_this_run = 0;  // translated on this machine during this run
  uint32_t pending = 0;            // queued or compiling now
  bool can_compile = false;        // shader tools present (desktop); phones only save them for the PC
  std::vector<std::string> failed;            // translation failed (draws using them are skipped)
  std::vector<std::string> missing_at_draw;   // drawn this run without SPIR-V
};
ShaderStats GetShaderStats();
// Renderer: a draw needed this shader and had no SPIR-V.
void NoteMissingAtDraw(const std::string& name);

}  // namespace gtav::native
