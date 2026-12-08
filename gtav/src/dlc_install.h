// gtav - installs Xbox 360 DLC packages dropped into the dlc folder (dlc_install.cpp).
#pragma once

#include <filesystem>

namespace gtav::dlc {

// Installs every GTA V marketplace package (LIVE/PIRS/CON, title 545408A7, content type 2) found
// in the dlc folder (--gtav_dlc_dir, default <user_data_root>/../dlc), unless it is installed
// already: unpacked into <user>/0000000000000000/545408A7/00000002/<file name>/ plus its .header,
// as the console's marketplace does. Other files are skipped. Call before the game starts.
void InstallDroppedPackages(const std::filesystem::path& user_data_root);

}  // namespace gtav::dlc
