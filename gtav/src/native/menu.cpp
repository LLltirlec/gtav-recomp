#include "menu.h"
#include "metal_shaders.h"
#include "metalfx.h"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#include "touch_controls.h"
#include "controls.h"
#include "../bug_report.h"
#include "shader_compiler.h"

#include "paths.h"

#include <imgui.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/system/achievement_manager.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

#if defined(__ANDROID__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
#define GTAV_MENU_PHONE 1
#else
#define GTAV_MENU_PHONE 0
#endif

namespace gtav::native::menu {

namespace {

struct Input {
  enum Type { kMove, kButton, kWheel, kKey } type;
  float x = 0, y = 0;
  int code = 0;
  bool down = false;
};

std::mutex g_input_mutex;
std::vector<Input> g_input;
enum class Panel { kClosed, kSettings, kGuide };
std::atomic<Panel> g_panel{Panel::kClosed};
bool g_reset_input = false;  // guarded by g_input_mutex
bool g_controls_open = false;
std::mutex g_notice_mutex;
std::string g_notice;
std::chrono::steady_clock::time_point g_notice_until{};
double g_notice_seconds = 0;  // counted from the first frame that shows it (boots take a while)
std::string g_last_report;
std::deque<std::string> g_achievement_notices;
std::string g_achievement_notice;
std::chrono::steady_clock::time_point g_achievement_until{};
std::mutex g_profile_mutex;
rex::system::AchievementManager* g_achievements = nullptr;
std::string g_profile;

ImGuiContext* g_context = nullptr;
bool g_font_uploaded = false;
float g_scale = 1.0f;

// Every setting the menu shows, by cvar name. Saved to gtav_settings.ini as name=value.
constexpr const char* kSettings[] = {
#if defined(__APPLE__)
    "gtav_native_api",
#endif
    "gtav_widescreen_aspect",
    "gtav_fps_limit",
    "gtav_native_metalfx_aa",
    "gtav_native_metalfx_framegen",
    "gtav_native_fsr_framegen",
    "gtav_native_cmaa2",
    "gtav_native_fsr2_cmaa2",
    "gtav_native_tv_look",
    "gtav_widescreen",
    "gtav_native_upscaler",
    "gtav_native_fsr_sharpness",
    "gtav_native_fsr_scene_sharpness",
    "gtav_big_reticle",
    "gtav_native_hdr",
    "gtav_native_hdr_peak",
    "gtav_vehicle_30fps",
    "gtav_native_vsync",
    "gtav_native_fps",
    "gtav_native_tile_penumbra_all",
    "gtav_native_async_pipelines",
    "gpu_skip_rendering_lag_ms",
    "gtav_native_exact_cache",
    "gtav_native_texture_recheck_frames",
    "gtav_touch_controls",
    "gtav_touch_scale",
    "gtav_native_record_workers",
    "gtav_native_render_scale",
#if GTAV_MENU_PHONE || defined(__APPLE__)
    "gtav_native_cube_every",
#endif
#if !GTAV_MENU_PHONE
    "gtav_fullscreen",
    "gtav_native_texture_budget_mb",
    "mnk_mouse",
    "mnk_sensitivity",
    "audio_force_stereo",
#endif
    "user_language",
};

std::filesystem::path SettingsPath() { return ExeDir() / "gtav_settings.ini"; }

// Written into gtav_settings.ini; a file from an older version gets that version's corrections
// once when it is loaded (LoadSettings).
constexpr int kSettingsVersion = 3;

void SaveSettings() {
  std::ofstream out(SettingsPath());
  out << "# GTA V native renderer settings (Esc menu). name=value, applied over the command line.\n";
  out << "settings_version=" << kSettingsVersion << '\n';
  for (const char* name : kSettings) out << name << '=' << rex::cvar::GetFlagByName(name) << '\n';
}

bool GetBool(const char* name) { return rex::cvar::GetFlagByName(name) == "true"; }
void SetBool(const char* name, bool value) { rex::cvar::SetFlagByName(name, value ? "true" : "false"); }

// Presets: the two ends of the trade-off. "Best image" draws everything exactly as soon as it
// appears (new pipelines are built on the spot, a short hitch the first time an effect shows up)
// with the per-pixel sun shadows; "Max performance" keeps the frame moving (new effects are
// skipped for a frame or two while they compile), lets the game skip shadow work per tile and
// lets the emulated GPU trail the game less.
// How far the emulated GPU trails the game's kicks (ms): 6 is the tested value (foliage stopped
// flickering while driving); 2 flickered. 4 is ~10% faster on Windows (88 -> 98 fps running
// around, 10-29) and no worse than 6 in a headless flicker-catch A/B; not yet checked driving.
constexpr const char* kSafeGpuLag = "6";
constexpr const char* kFastGpuLag = "4";

void ApplyPreset(bool best) {
#if GTAV_MENU_PHONE
  // Phones: the per-pixel sun tiles cost no measurable fps (same-run A/B on an Adreno 730), and
  // without them the game's per-tile shortcut shows gray 16x16 blocks at object edges. (The
  // iPhone took the desktop branch until 11-27: "Max performance" turned them off there.)
  SetBool("gtav_native_tile_penumbra_all", true);
#else
  SetBool("gtav_native_tile_penumbra_all", best);
#endif
#if GTAV_MENU_PHONE
  // Phones compile a new pipeline in ~150 ms: in the foreground that was a hitch per new object.
  SetBool("gtav_native_async_pipelines", true);
#else
  SetBool("gtav_native_async_pipelines", !best);
#endif
#if defined(__APPLE__) && TARGET_OS_IPHONE
  // iPhone 13 mini, 11-27, same-run A/B standing: 6 | 4 ms = 21.8 | 22.3 fps, b ahead in 1 of 3
  // report lines. Nothing to gain there, so the tested value stays in both presets.
  rex::cvar::SetFlagByName("gpu_skip_rendering_lag_ms", kSafeGpuLag);
#else
  rex::cvar::SetFlagByName("gpu_skip_rendering_lag_ms", best ? kSafeGpuLag : kFastGpuLag);
#endif
#if GTAV_MENU_PHONE
  // Phones: "Best image" is also the steady one, locked at 30 fps with vsync (sustained play heats
  // the phone less and throttles later); "Max performance" runs uncapped.
  rex::cvar::SetFlagByName("gtav_fps_limit", best ? "30" : "0");
  SetBool("gtav_native_vsync", best);
#else
  if (!best) {
    rex::cvar::SetFlagByName("gtav_fps_limit", "0");
    SetBool("gtav_native_vsync", false);
  }
#endif
  SaveSettings();
}

#if !GTAV_MENU_PHONE
// "Low-end PC" (#98, #136: 4-core laptops with 8 GB shared with integrated graphics): "Max
// performance", then 960x540 for the GPU (from the next start), 30 fps like the Xbox (the game's
// threads get through each frame with time to spare instead of fighting for the cores) and a
// smaller texture cache (less memory to page out).
void ApplyLowEndPreset() {
  ApplyPreset(false);
  rex::cvar::SetFlagByName("gtav_native_render_scale", "0.750000");
  rex::cvar::SetFlagByName("gtav_fps_limit", "30");
  rex::cvar::SetFlagByName("gtav_native_texture_budget_mb", "384");
  SaveSettings();
}
#endif

void EnsureContext(uint32_t h) {
  if (g_context) return;
  IMGUI_CHECKVERSION();
  ImGuiContext* previous = ImGui::GetCurrentContext();
  g_context = ImGui::CreateContext();
  ImGui::SetCurrentContext(g_context);
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.LogFilename = nullptr;
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
  g_scale = std::max(1.0f, float(h) / 720.0f);
#if defined(__APPLE__) && TARGET_OS_IPHONE
  g_scale *= 1.6f;  // a 5.4-inch screen driven by fingers: larger text and controls
#endif
  ImFontConfig font;
  font.SizePixels = 15.0f * g_scale;
  io.Fonts->AddFontDefault(&font);
#if defined(__APPLE__) && TARGET_OS_OSX
  // The built-in font only covers Latin. XDBF achievement strings can be Cyrillic.
  for (const char* path : {"/System/Library/Fonts/Supplemental/Arial.ttf",
                           "/System/Library/Fonts/Helvetica.ttc"}) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) continue;
    ImFontConfig fallback;
    fallback.MergeMode = true;
    if (io.Fonts->AddFontFromFileTTF(path, font.SizePixels, &fallback,
                                     io.Fonts->GetGlyphRangesCyrillic()))
      break;
  }
#endif
  ImGui::StyleColorsDark();
  ImGuiStyle& style = ImGui::GetStyle();
  style.WindowRounding = 6.0f;
  style.FrameRounding = 4.0f;
  style.ScaleAllSizes(g_scale);
  if (previous) ImGui::SetCurrentContext(previous);
}

