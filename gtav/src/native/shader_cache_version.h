#pragma once

#include <string>

namespace gtav::native {

inline constexpr char kSpirvCacheSuffix[] = "_coissue_carrays";

inline std::string SpirvCacheStem(const std::string& name) { return name + kSpirvCacheSuffix; }

// Precompiled-only deployments can still use their existing shader sets.
template <typename TryStem>
bool FindSpirvCacheStem(const std::string& name, bool allow_legacy, TryStem try_stem) {
  if (try_stem(SpirvCacheStem(name))) return true;
  if (!allow_legacy) return false;
  if (try_stem(name + "_coissue")) return true;
  if (name.starts_with("ps_") && !name.ends_with("_tiles2") && !name.ends_with("_tiles3") && try_stem(name + "_alu256")) return true;
  return try_stem(name);
}

}  // namespace gtav::native
