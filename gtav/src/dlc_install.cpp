// gtav - installs Xbox 360 DLC packages dropped into the dlc folder (see dlc_install.h).
//
// The game finds DLC the way it does on the console: XContent enumerates marketplace content
// (type 2) under the user data root, and the SDK's ContentManager mounts each unpacked package.
// ContentManager::InstallContent does the unpacking; this only picks the packages and calls it.
#include "dlc_install.h"

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/filesystem/devices/stfs_container_device.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xam/content_manager.h>

#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

REXCVAR_DEFINE_STRING(gtav_dlc_dir, "", "GTAV",
                      "Folder of Xbox 360 DLC packages to install on start (default: dlc next to the "
                      "user data folder)");

namespace gtav::dlc {
namespace {

constexpr uint32_t kTitleId = 0x545408A7;
constexpr uint32_t kMarketplaceContent = 0x00000002;

uint32_t Be32(const unsigned char* p) {
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

// True for an STFS package of this game's marketplace content (the header fields at 0x344 and
// 0x360). Anything else in the folder (the disc install packages, a title update, other games'
// DLC, readme files) is left alone.
bool IsGameDlc(const std::filesystem::path& path, std::string* why) {
  std::ifstream f(path, std::ios::binary);  // the path type, so Windows' non-ASCII folders work
  if (!f) {
    *why = "can't be opened";
    return false;
  }
  unsigned char h[0x364] = {};
  f.read(reinterpret_cast<char*>(h), sizeof(h));
  const size_t n = size_t(f.gcount());
  if (n < sizeof(h) || (std::memcmp(h, "LIVE", 4) && std::memcmp(h, "PIRS", 4) &&
                        std::memcmp(h, "CON ", 4))) {
    *why = "not an Xbox 360 package";
    return false;
  }
  if (Be32(h + 0x360) != kTitleId) {
    *why = fmt::format("a package for another game (title {:08X})", Be32(h + 0x360));
    return false;
  }
  if (Be32(h + 0x344) != kMarketplaceContent) {
    *why = fmt::format("not DLC (content type {:08X})", Be32(h + 0x344));
    return false;
  }
  return true;
}

// The SDK extracts entry paths relative to the installed package directory. Only accept paths
// composed of real entries below that directory.
bool HasSafeEntries(const std::filesystem::path& package) {
  rex::filesystem::StfsContainerDevice device("", package);
  if (!device.Initialize()) return false;
  auto* root = device.ResolvePath("");
  if (!root) return false;
  std::vector<rex::filesystem::Entry*> entries;
  for (const auto& child : root->children()) entries.push_back(child.get());
  while (!entries.empty()) {
    auto* entry = entries.back();
    entries.pop_back();
    std::string path(entry->path());
    for (char& ch : path)
      if (ch == '\\') ch = '/';
    if (path.empty() || path.front() == '/' || path.find(':') != std::string::npos) return false;
    std::string_view remaining(path);
    while (!remaining.empty()) {
      const size_t end = remaining.find('/');
      const auto component = remaining.substr(0, end);
      if (component.empty() || component == "." || component == "..") return false;
      if (end == std::string_view::npos) break;
      remaining.remove_prefix(end + 1);
    }
    for (const auto& child : entry->children()) entries.push_back(child.get());
  }
  return true;
}

}  // namespace

void InstallDroppedPackages(const std::filesystem::path& user_data_root) {
  namespace fs = std::filesystem;
  auto* ks = rex::system::kernel_state();
  if (!ks || !ks->content_manager() || user_data_root.empty()) return;
  const fs::path dir = REXCVAR_GET(gtav_dlc_dir).empty() ? user_data_root.parent_path() / "dlc"
                                                         : fs::path(REXCVAR_GET(gtav_dlc_dir));
  std::error_code ec;
  if (!fs::is_directory(dir, ec)) {
    // Made empty so players can see where packages go; fine if it can't be (read-only data).
    if (REXCVAR_GET(gtav_dlc_dir).empty()) fs::create_directories(dir, ec);
    return;
  }
  const fs::path installed = user_data_root / "0000000000000000" / fmt::format("{:08X}", kTitleId) /
                             fmt::format("{:08X}", kMarketplaceContent);
  const fs::path headers = user_data_root / "0000000000000000" / fmt::format("{:08X}", kTitleId) /
                           "Headers" / fmt::format("{:08X}", kMarketplaceContent);
  int added = 0, failed = 0;
  // Recursive, so the console's folder layout (545408A7/00000002/<packages>) can be dropped whole.
  for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
       !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
    std::error_code file_error;
    if (!fs::is_regular_file(it->symlink_status(file_error))) continue;
    const fs::path& pkg = it->path();
    const auto utf8 = pkg.filename().u8string();
    const std::string name(utf8.begin(), utf8.end());
    // XCONTENT_DATA stores at most 42 bytes. Avoid ambiguous or truncated package names.
    if (name.size() > 42 || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") !=
                                std::string::npos) {
      REXLOG_WARN("[dlc] skipped {}: unsupported package filename", name);
      continue;
    }
    std::string why;
    if (!IsGameDlc(pkg, &why)) {
      REXLOG_INFO("[dlc] skipped {}: {}", name, why);
      continue;
    }
    const fs::path package_dir = installed / name;
    const fs::path package_header = headers / (name + ".header");
    const auto package_status = fs::symlink_status(package_dir, file_error);
    const auto header_status = fs::symlink_status(package_header, file_error);
    if (fs::is_directory(package_status) && fs::is_regular_file(header_status)) continue;
    if (fs::exists(package_status) || fs::exists(header_status)) {
      REXLOG_WARN("[dlc] skipped {}: an incomplete install already exists", name);
      continue;
    }
    if (!HasSafeEntries(pkg)) {
      REXLOG_WARN("[dlc] skipped {}: the package contents could not be validated", name);
      continue;
    }
    REXLOG_INFO("[dlc] installing {}", name);
    const auto result = ks->content_manager()->InstallContent(pkg);
    if (result == 0) {
      ++added;
      REXLOG_INFO("[dlc] installed {}", name);
    } else {
      ++failed;
      // A half-unpacked package would be mounted as if it were whole: remove it so the next start
      // tries again.
      fs::remove_all(package_dir, file_error);
      fs::remove(package_header, file_error);
      REXLOG_ERROR("[dlc] couldn't install {} (error {:08X})", name, uint32_t(result));
    }
  }
  if (added || failed) REXLOG_INFO("[dlc] {} package(s) installed, {} failed", added, failed);
}

}  // namespace gtav::dlc