void Push(const Input& in) {
  std::lock_guard lock(g_input_mutex);
  if (IsOpen() && g_input.size() < 1024) g_input.push_back(in);
}

void TogglePanel(Panel requested) {
  std::lock_guard lock(g_input_mutex);
  const Panel current = g_panel.load();
  const bool close = current == requested ||
                     (requested == Panel::kSettings && current == Panel::kGuide);
  g_panel = close ? Panel::kClosed : requested;
  g_input.clear();
  g_reset_input = true;
}

void ClosePanel(Panel expected) {
  std::lock_guard lock(g_input_mutex);
  if (!g_panel.compare_exchange_strong(expected, Panel::kClosed)) return;
  g_input.clear();
  g_reset_input = true;
}

ImGuiKey ToImGui(Key key) {
  switch (key) {
    case Key::kUp: return ImGuiKey_UpArrow;
    case Key::kDown: return ImGuiKey_DownArrow;
    case Key::kLeft: return ImGuiKey_LeftArrow;
    case Key::kRight: return ImGuiKey_RightArrow;
    case Key::kEnter: return ImGuiKey_Enter;
    case Key::kSpace: return ImGuiKey_Space;
    case Key::kTab: return ImGuiKey_Tab;
  }
  return ImGuiKey_None;
}

void DrawAchievements(bool guide) {
  std::lock_guard lock(g_profile_mutex);
  if (!g_achievements) {
    ImGui::TextDisabled("Local profile is loading.");
    return;
  }
  if (!guide) ImGui::Text("Local profile: %s", g_profile.c_str());
  const auto entries = g_achievements->ListAchievements();
  if (entries.empty()) {
    ImGui::TextDisabled("No achievements found in the installed title.");
    return;
  }
  std::vector<bool> earned;
  size_t earned_count = 0;
  uint64_t gamerscore = 0;
  for (const auto& entry : entries) {
    earned.push_back(g_achievements->IsUnlocked(entry.id));
    earned_count += earned.back();
    if (earned.back()) gamerscore += entry.gamerscore;
  }
  if (guide) {
    char progress[64];
    std::snprintf(progress, sizeof(progress), "%zu / %zu", earned_count, entries.size());
    ImGui::Text("Achievements     •     %llu G", static_cast<unsigned long long>(gamerscore));
    ImGui::ProgressBar(float(earned_count) / float(entries.size()), ImVec2(-1, 19.0f * g_scale),
                       progress);
    ImGui::Spacing();
  } else {
    ImGui::Text("%zu / %zu unlocked", earned_count, entries.size());
  }
  for (bool show_earned : {true, false}) {
    const char* heading = show_earned ? "Unlocked" : "Locked";
    const auto flags = guide ? ImGuiTreeNodeFlags_Framed | ImGuiTreeNodeFlags_DefaultOpen : 0;
    if (!ImGui::TreeNodeEx(heading, flags, "%s  (%zu)", heading,
                          show_earned ? earned_count : entries.size() - earned_count))
      continue;
    if ((show_earned ? earned_count : entries.size() - earned_count) == 0)
      ImGui::TextDisabled(show_earned ? "No unlocked achievements yet." : "All achievements unlocked.");
    for (size_t i = 0; i < entries.size(); ++i) {
      if (earned[i] != show_earned) continue;
      const auto& entry = entries[i];
      if (guide) ImGui::Separator();
      ImGui::TextWrapped("%s  ·  %u G", entry.label.c_str(), entry.gamerscore);
      const auto& description = show_earned ? entry.description : entry.unachieved_description;
      if (!description.empty()) ImGui::TextWrapped("%s", description.c_str());
    }
    ImGui::TreePop();
  }
}

void BuildGuide(bool opening) {
  const ImVec2 display = ImGui::GetIO().DisplaySize;
  ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f),
                          ImGuiCond_Always, ImVec2(0.5f, 0.5f));
  ImGui::SetNextWindowSize(ImVec2(std::min(520.0f * g_scale, display.x * 0.94f),
                                std::min(550.0f * g_scale, display.y * 0.90f)));
  if (opening) ImGui::SetNextWindowFocus();
  ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), display, IM_COL32(0, 0, 0, 110));
  ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.95f, 0.96f, 0.95f, 0.98f));
  ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(1, 1, 1, 0.82f));
  ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.12f, 0.16f, 0.13f, 1));
  ImGui::PushStyleColor(ImGuiCol_TextDisabled, ImVec4(0.30f, 0.34f, 0.30f, 1));
  ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.86f, 0.90f, 0.85f, 1));
  ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(0.87f, 0.91f, 0.85f, 1));
  ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(0.79f, 0.89f, 0.73f, 1));
  ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(0.71f, 0.85f, 0.65f, 1));
  ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.87f, 0.90f, 0.87f, 1));
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.79f, 0.89f, 0.73f, 1));
  ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.71f, 0.85f, 0.65f, 1));
  ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0.24f, 0.49f, 0.12f, 1));
  ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImVec4(0.49f, 0.76f, 0.35f, 1));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 20.0f * g_scale);
  ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f * g_scale);
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f * g_scale);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f * g_scale, 16.0f * g_scale));
  if (ImGui::Begin("##ProfileGuide", nullptr,
                   ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                       ImGuiWindowFlags_NoSavedSettings)) {
    if (ImGui::SmallButton("Close")) ClosePanel(Panel::kGuide);
    ImGui::SameLine();
    ImGui::TextUnformatted("Profile & achievements");
    ImGui::Separator();
    ImGui::Spacing();
    {
      std::lock_guard lock(g_profile_mutex);
      if (!g_profile.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.24f, 0.49f, 0.12f, 1));
        ImGui::TextWrapped("%s", g_profile.c_str());
        ImGui::PopStyleColor();
      }
    }
    const float footer = ImGui::GetTextLineHeightWithSpacing();
    if (ImGui::BeginChild("Achievements", ImVec2(0, -footer), ImGuiChildFlags_Borders))
      DrawAchievements(true);
    ImGui::EndChild();
    ImGui::TextDisabled("D-pad  /  A or Cross  /  B or Circle");
  }
  ImGui::End();
  ImGui::PopStyleVar(4);
  ImGui::PopStyleColor(13);
}

void Build(uint32_t fps, double frame_ms, const FrameSizes& sizes) {
  bool open = true;
#if GTAV_MENU_PHONE
  // Phones: one sheet under the overlay's Menu button, as wide as the screen allows, two columns
  // of finger-sized rows with the rarely used groups folded away, and a Close button instead of
  // the title bar's 3 mm box. (At the desktop layout a checkbox was 2 mm across on a 6.4-inch
  // screen.) It does not move: a finger on its background is not a drag.
  const ImVec2 display = ImGui::GetIO().DisplaySize;
  const float top = touch::MenuButtonBottom(display.y) + display.y * 0.015f;
  ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, top), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
  ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f), ImVec2(display.x, display.y - top - 4.0f * g_scale));
  ImGui::SetNextWindowSize(ImVec2(std::min(display.x * 0.94f, 800.0f * g_scale), 0.0f), ImGuiCond_Always);
  const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                                 ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;
  if (!ImGui::Begin("Settings", &open, flags)) {
    ImGui::End();
    return;
  }
  {
    const float close_w = 110.0f * g_scale;
    ImGui::AlignTextToFramePadding();
    ImGui::Text("Settings      %u fps  (%.1f ms per frame)", fps, frame_ms);
    ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - close_w);  // left of the scroll bar, if any
    if (ImGui::Button("Close", ImVec2(close_w, 0.0f))) open = false;
  }
#else
  ImGui::SetNextWindowPos(ImVec2(40.0f * g_scale, 40.0f * g_scale), ImGuiCond_FirstUseEver);
  const auto display = ImGui::GetIO().DisplaySize;
  ImGui::SetNextWindowSizeConstraints(ImVec2(std::min(display.x, 480.f * g_scale), std::min(display.y, 300.f * g_scale)),
                                      display);
  ImGui::SetNextWindowSize(ImVec2(std::min(display.x * .94f, 600.f * g_scale),
                                  std::min(display.y * .88f, 590.f * g_scale)), ImGuiCond_FirstUseEver);
  if (!ImGui::Begin("Settings (F1 / Esc / B to close)", &open, ImGuiWindowFlags_NoCollapse)) {
    ImGui::End();
    return;
  }
  ImGui::Text("%u FPS shown   %.1f ms", fps, frame_ms);
  if (sizes.gameW && sizes.sceneW)
    ImGui::TextColored(ImVec4(.6f, .8f, 1.f, 1.f), "3D %ux%u   >   Game %ux%u   >   Display %ux%u", sizes.sceneW, sizes.sceneH,
                        sizes.gameW, sizes.gameH, sizes.displayW, sizes.displayH);
#endif
  ImGui::Separator();

  bool changed = false;
  auto check = [&](const char* label, const char* name, const char* help) {
    bool v = GetBool(name);
    if (ImGui::Checkbox(label, &v)) {
      SetBool(name, v);
      changed = true;
    }
    if (help && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", help);
  };
  // Desktop uses aligned labels and controls in two columns. Phones show the
  // label on its own line and the control as wide as its column, so the whole row is the target.
  std::string wide_id;
  auto wide = [&](const char* label, float width) {
#if GTAV_MENU_PHONE
    (void)width;
    ImGui::TextUnformatted(label);
    ImGui::SetNextItemWidth(-FLT_MIN);
    wide_id = std::string("##") + label;
#else
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(230.f * g_scale);
    ImGui::SetNextItemWidth(std::min(ImGui::GetContentRegionAvail().x, std::max(width, 300.f) * g_scale));
    wide_id = std::string("##") + label;
#endif
    return wide_id.c_str();
  };

  auto presets = [&] {
#if GTAV_MENU_PHONE
    // Two buttons as wide as the column: the presets are what a phone player changes most.
    const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
    if (ImGui::Button("Best image", ImVec2(half, 0.0f))) ApplyPreset(true);
    ImGui::SameLine();
    if (ImGui::Button("Max performance", ImVec2(half, 0.0f))) ApplyPreset(false);
#else
    ImGui::SeparatorText("Presets");
    if (ImGui::Button("Best image")) ApplyPreset(true);
    ImGui::SameLine();
    if (ImGui::Button("Max performance")) ApplyPreset(false);
    ImGui::SameLine();
    if (ImGui::Button("Low-end PC")) ApplyLowEndPreset();
#endif
  };
  auto frame_rate = [&] {
    int limit = std::atoi(rex::cvar::GetFlagByName("gtav_fps_limit").c_str());
    int choice = limit == 30 ? 0 : limit == 60 ? 1 : limit <= 0 ? 2 : 3;
    const char* limits[] = {"30 (the game's own limiter)", "60", "Uncapped", "Custom (command line)"};
    if (ImGui::Combo(wide("Game FPS limit", 260.0f), &choice, limits, choice == 3 ? 4 : 3) && choice < 3) {
      rex::cvar::SetFlagByName("gtav_fps_limit", choice == 0 ? "30" : choice == 1 ? "60" : "0");
      changed = true;
    }
  };
  // Anti-aliasing on top of the game's own FXAA: the 3D passes drawn at a multiple of the Xbox's
  // 1280x720 and scaled down to the screen (supersampling). Read at start: the targets are made at
  // that size.
  auto render_scale = [&](const char* label, const double* scales, const char* const* names, int n, float width) {
    static const double started = std::atof(rex::cvar::GetFlagByName("gtav_native_render_scale").c_str());
    const double now = std::atof(rex::cvar::GetFlagByName("gtav_native_render_scale").c_str());
    int choice = -1;
    for (int i = 0; i < n; i++)
      if (std::abs(now - scales[i]) < 0.01) choice = i;
    if (ImGui::Combo(wide(label, width), &choice, names, n)) {
      rex::cvar::SetFlagByName("gtav_native_render_scale", std::to_string(scales[choice]));
      changed = true;
    }
    if (ImGui::IsItemHovered())
      ImGui::SetTooltip("Target for 3D reconstruction and post-processing. The window can have a different size.\n"
                        "Restart the game to change this resolution.");
    if (std::abs(now - started) > 0.01)
      ImGui::TextColored(ImVec4(1, 0.8f, 0.3f, 1), "Restart the game to apply.");
  };
  // Scene resolution and reconstruction are independent of final display scaling.
  auto metalfx = [&] {
    if (!g_metal) {
#if defined(__APPLE__)
      ImGui::TextDisabled("Frame generation requires Metal. Select Metal under Renderer and restart.");
#endif
      return;
    }
    // [upscaler][quality] -> preset (Backend's kTaaScale)
    static constexpr int kPresets[][5] = {
        {0}, {10, 12, 13, 14, 11}, {1, 2, 3, 4, 9}, {8, 5, 6, 7, 15},
        {16, 17, 18, 19, 32}, {28, 29, 30, 31, 33}, {20, 21, 22, 23, 34}, {24, 25, 26, 27, 35}};
    static const char* kUpscalers[] = {
        "Off (the game's FXAA)", "Snapdragon GSR 2", "MetalFX Temporal", "MetalFX Spatial",
        "AMD FSR 2.3.4", "AMD FSR 3.1.6", "FSR 4.1.2 Lite", "FSR 4.1.1 Full"};
    static_assert(IM_ARRAYSIZE(kPresets) == IM_ARRAYSIZE(kUpscalers));
    static const char* kFsrQualities[] = {"Quality (67%)", "Balanced (59%)", "Performance (50%)", "Ultra Performance (33%)", "Native AA (100%)"};
    static const char* kQualities[] = {"Native AA (100%)", "Quality (81%)", "Balanced (63%)", "Performance (50%)",
                                       "Xbox 1280x720"};
    const int preset = std::clamp(std::atoi(rex::cvar::GetFlagByName("gtav_native_metalfx_aa").c_str()), 0, 35);
    int upscaler = 0, quality = 0;
    for (int u = 1; u < IM_ARRAYSIZE(kPresets); u++)
      for (int q = 0; q < 5; q++)
        if (kPresets[u][q] == preset) upscaler = u, quality = q;
    auto apply = [&] {
      rex::cvar::SetFlagByName("gtav_native_metalfx_aa", std::to_string(kPresets[upscaler][quality]));
      changed = true;
    };
    if (ImGui::Combo(wide("3D upscaler / AA", 260.0f), &upscaler, kUpscalers, IM_ARRAYSIZE(kUpscalers))) {
      quality = 0;
      apply();
    }
    if (ImGui::IsItemHovered())
      ImGui::SetTooltip("Reconstruct the 3D scene before the game draws its HUD.\n"
                        "Select MetalFX Temporal, FSR 2, FSR 3 or FSR 4 to enable frame generation.\n"
                        "Display scaling controls the final picture independently.");
    ImGui::BeginDisabled(upscaler == 0);
    if (ImGui::Combo(wide("3D input quality", 260.0f), &quality, upscaler >= 4 ? kFsrQualities : kQualities, 5)) apply();
    ImGui::EndDisabled();
    if (upscaler >= 4 && ImGui::IsItemHovered())
      ImGui::SetTooltip("FSR reconstructs the scene before HUD drawing. Lower internal resolutions can soften fine detail.");
    else if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      ImGui::SetTooltip("The share of the resolution the 3D scene is drawn at before the upscaler brings it to full\n"
                        "size. Native AA: full size, anti-aliasing only. Quality, Balanced, Performance: faster and\n"
                        "cooler, a little softer. Xbox 1280x720: the scene at the Xbox's own size, upscaled to the\n"
                        "resolution above.");
    if (upscaler >= 4) {
      int sharp = std::clamp(std::atoi(rex::cvar::GetFlagByName("gtav_native_fsr_scene_sharpness").c_str()), 0, 100);
      if (ImGui::SliderInt(wide("Scene sharpness", 260.f), &sharp, 0, 100, "%d%%")) {
        rex::cvar::SetFlagByName("gtav_native_fsr_scene_sharpness", std::to_string(sharp));
        changed = true;
      }
      if (ImGui::IsItemHovered()) ImGui::SetTooltip("AMD RCAS before the HUD. Set to 0 to turn it off.");
    }
    if (upscaler >= 6) {
      if (const char* reason = metalfx::Fsr4Issue())
        ImGui::TextWrapped("%s Using FSR 2 %s.", reason, kFsrQualities[quality == 3 ? 0 : quality]);
    }
    if (upscaler == 3 || upscaler == 4)
      check("CMAA2 anti-aliasing", upscaler == 4 ? "gtav_native_fsr2_cmaa2" : "gtav_native_cmaa2",
            "Extra edge smoothing before MetalFX Spatial or after FSR 2. The HUD stays sharp.");
  };
  auto generation = [&] {
    if (!g_metal) return;
    const int preset = std::atoi(rex::cvar::GetFlagByName("gtav_native_metalfx_aa").c_str());
    const char* issue = metalfx::FrameInterpolationIssue();
    const bool temporal = (preset >= 1 && preset <= 4) || preset == 9 || preset >= 16;
    int fg = !temporal ? 0 : GetBool("gtav_native_fsr_framegen") ? 1 :
             GetBool("gtav_native_metalfx_framegen") ? 2 : 0;
    const char* modes[] = {"Off", "AMD FSR Frame Generation", "Apple MetalFX"};
    if (ImGui::BeginCombo(wide("Frame generation", 260.0f), modes[fg])) {
      for (int i = 0; i < 3; ++i) {
        ImGui::BeginDisabled(i == 2 && issue);
        if (ImGui::Selectable(modes[i], fg == i)) {
          if (i && !temporal) {
            rex::cvar::SetFlagByName("gtav_native_metalfx_aa", i == 1 ? "28" : "1");
          }
          SetBool("gtav_native_metalfx_framegen", i == 2);
          SetBool("gtav_native_fsr_framegen", i == 1);
          changed = true;
        }
        ImGui::EndDisabled();
      }
      ImGui::EndCombo();
    }
    if (issue) ImGui::TextWrapped("MetalFX: %s", issue);
    if (!temporal) ImGui::TextDisabled("Enabling interpolation also selects a temporal upscaler.");
    else if (ImGui::IsItemHovered())
      ImGui::SetTooltip("Adds one frame between game frames. May increase latency.");
  };
#if defined(__APPLE__)
  static const bool hdr_started = GetBool("gtav_native_hdr");
  static const bool widescreen_started = GetBool("gtav_widescreen");
#endif
  auto renderer = [&] {
#if defined(__APPLE__)
    int api = rex::cvar::GetFlagByName("gtav_native_api") == "metal";
    static const char* apis[] = {"Vulkan (MoltenVK)", "Metal"};
    if (ImGui::Combo(wide("Renderer", 260.0f), &api, apis, 2)) {
      rex::cvar::SetFlagByName("gtav_native_api", api ? "metal" : "vulkan");
      changed = true;
    }
    if (bool(api) != g_metal)
      ImGui::TextColored(ImVec4(1, 0.8f, 0.3f, 1), "Restart the game to change renderer.");
    check("Widescreen", "gtav_widescreen",
          "The game drawn for your screen's shape: a wider view filling the screen, no bars, the HUD\n"
          "laid out for it. Off: the Xbox's 16:9 picture as it was. Takes effect the next time the game starts.");
    if (GetBool("gtav_widescreen") != widescreen_started)
      ImGui::TextColored(ImVec4(1, 0.8f, 0.3f, 1), "Restart the game to apply.");
#endif
  };
  auto output_filter = [&] {
    if (sizes.gameW && sizes.gameW >= sizes.displayW && sizes.gameH >= sizes.displayH) {
      ImGui::TextDisabled("Window matches or downsamples the game frame.");
      return;
    }
    static const char* filters[] = {"Bilinear", "Snapdragon GSR 1", "AMD FSR 1.0", "MetalFX Spatial"};
    const int scaler = std::atoi(rex::cvar::GetFlagByName("gtav_native_upscaler").c_str());
    int filter = scaler == 3 ? 2 : scaler == 2 || (g_metal && scaler == -1) ? 1 : g_metal && scaler == 1 ? 3 : 0;
    if (ImGui::Combo(wide("Window filter", 260.0f), &filter, filters, g_metal ? 4 : 3)) {
      static constexpr const char* values[] = {"0", "2", "3", "1"};
      rex::cvar::SetFlagByName("gtav_native_upscaler", values[filter]);
      changed = true;
    }
    if (ImGui::IsItemHovered())
      ImGui::SetTooltip("Scales the final picture including the HUD when the window is larger than the game frame.");
    if (filter == 2) {
      int sharp = std::clamp(std::atoi(rex::cvar::GetFlagByName("gtav_native_fsr_sharpness").c_str()), 0, 100);
      if (ImGui::SliderInt(wide("Window sharpness", 260.0f), &sharp, 0, 100, "%d%%")) {
        rex::cvar::SetFlagByName("gtav_native_fsr_sharpness", std::to_string(sharp));
        changed = true;
      }
      ImGui::TextDisabled("Set to 0 to turn off window sharpening.");
    }
  };
  auto picture = [&] {
    check("Xbox 360 TV Look", "gtav_native_tv_look",
          "The picture as the Xbox 360 showed it on a TV, which GTA V was made for: deep blacks and\n"
          "shadows, richer colour, a touch warmer. Off: the game's raw output, which looks washed out\n"
          "on computer and phone screens.");
#if defined(__APPLE__)
    check("Auto HDR", "gtav_native_hdr",
          "On HDR screens (iPhone, MacBook Pro / XDR displays): the sun, sky, lights and reflections\n"
          "shine brighter than white, up to what the screen can show; shadows and the HUD stay as they are.\n"
          "Takes effect the next time the game starts.");
    const bool hdr = GetBool("gtav_native_hdr");
    if (hdr != hdr_started) ImGui::TextColored(ImVec4(1, 0.8f, 0.3f, 1), "Restart the game to apply.");
    if (!hdr) return;
    float peak = float(std::atof(rex::cvar::GetFlagByName("gtav_native_hdr_peak").c_str()));
    if (ImGui::SliderFloat(wide("HDR highlight brightness", 200.0f), &peak, 1.5f, 16.0f, "%.1fx")) {
      rex::cvar::SetFlagByName("gtav_native_hdr_peak", std::to_string(peak));
      changed = true;
    }
    if (ImGui::IsItemHovered())
      ImGui::SetTooltip("Auto HDR: the brightest highlights, in multiples of the screen's normal white. The screen's\n"
                        "own limit at its current brightness also applies (lower brightness leaves more room).");
#endif
  };
#if GTAV_MENU_PHONE
  auto anti_aliasing = [&] {
    static const double kScales[] = {0.75, 1.0, 1.25, 1.5, 1.75, 2.0};
    static const char* kNames[] = {"Faster (960x540)", "Xbox (1280x720)", "Sharper (1600x900)", "Best (1920x1080)",
                                   "2240x1260", "2560x1440"};
    render_scale("Game resolution", kScales, kNames, 6, 260.0f);
  };
#endif
#if !GTAV_MENU_PHONE
  auto display_settings = [&] {
    check("Fullscreen", "gtav_fullscreen", "Fullscreen at the desktop resolution. Ctrl+Cmd+F, Cmd+Enter, Fn+F11 or Alt+Enter also\n"
          "toggle it. The picture fills a screen of any shape (widescreen, Picture menu).");
    static const double kScales[] = {0.75, 1.0, 1.25, 1.5, 2.0, 0.0};
    static const char* kNames[] = {"960x540 (faster)", "1280x720 (Xbox)", "1600x900", "1920x1080", "2560x1440",
                                   "Screen (the display's resolution)"};
    render_scale("Game resolution", kScales, kNames, 6, 260.0f);
  };
#endif
  auto pacing = [&] {
    check(GTAV_MENU_PHONE ? "30 fps in vehicles" : "Adaptive vehicle FPS (Xbox handling)", "gtav_vehicle_30fps",
          "Driving and flying can run too fast near 60 fps. Limit the vehicle frame rate to avoid this range.\n"
          "The game FPS limit still applies on foot.");
    check("VSync", "gtav_native_vsync", "Wait for the display refresh: no tearing, fps capped at the refresh rate.");
    if (!GTAV_MENU_PHONE) ImGui::SameLine(230.f * g_scale);
    check("FPS counter", "gtav_native_fps", "Frames per second in the top-left corner.");
  };
  auto accuracy = [&] {
    check("Per-pixel sun shadows", "gtav_native_tile_penumbra_all",
          "On: every screen tile computes sun shadows per pixel (no blocky shadows or car reflections).\n"
          "Off: the game's own per-tile shortcut, which goes blocky on this renderer (gray 16x16 blocks).");
    check("Compile new effects in the background", "gtav_native_async_pipelines",
          "On: no hitch when a new effect first appears; it is skipped for a frame or two instead.\n"
          "Off: it is drawn from its first frame, with a short hitch while it is built.");
    {
      bool fast = std::atoi(rex::cvar::GetFlagByName("gpu_skip_rendering_lag_ms").c_str()) < std::atoi(kSafeGpuLag);
      if (ImGui::Checkbox("Low GPU latency", &fast)) {
        rex::cvar::SetFlagByName("gpu_skip_rendering_lag_ms", fast ? kFastGpuLag : kSafeGpuLag);
        changed = true;
      }
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("On: the emulated GPU trails the game by 2 ms instead of 6 (about 20%% more fps).\n"
                          "Off: the tested setting; with On, watch foliage and distant meshes while driving.");
    }
#if GTAV_MENU_PHONE || defined(__APPLE__)
    {
      // --gtav_native_cube_every: the reflection cube (6 faces, ~345 draws a frame) redrawn every
      // second frame. S23 FE, heat-capped, same-run A/B: +2-5% fps, GPU -1.0 to -1.7 ms a frame.
      bool half = std::atoi(rex::cvar::GetFlagByName("gtav_native_cube_every").c_str()) >= 2;
      if (ImGui::Checkbox("Reflections every other frame", &half)) {
        rex::cvar::SetFlagByName("gtav_native_cube_every", half ? "2" : "1");
        changed = true;
      }
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("On: reflections on cars and wet roads update at half the frame rate.");
    }
#endif
    {
      // --gtav_native_record_workers (docs/HANDOFF_MT_RENDERER_2026-11-22.md). Live.
      int workers = std::atoi(rex::cvar::GetFlagByName("gtav_native_record_workers").c_str());
      workers = workers < 0 ? 0 : workers > 3 ? 3 : workers;
      const char* names[] = {"Off", "1", "2", "3"};
      if (ImGui::Combo(wide("Record threads (experimental)", 120.0f), &workers, names, 4)) {
        rex::cvar::SetFlagByName("gtav_native_record_workers", std::to_string(workers));
        changed = true;
      }
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Extra threads that turn each frame into GPU commands next to the renderer's own.\n"
                          "More fps where the renderer limits the frame rate (many draws, fast CPU);\n"
                          "none, or slightly less, where the game itself is the limit (phones).");
    }
  };
  auto textures = [&] {
    check("Exact texture checks", "gtav_native_exact_cache",
          "On: every texture is fully re-checked each frame: no stale gray blocks, but more CPU time.\n"
          "Off: large textures are spot-checked between full checks (faster).");
    int frames = std::atoi(rex::cvar::GetFlagByName("gtav_native_texture_recheck_frames").c_str());
    if (ImGui::SliderInt(wide("Full re-check every N frames", 200.0f), &frames, 1, 30)) {
      rex::cvar::SetFlagByName("gtav_native_texture_recheck_frames", std::to_string(frames));
      changed = true;
    }
    if (ImGui::IsItemHovered())
      ImGui::SetTooltip("Lower: textures the game streams in show up sooner (fewer gray blocks), more CPU.");
  };
  auto language = [&] {
    // The console language (XGetLanguage): the game's text and menus. Read when the game starts.
    static const char* kLanguages[] = {"English", "Japanese", "German", "French", "Spanish", "Italian", "Korean",
                                       "Chinese (Traditional)", "Portuguese", "Chinese (Simplified)", "Polish",
                                       "Russian"};
    static const int started = std::atoi(rex::cvar::GetFlagByName("user_language").c_str());
    const int now = std::atoi(rex::cvar::GetFlagByName("user_language").c_str());
    int choice = now >= 1 && now <= 12 ? now - 1 : 0;
    if (ImGui::Combo(wide("Language", 260.0f), &choice, kLanguages, 12)) {
      rex::cvar::SetFlagByName("user_language", std::to_string(choice + 1));
      changed = true;
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Text and menus (speech stays English). Applied at the next start.");
    if (now != started) ImGui::TextColored(ImVec4(1, 0.8f, 0.3f, 1), "Restart the game to apply the new language.");
  };
  auto shaders = [&] {
    // What the renderer has: shaders the game made, which have SPIR-V, which failed or are missing.
    static ShaderStats stats;
    static int refresh = 0;
    if (refresh-- <= 0) stats = GetShaderStats(), refresh = 30;
    const size_t bad = stats.failed.size() + stats.missing_at_draw.size();
    if (ImGui::CollapsingHeader(bad ? "Shaders (some missing)###shaders" : "Shaders###shaders")) {
      ImGui::Text("%u of %u game shaders ready", stats.ready, stats.created);
      if (stats.pending) ImGui::Text("%u being prepared now", stats.pending);
      ImGui::Text("%u translated on this computer this run", stats.compiled_this_run);
      if (!stats.can_compile)
        ImGui::TextWrapped("This device cannot translate shaders: missing ones are saved for the PC "
                           "(rebuild the phone package there).");
      auto list = [&](const char* title, const std::vector<std::string>& names, const char* help) {
        if (names.empty()) return;
        if (ImGui::TreeNode(title, "%s: %zu", title, names.size())) {
          ImGui::TextDisabled("%s", help);
          for (const auto& n : names) ImGui::BulletText("%s", n.c_str());
          ImGui::TreePop();
        }
      };
      list("Failed to translate", stats.failed, "Draws using these are skipped. Please send a bug report.");
      list("Drawn without a shader", stats.missing_at_draw,
           "The game drew with these before they were ready (or they failed): objects can be missing.");
      if (!bad) ImGui::TextDisabled("Nothing missing.");
    }
  };
  auto bug_report = [&] {
    // Phones: as wide as its column.
    if (ImGui::Button("Create bug report", ImVec2(GTAV_MENU_PHONE ? -FLT_MIN : 0.0f, 0.0f))) {
      g_last_report = gtav::bug_report::Create("settings menu");
      if (!g_last_report.empty()) gtav::bug_report::ShowInFolder(g_last_report);
    }
    if (ImGui::IsItemHovered())
      ImGui::SetTooltip("Zips the game log, crash info, your settings and system info into one file.\n"
                        "Attach it to an issue on github.com/andrewnakas/gtav-recomp/issues.");
    if (!g_last_report.empty()) ImGui::TextWrapped("Saved: %s", g_last_report.c_str());
  };

#if GTAV_MENU_PHONE
  ImGui::Columns(2, "phone", false);
  presets();
  frame_rate();
  renderer();
  anti_aliasing();
  metalfx();
  output_filter();
  generation();
  picture();
    check("Bigger crosshair", "gtav_big_reticle",
          "The weapon crosshair easier to see on a small screen: the Simple dot twice the size, the\n"
          "Complex crosshair's lines thicker, both pure white and fully opaque.");

  pacing();
  ImGui::NextColumn();
  check("Touch controls", "gtav_touch_controls", "The on-screen gamepad (hidden while a controller is connected).");
  {
    // --gtav_touch_scale: the on-screen gamepad's buttons and sticks. Live.
    float size = float(std::atof(rex::cvar::GetFlagByName("gtav_touch_scale").c_str()));
    if (ImGui::SliderFloat(wide("Touch button size", 200.0f), &size, 0.7f, 1.4f, "%.2f")) {
      rex::cvar::SetFlagByName("gtav_touch_scale", std::to_string(size));
      changed = true;
    }
  }
  language();
  bug_report();
  ImGui::Columns(1);
  ImGui::Separator();
  if (ImGui::CollapsingHeader("Advanced")) {
    accuracy();
    textures();
    shaders();
    ImGui::TextDisabled("Controller: RB + Back opens and closes this menu; D-pad + A to change, B to close.");
  }
  if (ImGui::CollapsingHeader("Local Xbox profile and achievements")) DrawAchievements(false);
#else
  if (ImGui::BeginTabBar("Settings tabs")) {
    if (ImGui::BeginTabItem("Graphics")) {
      ImGui::SeparatorText("Display");
      renderer();
      display_settings();
      output_filter();
      if (g_metal) ImGui::SeparatorText("3D scene");
      metalfx();
      ImGui::SeparatorText("Frame rate");
      frame_rate();
      generation();
      pacing();
      ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Advanced")) {
      presets();
      ImGui::SeparatorText("Color and lighting");
      picture();
      ImGui::SeparatorText("Rendering");
      accuracy();
      ImGui::SeparatorText("Textures");
      textures();
      ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Controls")) {
      ImGui::SeparatorText("Keyboard and mouse");
      if (ImGui::Button("Controls (keys, mouse, controller)...")) g_controls_open = true;
      check("Mouse look", "mnk_mouse",
            "The mouse turns the camera (right stick); the pointer is locked to the game window.\n"
            "F1 (this menu) releases it.");
      {
        float sens = float(std::atof(rex::cvar::GetFlagByName("mnk_sensitivity").c_str()));
        ImGui::SetNextItemWidth(200.0f * g_scale);
        if (ImGui::SliderFloat("Mouse sensitivity", &sens, 0.1f, 5.0f, "%.2f")) {
          rex::cvar::SetFlagByName("mnk_sensitivity", std::to_string(sens));
          changed = true;
        }
      }
      ImGui::TextDisabled("GTA V PC default keys: they switch with what you do (on foot, driving,\n"
                          "flying, parachute, pause menu). Mouse wheel / 1-9: weapons, F5-F7: characters.\n"
                          "F1 opens this menu, Esc is the game's pause.");
      ImGui::SeparatorText("Controller and touch");
      check("Touch controls", "gtav_touch_controls", "The on-screen gamepad (hidden while a controller is connected).");
      ImGui::TextDisabled("Controller: RB + Back opens/closes this menu; D-pad + A to change, B to close.");
      ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Game")) {
      ImGui::SeparatorText("Interface and sound");
      language();
      check("Bigger crosshair", "gtav_big_reticle",
              "The weapon crosshair easier to see on a small screen: the Simple dot twice the size, the\n"
              "Complex crosshair's lines thicker, both pure white and fully opaque.");
      check("Stereo mix", "audio_force_stereo",
            "On: the game's 5.1 mix is folded to stereo here (dialogue from the centre channel kept).\n"
            "Off: 5.1 goes to the device when it reports more than 2 channels (real surround systems).\n"
            "Takes effect the next time the game starts.");
      if (ImGui::CollapsingHeader("Local Xbox profile and achievements")) DrawAchievements(false);
      ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Diagnostics")) {
      shaders();
      ImGui::SeparatorText("Bug report");
      bug_report();
      ImGui::EndTabItem();
    }
    ImGui::EndTabBar();
  }
#endif
  if (changed) SaveSettings();
  ImGui::End();
#if !GTAV_MENU_PHONE
  if (g_controls_open) controls::DrawWindow(&g_controls_open, g_scale);
#endif
  if (!open) ClosePanel(Panel::kSettings);
}

}  // namespace

void OnEscape() { TogglePanel(Panel::kSettings); }
void OnGuide() { TogglePanel(Panel::kGuide); }
bool IsOpen() { return g_panel.load() != Panel::kClosed; }
bool IsGuideOpen() { return g_panel.load() == Panel::kGuide; }
void ToggleFullscreen() {
  SetBool("gtav_fullscreen", !GetBool("gtav_fullscreen"));
  if (!std::getenv("GTAV_IGNORE_SETTINGS")) SaveSettings();
}
void OnMouseMove(float x, float y) { Push({Input::kMove, x, y}); }
void OnMouseButton(int button, bool down) { Push({Input::kButton, 0, 0, button, down}); }
void OnMouseWheel(float dy) { Push({Input::kWheel, 0, dy}); }
void OnKey(Key key, bool down) { Push({Input::kKey, 0, 0, int(key), down}); }

void TestSet(const std::string& name, const std::string& value) {
  REXLOG_INFO("[native] menu test: {} = {}", name, value);
  rex::cvar::SetFlagByName(name, value);
  if (std::getenv("GTAV_IGNORE_SETTINGS")) return;  // benchmark runs leave gtav_settings.ini alone
  SaveSettings();
  REXLOG_INFO("[native] menu test: saved");
}

void LoadSettings() {
  // GTAV_IGNORE_SETTINGS=1: command-line settings only (benchmark runs).
  if (std::getenv("GTAV_IGNORE_SETTINGS")) return;
  std::ifstream in(SettingsPath());
  [[maybe_unused]] int version = 0;
  if (in) {
    std::string line;
    while (std::getline(in, line)) {
      if (line.empty() || line[0] == '#') continue;
      auto eq = line.find('=');
      if (eq == std::string::npos) continue;
      std::string name = line.substr(0, eq), value = line.substr(eq + 1);
      if (name == "settings_version") {
        version = std::atoi(value.c_str());
        continue;
      }
      if (std::find_if(std::begin(kSettings), std::end(kSettings), [&](const char* s) { return name == s; }) ==
          std::end(kSettings))
        continue;
      if (name == "gtav_native_api" &&
          (rex::cvar::GetFlagSource(name) == rex::cvar::Source::kCommandLine ||
           (value != "vulkan" && value != "metal"))) continue;
      if (rex::cvar::SetFlagByName(name, value)) REXLOG_INFO("[native] setting {} = {} (gtav_settings.ini)", name, value);
    }
#if defined(__APPLE__) && TARGET_OS_IPHONE
    // Version 2 (11-27): the iPhone's "Max performance" button used to turn the per-pixel sun
    // shadows off (the desktop branch of ApplyPreset); on this renderer that is the gray 16x16
    // blocks at object edges, flickering as the camera moves. Saved files from then get them back
    // once; the checkbox still turns them off for whoever wants that.
    if (version < 2 && !GetBool("gtav_native_tile_penumbra_all")) {
      SetBool("gtav_native_tile_penumbra_all", true);
      REXLOG_INFO("[native] settings from before version 2: per-pixel sun shadows turned back on");
    }
    // The same button set the emulated GPU's lag to 4 ms: no faster on the iPhone (ApplyPreset),
    // and 6 is the value the flicker tests were made with.
    if (version < 2 && rex::cvar::GetFlagByName("gpu_skip_rendering_lag_ms") == kFastGpuLag) {
      rex::cvar::SetFlagByName("gpu_skip_rendering_lag_ms", kSafeGpuLag);
      REXLOG_INFO("[native] settings from before version 2: GPU lag back to {} ms", kSafeGpuLag);
    }
    // Version 3 (12-05): Snapdragon GSR 2 is the phones' default upscaling (temporal anti-aliasing
    // for ~0.3 ms). Saved files without upscaling get it once, with GSR 1 to the screen.
    if (version < 3 && rex::cvar::GetFlagByName("gtav_native_metalfx_aa") == "0") {
      rex::cvar::SetFlagByName("gtav_native_metalfx_aa", "10");
      rex::cvar::SetFlagByName("gtav_native_upscaler", "2");
      REXLOG_INFO("[native] settings from before version 3: Snapdragon GSR 2 upscaling");
    }
    if (version < kSettingsVersion && in.eof()) {
      in.close();
      SaveSettings();
    }
#endif
  }
}

void SetNotice(const std::string& text, double seconds) {
  std::lock_guard lock(g_notice_mutex);
  g_notice = text;
  g_notice_seconds = seconds;
  g_notice_until = {};
}

void SetAchievementProfile(rex::system::AchievementManager* manager, std::string profile) {
  std::lock_guard lock(g_profile_mutex);
  g_achievements = manager;
  g_profile = std::move(profile);
}

void QueueAchievementNotice(std::string title, uint32_t gamerscore) {
  std::lock_guard lock(g_notice_mutex);
  g_achievement_notices.push_back("Achievement unlocked: " + title +
                                 "  (" + std::to_string(gamerscore) + " G)");
}

ImDrawData* Frame(uint32_t w, uint32_t h, uint32_t fps, double frame_ms, uint32_t pending_shaders, FrameSizes sizes) {
  const bool touch_overlay = touch::Visible();
  std::string notice, achievement_notice;
  {
    std::lock_guard lock(g_notice_mutex);
    const auto now = std::chrono::steady_clock::now();
    if (g_notice_seconds > 0) {
      g_notice_until = now + std::chrono::milliseconds(int64_t(g_notice_seconds * 1000));
      g_notice_seconds = 0;
      REXLOG_INFO("[native] on-screen notice shown: {}", g_notice);
    }
    if (now >= g_achievement_until && !g_achievement_notices.empty()) {
      g_achievement_notice = std::move(g_achievement_notices.front());
      g_achievement_notices.pop_front();
      g_achievement_until = now + std::chrono::seconds(4);
      REXLOG_INFO("[native] achievement notice shown: {}", g_achievement_notice);
    }
    if (now < g_notice_until) notice = g_notice;
    if (now < g_achievement_until) achievement_notice = g_achievement_notice;
  }
  if (!IsOpen() && !touch_overlay && !pending_shaders && notice.empty() && achievement_notice.empty())
    return nullptr;
  EnsureContext(h);
  ImGuiContext* previous = ImGui::GetCurrentContext();
  ImGui::SetCurrentContext(g_context);
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(float(w), float(h));
  io.DeltaTime = 1.0f / 60.0f;
  Panel panel;
  bool opening;
  {
    std::lock_guard lock(g_input_mutex);
    panel = g_panel.load();
    opening = g_reset_input;
    if (g_reset_input) {
      io.ClearEventsQueue();
      io.ClearInputKeys();
      g_reset_input = false;
    }
    for (const auto& in : g_input) {
      switch (in.type) {
        case Input::kMove: io.AddMousePosEvent(in.x, in.y); break;
        case Input::kButton: io.AddMouseButtonEvent(in.code, in.down); break;
        case Input::kWheel: io.AddMouseWheelEvent(0.0f, in.y); break;
        case Input::kKey: io.AddKeyEvent(ToImGui(Key(in.code)), in.down); break;
      }
    }
    g_input.clear();
  }
  if (!g_font_uploaded) {  // legacy atlas: the backend uploads it before the first draw
    unsigned char* pixels;
    int fw, fh;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &fw, &fh);
  }
  ImGui::NewFrame();
  if (panel == Panel::kSettings) Build(fps, frame_ms, sizes);
  if (panel == Panel::kGuide) BuildGuide(opening);
  if (touch_overlay) touch::Draw(ImGui::GetForegroundDrawList(), float(w), float(h));
  if (!notice.empty()) {
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const float pad = 10.0f * g_scale;
    const ImVec2 size = ImGui::CalcTextSize(notice.c_str());
    const ImVec2 at((float(w) - size.x) * 0.5f, float(h) - size.y - 6 * pad);
    dl->AddRectFilled(ImVec2(at.x - pad, at.y - pad), ImVec2(at.x + size.x + pad, at.y + size.y + pad),
                      IM_COL32(0, 0, 0, 200), 6.0f * g_scale);
    dl->AddText(at, IM_COL32(255, 220, 120, 255), notice.c_str());
  }
  if (!achievement_notice.empty()) {
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const float pad = 10.0f * g_scale;
    const float wrap_width = std::max(1.0f, std::min(float(w) - 4.0f * pad, 520.0f * g_scale));
    const ImVec2 size = ImGui::CalcTextSize(achievement_notice.c_str(), nullptr, false, wrap_width);
    const ImVec2 at((float(w) - size.x) * 0.5f, 6.0f * pad);
    dl->AddRectFilled(ImVec2(at.x - pad, at.y - pad), ImVec2(at.x + size.x + pad, at.y + size.y + pad),
                      IM_COL32(0, 0, 0, 220), 6.0f * g_scale);
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), at, IM_COL32(255, 220, 120, 255),
                achievement_notice.c_str(), nullptr, wrap_width);
  }
  if (pending_shaders) {
    // First launch: the game's shaders are translated on this machine while it boots; the picture
    // can stay dark until they are done. Later launches reuse them.
    char text[128];
    std::snprintf(text, sizeof(text), "Preparing shaders: %u left (first launch only)", pending_shaders);
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const ImVec2 size = ImGui::CalcTextSize(text);
    const float pad = 8.0f * g_scale;
    const ImVec2 at(float(w) - size.x - 3 * pad, 3 * pad);
    dl->AddRectFilled(ImVec2(at.x - pad, at.y - pad), ImVec2(at.x + size.x + pad, at.y + size.y + pad),
                      IM_COL32(0, 0, 0, 170), 4.0f * g_scale);
    dl->AddText(at, IM_COL32(255, 255, 255, 255), text);
  }
  ImGui::Render();
  ImDrawData* data = ImGui::GetDrawData();
  if (previous && previous != g_context) ImGui::SetCurrentContext(previous);
  return data;
}

bool TakeFontAtlas(const uint8_t** pixels, int* width, int* height) {
  if (g_font_uploaded || !g_context) return false;
  ImGuiContext* previous = ImGui::GetCurrentContext();
  ImGui::SetCurrentContext(g_context);
  unsigned char* p;
  ImGui::GetIO().Fonts->GetTexDataAsRGBA32(&p, width, height);
  *pixels = p;
  if (previous && previous != g_context) ImGui::SetCurrentContext(previous);
  return true;
}

void SetFontTexture(uint32_t descriptor) {
  ImGuiContext* previous = ImGui::GetCurrentContext();
  ImGui::SetCurrentContext(g_context);
  ImGui::GetIO().Fonts->SetTexID(ImTextureID(descriptor));
  g_font_uploaded = true;
  if (previous && previous != g_context) ImGui::SetCurrentContext(previous);
}

}  // namespace gtav::native::menu
