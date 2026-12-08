// gtav - the Lua script host (see script.h and docs/SCRIPTING.md).
//
// One Lua state, one coroutine per script file. Everything runs on the game's main thread inside a
// game script command (PLAYER_PED_ID, hooked in pc_controls.cpp), once per game frame, so script
// commands are called exactly as the game's own scripts call them: on the thread that owns the
// data, with the script VM's calling convention (r3 = {result*, argc, args*}, 4-byte arguments).
//
// Scripts get only the safe standard libraries (base without file loading, coroutine, string,
// table, math, utf8): no io, os, package or debug, so a script can't touch files or run programs.

#include "script.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <TargetConditionals.h>
#endif
#include <SDL3/SDL.h>
#endif

#include <rex/cvar.h>
#include <rex/input/input_system.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../native/paths.h"
#include "../native/safe_read.h"
#include "natives.h"

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

REXCVAR_DEFINE_BOOL(gtav_scripts, true, "GTAV",
                    "Run the Lua scripts in the scripts folder (docs/SCRIPTING.md)");
REXCVAR_DEFINE_BOOL(gtav_scripts_test, false, "GTAV",
                    "Script tests: key.inject() presses keys for scripts (unattended menu tests)");
REXCVAR_DEFINE_BOOL(gtav_scripts_probe, false, "GTAV",
                    "Log which game scripts call into the script host (PLAYER_PED_ID), every 300 frames");
REXCVAR_DEFINE_STRING(gtav_scripts_hosts,
                      "main_persistent,main,player_controller,cellphone_controller,stats_controller,"
                      "friends_controller,comms_controller,building_controller,vehicle_gen_controller,"
                      "shop_controller,achievement_controller,selector,cheat_controller",
                      "GTAV", "Game scripts that may host the Lua scripts (long-lived: entities they create persist)");
REXCVAR_DEFINE_STRING(gtav_scripts_dir, "", "GTAV",
                      "Folder of Lua scripts (empty: the scripts folder next to the game)");

namespace gtav::script {
namespace fs = std::filesystem;
namespace {

double NowMs() {
  static const auto t0 = std::chrono::steady_clock::now();
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

fs::path ScriptsDir() {
  const std::string& dir = REXCVAR_GET(gtav_scripts_dir);
  return dir.empty() ? gtav::native::ExeDir() / "scripts" : fs::path(dir);
}

std::atomic<uint32_t> g_frame{0};
uint32_t g_ran_frame = ~0u;
std::string g_host_name;  // the game script hosting this frame's run (see IsHostThread)

// Valid while scripts run (inside OnScriptThread).
PPCContext* g_ctx = nullptr;
uint8_t* g_base = nullptr;

struct Script {
  std::string name;
  fs::path path;
  fs::file_time_type mtime{};
  lua_State* co = nullptr;
  int thread_ref = LUA_NOREF, env_ref = LUA_NOREF;
  double wake = 0;
  bool suspended = false;  // in a wait() (or the main chunk not started yet)
  bool main_done = false;
  bool has_tick = false;
  bool dead = false;
};

lua_State* L = nullptr;
std::vector<Script> g_scripts;
Script* g_current = nullptr;
double g_resume_start = 0;

// Argument / return types declared with native.sig (a script's own list; none are shipped).
struct Sig {
  char ret = 'i';
  std::string args;
};
std::unordered_map<uint32_t, Sig> g_sigs;

//--- crash journal and quarantine -----------------------------------------------------------------
// Before each script command the host notes "script X calls command Y" in a small memory-mapped
// file (scripts/.crash_guard) and clears it afterwards: plain memory stores, nothing per call. If
// the game dies inside the command (an access violation hard-exits the process, so no handler
// runs), the page still reaches the file, and the next start finds it: that script is disabled
// (scripts/quarantine.txt) until its file changes, and a notification says why.

struct Journal {
  char magic[8];
  uint32_t in_flight;
  uint32_t reserved;
  char script[96];
  char command[96];
};
constexpr char kJournalMagic[8] = {'G', 'T', 'A', 'V', 'S', 'C', 'R', '1'};
Journal* g_journal = nullptr;
Journal g_journal_fallback{};  // when the file can't be mapped (still works, just not across crashes)
std::string g_crash_notice;    // shown once scripts run

struct Quarantined {
  std::string script, command;
  long long mtime;
};
std::vector<Quarantined> g_quarantine;

long long MtimeOf(const fs::path& p) {
  std::error_code ec;
  return (long long)fs::last_write_time(p, ec).time_since_epoch().count();
}

void SaveQuarantine() {
  std::ofstream out(ScriptsDir() / "quarantine.txt", std::ios::trunc);
  out << "# Scripts disabled because the game crashed inside a script command they called.\n"
         "# A script comes back when its file changes; delete a line (or this file) to retry it.\n";
  for (const auto& q : g_quarantine) out << q.script << '\t' << q.command << '\t' << q.mtime << '\n';
}

void LoadQuarantine() {
  g_quarantine.clear();
  std::ifstream in(ScriptsDir() / "quarantine.txt");
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') continue;
    std::istringstream f(line);
    Quarantined q;
    std::getline(f, q.script, '\t');
    std::getline(f, q.command, '\t');
    f >> q.mtime;
    if (!q.script.empty()) g_quarantine.push_back(q);
  }
}

// Disabled? (true while the script's file is unchanged since the crash.)
const Quarantined* QuarantineFor(const std::string& name, const fs::path& path) {
  for (const auto& q : g_quarantine)
    if (q.script == name && q.mtime == MtimeOf(path)) return &q;
  return nullptr;
}

void OpenJournal() {
  LoadQuarantine();
  const fs::path path = ScriptsDir() / ".crash_guard";
  Journal* j = nullptr;
#ifdef _WIN32
  HANDLE file = CreateFileW(path.wstring().c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_HIDDEN, nullptr);
  if (file != INVALID_HANDLE_VALUE) {
    HANDLE map = CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0, sizeof(Journal), nullptr);
    if (map) j = static_cast<Journal*>(MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Journal)));
  }
#else
  const int fd = ::open(path.c_str(), O_RDWR | O_CREAT, 0644);
  if (fd >= 0) {
    struct stat st {};
    if (::fstat(fd, &st) == 0 && st.st_size < off_t(sizeof(Journal))) (void)!::ftruncate(fd, sizeof(Journal));
    void* m = ::mmap(nullptr, sizeof(Journal), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m != MAP_FAILED) j = static_cast<Journal*>(m);
    ::close(fd);
  }
#endif
  if (!j) {
    REXLOG_WARN("[script] crash journal unavailable ({}): crashing scripts won't be disabled", path.string());
    g_journal = &g_journal_fallback;
    return;
  }
  if (std::memcmp(j->magic, kJournalMagic, 8) == 0 && j->in_flight) {
    j->script[sizeof(j->script) - 1] = j->command[sizeof(j->command) - 1] = 0;
    const std::string script = j->script, command = j->command;
    REXLOG_ERROR("[script] the game crashed last time inside {} (called by {}): {} disabled until it changes",
                 command, script, script);
    g_quarantine.push_back({script, command, MtimeOf(ScriptsDir() / script)});
    SaveQuarantine();
    g_crash_notice = "~r~" + script + "~s~ was disabled: the game crashed in " + command +
                     " last time. Edit the script, or remove it from scripts/quarantine.txt, to retry.";
  }
  std::memcpy(j->magic, kJournalMagic, 8);
  j->in_flight = 0;
  g_journal = j;
}

void JournalBegin(const char* command);
void JournalEnd() {
  if (!g_journal) return;
  std::atomic_signal_fence(std::memory_order_seq_cst);
  g_journal->in_flight = 0;
}

//--- keys ----------------------------------------------------------------------------------------

constexpr int kKeys = 512;
std::array<uint8_t, kKeys> g_keys{}, g_keys_prev{};

#ifdef _WIN32
int KeyCode(const char* name) {
  std::string n(name);
  std::transform(n.begin(), n.end(), n.begin(), ::toupper);
  if (n.size() == 1 && ((n[0] >= 'A' && n[0] <= 'Z') || (n[0] >= '0' && n[0] <= '9'))) return n[0];
  if (n.size() >= 2 && n[0] == 'F' && std::isdigit(uint8_t(n[1]))) {
    const int f = std::atoi(n.c_str() + 1);
    if (f >= 1 && f <= 24) return VK_F1 + f - 1;
  }
  static const std::unordered_map<std::string, int> kNames = {
      {"SPACE", VK_SPACE},   {"RETURN", VK_RETURN},  {"ENTER", VK_RETURN},    {"ESCAPE", VK_ESCAPE},
      {"TAB", VK_TAB},       {"BACKSPACE", VK_BACK}, {"LEFT", VK_LEFT},       {"RIGHT", VK_RIGHT},
      {"UP", VK_UP},         {"DOWN", VK_DOWN},      {"LEFT SHIFT", VK_LSHIFT}, {"RIGHT SHIFT", VK_RSHIFT},
      {"LEFT CTRL", VK_LCONTROL}, {"RIGHT CTRL", VK_RCONTROL}, {"LEFT ALT", VK_LMENU}, {"RIGHT ALT", VK_RMENU},
      {"INSERT", VK_INSERT}, {"DELETE", VK_DELETE},  {"HOME", VK_HOME},       {"END", VK_END},
      {"PAGEUP", VK_PRIOR},  {"PAGEDOWN", VK_NEXT},
  };
  const auto it = kNames.find(n);
  return it == kNames.end() ? -1 : it->second;
}
void PollKeys() {
  g_keys_prev = g_keys;
  for (int k = 1; k < 256; k++) g_keys[k] = (GetAsyncKeyState(k) & 0x8000) ? 1 : 0;
}
#else
// Key names: forgiving aliases first ("Left Alt", "LAlt", "Alt", "Keypad 5", "NumPad5", "Enter",
// "PgUp", ...; case, spaces and '_' ignored), then SDL's own scancode names.
int KeyCode(const char* name) {
  std::string n;
  for (const char* c = name; *c; c++)
    if (*c != ' ' && *c != '_') n += char(std::tolower(uint8_t(*c)));
  static const std::unordered_map<std::string, SDL_Scancode> kAlias = [] {
    std::unordered_map<std::string, SDL_Scancode> m = {
        {"leftalt", SDL_SCANCODE_LALT}, {"lalt", SDL_SCANCODE_LALT}, {"alt", SDL_SCANCODE_LALT}, {"option", SDL_SCANCODE_LALT},
        {"rightalt", SDL_SCANCODE_RALT}, {"ralt", SDL_SCANCODE_RALT},
        {"leftshift", SDL_SCANCODE_LSHIFT}, {"lshift", SDL_SCANCODE_LSHIFT}, {"shift", SDL_SCANCODE_LSHIFT},
        {"lshiftkey", SDL_SCANCODE_LSHIFT}, {"shiftkey", SDL_SCANCODE_LSHIFT},
        {"rightshift", SDL_SCANCODE_RSHIFT}, {"rshift", SDL_SCANCODE_RSHIFT}, {"rshiftkey", SDL_SCANCODE_RSHIFT},
        {"leftctrl", SDL_SCANCODE_LCTRL}, {"lctrl", SDL_SCANCODE_LCTRL}, {"ctrl", SDL_SCANCODE_LCTRL},
        {"control", SDL_SCANCODE_LCTRL}, {"lcontrolkey", SDL_SCANCODE_LCTRL}, {"controlkey", SDL_SCANCODE_LCTRL},
        {"rightctrl", SDL_SCANCODE_RCTRL}, {"rctrl", SDL_SCANCODE_RCTRL}, {"rcontrolkey", SDL_SCANCODE_RCTRL},
        {"cmd", SDL_SCANCODE_LGUI}, {"command", SDL_SCANCODE_LGUI}, {"super", SDL_SCANCODE_LGUI}, {"win", SDL_SCANCODE_LGUI},
        {"return", SDL_SCANCODE_RETURN}, {"enter", SDL_SCANCODE_RETURN}, {"escape", SDL_SCANCODE_ESCAPE},
        {"esc", SDL_SCANCODE_ESCAPE}, {"space", SDL_SCANCODE_SPACE}, {"tab", SDL_SCANCODE_TAB},
        {"backspace", SDL_SCANCODE_BACKSPACE}, {"back", SDL_SCANCODE_BACKSPACE}, {"delete", SDL_SCANCODE_DELETE},
        {"del", SDL_SCANCODE_DELETE}, {"insert", SDL_SCANCODE_INSERT}, {"ins", SDL_SCANCODE_INSERT},
        {"home", SDL_SCANCODE_HOME}, {"end", SDL_SCANCODE_END}, {"pageup", SDL_SCANCODE_PAGEUP},
        {"pgup", SDL_SCANCODE_PAGEUP}, {"pagedown", SDL_SCANCODE_PAGEDOWN}, {"pgdn", SDL_SCANCODE_PAGEDOWN},
        {"up", SDL_SCANCODE_UP}, {"down", SDL_SCANCODE_DOWN}, {"left", SDL_SCANCODE_LEFT}, {"right", SDL_SCANCODE_RIGHT},
        {"capslock", SDL_SCANCODE_CAPSLOCK}, {"minus", SDL_SCANCODE_MINUS}, {"equals", SDL_SCANCODE_EQUALS},
        {"comma", SDL_SCANCODE_COMMA}, {"period", SDL_SCANCODE_PERIOD}, {"slash", SDL_SCANCODE_SLASH},
        {"semicolon", SDL_SCANCODE_SEMICOLON}, {"apostrophe", SDL_SCANCODE_APOSTROPHE}, {"grave", SDL_SCANCODE_GRAVE},
        {"tilde", SDL_SCANCODE_GRAVE}, {"leftbracket", SDL_SCANCODE_LEFTBRACKET}, {"rightbracket", SDL_SCANCODE_RIGHTBRACKET},
        {"backslash", SDL_SCANCODE_BACKSLASH},
        {"keypad+", SDL_SCANCODE_KP_PLUS}, {"numpad+", SDL_SCANCODE_KP_PLUS}, {"add", SDL_SCANCODE_KP_PLUS},
        {"keypad-", SDL_SCANCODE_KP_MINUS}, {"numpad-", SDL_SCANCODE_KP_MINUS}, {"subtract", SDL_SCANCODE_KP_MINUS},
        {"keypad*", SDL_SCANCODE_KP_MULTIPLY}, {"numpad*", SDL_SCANCODE_KP_MULTIPLY}, {"multiply", SDL_SCANCODE_KP_MULTIPLY},
        {"keypad/", SDL_SCANCODE_KP_DIVIDE}, {"numpad/", SDL_SCANCODE_KP_DIVIDE}, {"divide", SDL_SCANCODE_KP_DIVIDE},
        {"keypad.", SDL_SCANCODE_KP_PERIOD}, {"numpad.", SDL_SCANCODE_KP_PERIOD}, {"decimal", SDL_SCANCODE_KP_PERIOD},
        {"keypadenter", SDL_SCANCODE_KP_ENTER}, {"numpadenter", SDL_SCANCODE_KP_ENTER},
    };
    const SDL_Scancode kp[10] = {SDL_SCANCODE_KP_0, SDL_SCANCODE_KP_1, SDL_SCANCODE_KP_2, SDL_SCANCODE_KP_3,
                                 SDL_SCANCODE_KP_4, SDL_SCANCODE_KP_5, SDL_SCANCODE_KP_6, SDL_SCANCODE_KP_7,
                                 SDL_SCANCODE_KP_8, SDL_SCANCODE_KP_9};
    for (int i = 0; i < 10; i++) {
      const std::string d = std::to_string(i);
      m["keypad" + d] = m["numpad" + d] = m["kp" + d] = kp[i];
      m[d] = m["d" + d] = i == 0 ? SDL_SCANCODE_0 : SDL_Scancode(SDL_SCANCODE_1 + i - 1);
    }
    for (int i = 0; i < 26; i++) m[std::string(1, char('a' + i))] = SDL_Scancode(SDL_SCANCODE_A + i);
    for (int i = 1; i <= 12; i++) m["f" + std::to_string(i)] = SDL_Scancode(SDL_SCANCODE_F1 + i - 1);
    for (int i = 13; i <= 24; i++) m["f" + std::to_string(i)] = SDL_Scancode(SDL_SCANCODE_F13 + i - 13);
    return m;
  }();
  if (const auto it = kAlias.find(n); it != kAlias.end()) return int(it->second);
  const SDL_Scancode s = SDL_GetScancodeFromName(name);
  return s == SDL_SCANCODE_UNKNOWN || s >= kKeys ? -1 : int(s);
}
void PollKeys() {
  g_keys_prev = g_keys;
  int n = 0;
  const bool* state = SDL_GetKeyboardState(&n);
  for (int k = 0; k < kKeys; k++) g_keys[k] = (state && k < n && state[k]) ? 1 : 0;
}
#endif

// key.inject(name, down) (--gtav_scripts_test only): held until injected up.
std::array<int8_t, kKeys> g_injected{};  // 0 none, 1 down, -1 up
void ApplyInjected() {
  for (int k = 0; k < kKeys; k++)
    if (g_injected[k]) g_keys[k] = g_injected[k] > 0;
}

int CheckKey(lua_State* s) {
  const int k = KeyCode(luaL_checkstring(s, 1));
  if (k < 0) luaL_error(s, "unknown key name '%s'", lua_tostring(s, 1));
  return k;
}
// key.any(): a key is held (controller code ignores the pad then: the keyboard drives it too).
int KeyAny(lua_State* s) {
  bool any = false;
  for (size_t k = 1; k < g_keys.size() && !any; k++) any = g_keys[k] != 0;
  lua_pushboolean(s, any);
  return 1;
}
int KeyInject(lua_State* s) {
  if (!REXCVAR_GET(gtav_scripts_test)) return luaL_error(s, "key.inject needs --gtav_scripts_test=true");
  const int k = CheckKey(s);
  g_injected[k] = lua_toboolean(s, 2) ? 1 : -1;
  return 0;
}
int KeyDown(lua_State* s) {
  lua_pushboolean(s, g_keys[CheckKey(s)]);
  return 1;
}
int KeyPressed(lua_State* s) {
  const int k = CheckKey(s);
  lua_pushboolean(s, g_keys[k] && !g_keys_prev[k]);
  return 1;
}
int KeyReleased(lua_State* s) {
  const int k = CheckKey(s);
  lua_pushboolean(s, !g_keys[k] && g_keys_prev[k]);
  return 1;
}

//--- mouse --------------------------------------------------------------------------------------

std::atomic<bool> g_wants_cursor{false};
std::string g_cursor_owner;  // the script that released the mouse
uint32_t g_buttons = 0, g_buttons_prev = 0;
float g_mouse_x = 0.5f, g_mouse_y = 0.5f;
std::atomic<float> g_wheel_acc{0};
float g_wheel = 0;

#ifdef _WIN32
void PollMouse() {
  g_buttons_prev = g_buttons;
  g_buttons = (GetAsyncKeyState(VK_LBUTTON) & 0x8000 ? 1 : 0) | (GetAsyncKeyState(VK_MBUTTON) & 0x8000 ? 2 : 0) |
              (GetAsyncKeyState(VK_RBUTTON) & 0x8000 ? 4 : 0);
  POINT p;
  RECT r;
  HWND w = GetForegroundWindow();
  if (w && GetCursorPos(&p) && ScreenToClient(w, &p) && GetClientRect(w, &r) && r.right > 0 && r.bottom > 0)
    g_mouse_x = float(p.x) / r.right, g_mouse_y = float(p.y) / r.bottom;
  g_wheel = 0;  // (no wheel on Windows yet)
}
#else
bool SDLCALL WheelWatch(void*, SDL_Event* e) {
  if (e->type == SDL_EVENT_MOUSE_WHEEL) g_wheel_acc.store(g_wheel_acc.load() + e->wheel.y);
  return true;
}
void PollMouse() {
  static bool watching = false;
  if (!watching) watching = true, SDL_AddEventWatch(WheelWatch, nullptr);
  g_buttons_prev = g_buttons;
  float x = 0, y = 0;
  const SDL_MouseButtonFlags b = SDL_GetMouseState(&x, &y);
  g_buttons = (b & SDL_BUTTON_LMASK ? 1 : 0) | (b & SDL_BUTTON_MMASK ? 2 : 0) | (b & SDL_BUTTON_RMASK ? 4 : 0);
  int w = 0, h = 0;
  if (SDL_Window* win = SDL_GetMouseFocus(); win && SDL_GetWindowSize(win, &w, &h) && w > 0 && h > 0)
    g_mouse_x = x / w, g_mouse_y = y / h;
  g_wheel = g_wheel_acc.exchange(0);
}
#endif

uint32_t ButtonBit(lua_State* s) {
  if (lua_isnoneornil(s, 1)) return 1;
  if (lua_type(s, 1) == LUA_TNUMBER) {
    const lua_Integer b = lua_tointeger(s, 1);
    return b == 2 ? 4 : b == 3 ? 2 : 1;  // 1 left, 2 right, 3 middle
  }
  const std::string n = lua_tostring(s, 1);
  return n == "right" ? 4 : n == "middle" ? 2 : 1;
}
int MousePos(lua_State* s) {
  lua_pushnumber(s, g_mouse_x);
  lua_pushnumber(s, g_mouse_y);
  return 2;
}
int MouseDown(lua_State* s) {
  lua_pushboolean(s, (g_buttons & ButtonBit(s)) != 0);
  return 1;
}
int MousePressed(lua_State* s) {
  const uint32_t b = ButtonBit(s);
  lua_pushboolean(s, (g_buttons & b) && !(g_buttons_prev & b));
  return 1;
}
int MouseReleased(lua_State* s) {
  const uint32_t b = ButtonBit(s);
  lua_pushboolean(s, !(g_buttons & b) && (g_buttons_prev & b));
  return 1;
}
int MouseWheel(lua_State* s) {
  lua_pushnumber(s, g_wheel);
  return 1;
}
int MouseRelease(lua_State* s);
int MouseCapture(lua_State* s);
int MouseIsFree(lua_State* s) {
  lua_pushboolean(s, g_wants_cursor.load());
  return 1;
}

//--- pad: the controller -------------------------------------------------------------------------
// The runtime's state for player 1: every connected pad merged, as the game sees it (with the
// title's button remap, and the keyboard layer in keyboard/mouse mode), read before the game's
// controls are applied, so it still works while a menu disables them.

constexpr uint32_t kPadLT = 0x10000, kPadRT = 0x20000;  // triggers past half, as buttons
uint32_t g_pad = 0, g_pad_prev = 0;
float g_pad_axes[6] = {};  // left x/y, right x/y (-1..1, up is +), left/right trigger (0..1)
bool g_pad_connected = false;
std::unordered_map<uint32_t, int8_t> g_pad_injected;  // pad.inject (tests): 1 down, -1 up

void PollPad() {
  g_pad_prev = g_pad;
  rex::input::X_INPUT_STATE st{};
  auto* rt = rex::Runtime::instance();
  auto* input = rt ? static_cast<rex::input::InputSystem*>(rt->input_system()) : nullptr;
  g_pad_connected = input && input->GetState(0, &st) == rex::X_RESULT(0);
  const auto& gp = st.gamepad;
  uint32_t b = g_pad_connected ? uint32_t(uint16_t(gp.buttons)) : 0;
  const auto axis = [](int16_t v) { return std::max(-1.0f, float(v) / 32767.0f); };
  g_pad_axes[0] = axis(gp.thumb_lx), g_pad_axes[1] = axis(gp.thumb_ly);
  g_pad_axes[2] = axis(gp.thumb_rx), g_pad_axes[3] = axis(gp.thumb_ry);
  g_pad_axes[4] = gp.left_trigger / 255.0f, g_pad_axes[5] = gp.right_trigger / 255.0f;
  if (gp.left_trigger >= 128) b |= kPadLT;
  if (gp.right_trigger >= 128) b |= kPadRT;
  for (const auto& [bit, v] : g_pad_injected) b = v > 0 ? (b | bit) : (b & ~bit);
  g_pad = b;
}

// Button names, case, spaces and '_' ignored: A B X Y LB RB LT RT Back Start LS RS Up Down Left
// Right (the D-pad), plus "DPad Up", "View"/"Select" (Back), "Menu" (Start), "L3"/"R3".
uint32_t PadBit(lua_State* s, int arg) {
  std::string n;
  for (const char* c = luaL_checkstring(s, arg); *c; c++)
    if (*c != ' ' && *c != '_' && *c != '-') n += char(std::tolower(uint8_t(*c)));
  if (n.rfind("dpad", 0) == 0) n = n.substr(4);
  static const std::unordered_map<std::string, uint32_t> kNames = {
      {"a", rex::input::X_INPUT_GAMEPAD_A},       {"b", rex::input::X_INPUT_GAMEPAD_B},
      {"x", rex::input::X_INPUT_GAMEPAD_X},       {"y", rex::input::X_INPUT_GAMEPAD_Y},
      {"lb", rex::input::X_INPUT_GAMEPAD_LEFT_SHOULDER}, {"rb", rex::input::X_INPUT_GAMEPAD_RIGHT_SHOULDER},
      {"lt", kPadLT},                             {"rt", kPadRT},
      {"back", rex::input::X_INPUT_GAMEPAD_BACK}, {"view", rex::input::X_INPUT_GAMEPAD_BACK},
      {"select", rex::input::X_INPUT_GAMEPAD_BACK}, {"start", rex::input::X_INPUT_GAMEPAD_START},
      {"menu", rex::input::X_INPUT_GAMEPAD_START}, {"ls", rex::input::X_INPUT_GAMEPAD_LEFT_THUMB},
      {"l3", rex::input::X_INPUT_GAMEPAD_LEFT_THUMB}, {"rs", rex::input::X_INPUT_GAMEPAD_RIGHT_THUMB},
      {"r3", rex::input::X_INPUT_GAMEPAD_RIGHT_THUMB}, {"up", rex::input::X_INPUT_GAMEPAD_DPAD_UP},
      {"down", rex::input::X_INPUT_GAMEPAD_DPAD_DOWN}, {"left", rex::input::X_INPUT_GAMEPAD_DPAD_LEFT},
      {"right", rex::input::X_INPUT_GAMEPAD_DPAD_RIGHT},
  };
  const auto it = kNames.find(n);
  if (it == kNames.end()) luaL_error(s, "unknown pad button '%s'", lua_tostring(s, arg));
  return it->second;
}
int PadDown(lua_State* s) {
  lua_pushboolean(s, (g_pad & PadBit(s, 1)) != 0);
  return 1;
}
int PadPressed(lua_State* s) {
  const uint32_t b = PadBit(s, 1);
  lua_pushboolean(s, (g_pad & b) && !(g_pad_prev & b));
  return 1;
}
int PadReleased(lua_State* s) {
  const uint32_t b = PadBit(s, 1);
  lua_pushboolean(s, !(g_pad & b) && (g_pad_prev & b));
  return 1;
}
int PadStick(lua_State* s) {
  const bool right = std::string(luaL_optstring(s, 1, "left")) == "right";
  lua_pushnumber(s, g_pad_axes[right ? 2 : 0]);
  lua_pushnumber(s, g_pad_axes[right ? 3 : 1]);
  return 2;
}
int PadTrigger(lua_State* s) {
  lua_pushnumber(s, g_pad_axes[std::string(luaL_optstring(s, 1, "left")) == "right" ? 5 : 4]);
  return 1;
}
int PadConnected(lua_State* s) {
  lua_pushboolean(s, g_pad_connected);
  return 1;
}
int PadInject(lua_State* s) {
  if (!REXCVAR_GET(gtav_scripts_test)) return luaL_error(s, "pad.inject needs --gtav_scripts_test=true");
  g_pad_injected[PadBit(s, 1)] = lua_toboolean(s, 2) ? 1 : -1;
  return 0;
}

//--- storage: a few saved settings per script ----------------------------------------------------
// scripts/settings/<script>.txt (and _shared.txt for storage.get_shared/set_shared), one
// "key<TAB>type<TAB>value" line each. Scripts never name the file, so this is the only file they
// can write, and it is small (kMaxKeys keys, kMaxValue bytes a value).

struct Stored {
  char type = 's';  // s string, i integer, n number, b boolean
  std::string text;
};
struct Store {
  std::unordered_map<std::string, Stored> values;
  bool loaded = false, dirty = false;
};
std::unordered_map<std::string, Store> g_stores;  // by file name (script name, or "_shared")
constexpr size_t kMaxKeys = 256, kMaxKey = 128, kMaxValue = 4096;

fs::path StorePath(const std::string& name) { return ScriptsDir() / "settings" / (name + ".txt"); }
std::string Escape(const std::string& v) {
  std::string out;
  for (char c : v) out += c == '\\' ? "\\\\" : c == '\n' ? "\\n" : c == '\t' ? "\\t" : c == '\r' ? "\\r" : std::string(1, c);
  return out;
}
std::string Unescape(const std::string& v) {
  std::string out;
  for (size_t i = 0; i < v.size(); i++) {
    if (v[i] != '\\' || i + 1 == v.size()) { out += v[i]; continue; }
    const char c = v[++i];
    out += c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c;
  }
  return out;
}
Store& OpenStore(const std::string& name) {
  Store& st = g_stores[name];
  if (st.loaded) return st;
  st.loaded = true;
  std::ifstream f(StorePath(name), std::ios::binary);
  for (std::string line; std::getline(f, line) && st.values.size() < kMaxKeys;) {
    const size_t a = line.find('\t'), b = a == std::string::npos ? a : line.find('\t', a + 1);
    if (b == std::string::npos || b != a + 2) continue;
    st.values[Unescape(line.substr(0, a))] = Stored{line[a + 1], Unescape(line.substr(b + 1))};
  }
  return st;
}
// Written at most once a second (from OnScriptThread), through a temporary file.
void FlushStores() {
  for (auto& [name, st] : g_stores) {
    if (!st.dirty) continue;
    st.dirty = false;
    std::error_code ec;
    fs::create_directories(StorePath(name).parent_path(), ec);
    const fs::path tmp = StorePath(name).string() + ".tmp";
    {
      std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
      for (const auto& [k, v] : st.values) f << Escape(k) << '\t' << v.type << '\t' << Escape(v.text) << '\n';
      if (!f) {
        REXLOG_WARN("[script] couldn't save settings to {}", tmp.string());
        continue;
      }
    }
    fs::rename(tmp, StorePath(name), ec);
    if (ec) REXLOG_WARN("[script] couldn't save settings to {}: {}", StorePath(name).string(), ec.message());
  }
}
// The calling script's file name without .lua ("_shared" for the shared file).
std::string StoreName(bool shared) {
  if (shared || !g_current) return "_shared";
  return fs::path(g_current->name).stem().string();
}
int StorageGetIn(lua_State* s, bool shared) {
  const std::string key = luaL_checkstring(s, 1);
  Store& st = OpenStore(StoreName(shared));
  const auto it = st.values.find(key);
  if (it == st.values.end()) {
    lua_settop(s, 2);  // the default, or nil
    return 1;
  }
  const Stored& v = it->second;
  if (v.type == 'b') lua_pushboolean(s, v.text == "1");
  else if (v.type == 'i') lua_pushinteger(s, std::strtoll(v.text.c_str(), nullptr, 10));
  else if (v.type == 'n') lua_pushnumber(s, std::strtod(v.text.c_str(), nullptr));
  else lua_pushlstring(s, v.text.data(), v.text.size());
  return 1;
}
int StorageSetIn(lua_State* s, bool shared) {
  const std::string key = luaL_checkstring(s, 1);
  if (key.empty() || key.size() > kMaxKey) return luaL_error(s, "storage: keys are 1-%d characters", int(kMaxKey));
  Store& st = OpenStore(StoreName(shared));
  Stored v;
  switch (lua_type(s, 2)) {
    case LUA_TNIL:
    case LUA_TNONE: st.dirty |= st.values.erase(key) > 0; return 0;
    case LUA_TBOOLEAN: v = {'b', lua_toboolean(s, 2) ? "1" : "0"}; break;
    case LUA_TNUMBER:
      if (lua_isinteger(s, 2)) v = {'i', std::to_string(lua_tointeger(s, 2))};
      else v = {'n', fmt::format("{}", lua_tonumber(s, 2))};
      break;
    case LUA_TSTRING: {
      size_t n = 0;
      const char* t = lua_tolstring(s, 2, &n);
      if (n > kMaxValue) return luaL_error(s, "storage: values are at most %d bytes", int(kMaxValue));
      v = {'s', std::string(t, n)};
      break;
    }
    default: return luaL_error(s, "storage: values are strings, numbers or booleans");
  }
  auto it = st.values.find(key);
  if (it == st.values.end() && st.values.size() >= kMaxKeys) return luaL_error(s, "storage: at most %d keys", int(kMaxKeys));
  if (it != st.values.end() && it->second.type == v.type && it->second.text == v.text) return 0;
  st.values[key] = std::move(v);
  st.dirty = true;
  return 0;
}
int StorageGet(lua_State* s) { return StorageGetIn(s, false); }
int StorageSet(lua_State* s) { return StorageSetIn(s, false); }
int StorageGetShared(lua_State* s) { return StorageGetIn(s, true); }
int StorageSetShared(lua_State* s) { return StorageSetIn(s, true); }

//--- native.ref: an out-parameter (int*, float*, BOOL*, Vector3*) --------------------------------

constexpr const char* kRefMeta = "gtav.ref";
struct Ref {
  uint32_t words[4];
};

uint32_t FloatBits(double v) {
  const float f = float(v);
  uint32_t u;
  std::memcpy(&u, &f, 4);
  return u;
}
double BitsFloat(uint32_t u) {
  float f;
  std::memcpy(&f, &u, 4);
  return f;
}

int RefNew(lua_State* s) {
  auto* r = static_cast<Ref*>(lua_newuserdatauv(s, sizeof(Ref), 0));
  std::memset(r, 0, sizeof(Ref));
  for (int i = 0; i < 3 && !lua_isnone(s, i + 1); i++) {
    if (lua_isinteger(s, i + 1)) r->words[i] = uint32_t(lua_tointeger(s, i + 1));
    else if (lua_isnumber(s, i + 1)) r->words[i] = FloatBits(lua_tonumber(s, i + 1));
    else if (lua_isboolean(s, i + 1)) r->words[i] = lua_toboolean(s, i + 1);
  }
  luaL_setmetatable(s, kRefMeta);
  return 1;
}
Ref* CheckRef(lua_State* s) { return static_cast<Ref*>(luaL_checkudata(s, 1, kRefMeta)); }
int RefInt(lua_State* s) {
  lua_pushinteger(s, int32_t(CheckRef(s)->words[0]));
  return 1;
}
int RefFloat(lua_State* s) {
  lua_pushnumber(s, BitsFloat(CheckRef(s)->words[0]));
  return 1;
}
int RefBool(lua_State* s) {
  lua_pushboolean(s, CheckRef(s)->words[0] != 0);
  return 1;
}
int RefVec(lua_State* s) {
  const Ref* r = CheckRef(s);
  for (int i = 0; i < 3; i++) lua_pushnumber(s, BitsFloat(r->words[i]));
  return 3;
}

//--- calling a script command --------------------------------------------------------------------

// Scratch layout below the stack pointer (the native handler's frame is free again once it returned).
// Text arguments go to a ring in guest heap memory, not the stack scratch: the game keeps
// pointers to some of them after the call (BEGIN_TEXT_COMMAND_DISPLAY_TEXT keeps its "STRING" label
// until END_TEXT_COMMAND_DISPLAY_TEXT, and the next call's text used to overwrite it, so no script
// text was ever drawn). 1 MB lasts thousands of calls before a slot is reused. 0: no heap (the
// stack scratch is used).
uint32_t GuestString(uint8_t* base, const char* text, size_t n) {
  constexpr uint32_t kRing = 1u << 20;
  static uint32_t ring = 0, pos = 0;
  static bool tried = false;
  if (!tried) {
    tried = true;
    if (auto* ks = rex::system::kernel_state()) ring = ks->memory()->SystemHeapAlloc(kRing, 16);
    if (!ring) REXLOG_WARN("[script] no guest heap for text arguments: using the stack");
  }
  if (!ring || n + 1 > kRing / 16) return 0;
  const uint32_t size = uint32_t(n + 16) & ~15u;
  if (pos + size > kRing) pos = 0;
  const uint32_t at = ring + pos;
  std::memcpy(base + at, text, n);
  base[at + n] = 0;
  pos += size;
  return at;
}

// The call context at sp is RAGE's: {result*, argc, args*, vector count, vector targets[4],
// vector temporaries[4] (16 bytes each)}. Commands with Vector3* out-parameters write into the
// temporaries and note the targets; the caller copies them back afterwards (CopyVectorResults), as
// the game's own script VM does. The result and arguments live after it.
constexpr uint32_t kVecCount = 12, kVecTargets = 16, kVecTemps = 32, kMaxVecs = 4;
constexpr uint32_t kScratch = 2048, kResult = 96, kArgv = 112, kMaxArgs = 32, kRefs = 256, kMaxRefs = 16,
                   kStrings = 512;
static_assert(kArgv + 4 * kMaxArgs <= kRefs, "arguments overlap the native.ref slots");

// Copies the temporaries a command filled to the Vector3s they belong to.
void CopyVectorResults(uint8_t* base, uint32_t sp) {
  const uint32_t n = Load32(base, sp + kVecCount);
  if (n == 0 || n > kMaxVecs) return;
  static bool logged = false;
  for (uint32_t k = 0; k < n; k++) {
    const uint32_t target = Load32(base, sp + kVecTargets + 4 * k);
    if (target < 0x40000000u) continue;
    for (uint32_t w = 0; w < 3; w++) Store32(base, target + 4 * w, Load32(base, sp + kVecTemps + 16 * k + 4 * w));
  }
  if (!logged) {
    logged = true;
    REXLOG_INFO("[script] copied {} vector result(s) back (first target {:08X})", n, Load32(base, sp + kVecTargets));
  }
}

std::string ReadGuestString(uint32_t a) {
  std::string out;
  if (a < 0x40000000u) return out;
  for (uint32_t i = 0; i < 1024; i++) {
    const char c = char(g_base[a + i]);
    if (!c) break;
    out += c;
  }
  return out;
}

// Upvalues: 1 hash, 2 name, 3 return type ('i' int, 'f' float, 'b' bool, 'v' vector, 's' string,
// '-' nothing, '?' from native.sig or int).
int CallNative(lua_State* s) {
  const uint32_t hash = uint32_t(lua_tointeger(s, lua_upvalueindex(1)));
  const char* name = lua_tostring(s, lua_upvalueindex(2));
  char ret = *lua_tostring(s, lua_upvalueindex(3));
  if (!g_ctx) return luaL_error(s, "%s: script commands can only be called while scripts run", name);
  const uint32_t address = HandlerAddress(hash);
  if (!address) return luaL_error(s, "%s: no such script command in this version of the game", name);
  const Sig* sig = nullptr;
  if (const auto it = g_sigs.find(hash); it != g_sigs.end()) sig = &it->second;
  if (ret == '?') ret = sig ? sig->ret : 'i';

  PPCContext& ctx = *g_ctx;
  uint8_t* base = g_base;
  const uint32_t sp = (ctx.r1.u32 - kScratch) & ~15u;
  const int argc = lua_gettop(s);
  if (argc > int(kMaxArgs)) return luaL_error(s, "%s: more than %d arguments", name, int(kMaxArgs));
  uint32_t strings = sp + kStrings, refs = 0;
  Ref* ref_args[kMaxRefs];
  for (int i = 1; i <= argc; i++) {
    const char want = sig && size_t(i - 1) < sig->args.size() ? sig->args[i - 1] : 0;
    uint32_t word = 0;
    switch (lua_type(s, i)) {
      case LUA_TNIL: break;
      case LUA_TBOOLEAN: word = lua_toboolean(s, i); break;
      case LUA_TNUMBER:
        if (want == 'f' || (want != 'i' && want != 'b' && !lua_isinteger(s, i))) word = FloatBits(lua_tonumber(s, i));
        else word = uint32_t(lua_isinteger(s, i) ? lua_tointeger(s, i) : int64_t(lua_tonumber(s, i)));
        break;
      case LUA_TSTRING: {
        size_t n = 0;
        const char* text = lua_tolstring(s, i, &n);
        if ((word = GuestString(base, text, n))) break;
        if (strings + n + 1 > sp + kScratch) return luaL_error(s, "%s: string arguments too long", name);
        std::memcpy(base + strings, text, n);
        base[strings + n] = 0;
        word = strings;
        strings += uint32_t(n + 4) & ~3u;
        break;
      }
      case LUA_TUSERDATA: {
        Ref* r = static_cast<Ref*>(luaL_testudata(s, i, kRefMeta));
        if (!r) return luaL_error(s, "%s: argument %d is not a native.ref", name, i);
        if (refs == kMaxRefs) return luaL_error(s, "%s: more than %d native.ref arguments", name, int(kMaxRefs));
        word = sp + kRefs + 16 * refs;
        for (int k = 0; k < 4; k++) Store32(base, word + 4 * k, r->words[k]);
        ref_args[refs++] = r;
        break;
      }
      default: return luaL_error(s, "%s: argument %d: %s can't be passed", name, i, luaL_typename(s, i));
    }
    Store32(base, sp + kArgv + 4 * (i - 1), word);
  }
  Store32(base, sp + 0, sp + kResult);
  Store32(base, sp + 4, uint32_t(argc));
  Store32(base, sp + 8, sp + kArgv);
  Store32(base, sp + kVecCount, 0);
  for (int k = 0; k < 4; k++) Store32(base, sp + kResult + 4 * k, 0);

  const PPCContext saved = ctx;
  ctx.r1.u32 = sp;
  ctx.r3.u64 = sp;
  JournalBegin(name);
  HandlerAt(base, address)(ctx, base);
  JournalEnd();
  ctx = saved;
  CopyVectorResults(base, sp);

  for (uint32_t k = 0; k < refs; k++)
    for (int w = 0; w < 4; w++) ref_args[k]->words[w] = Load32(base, sp + kRefs + 16 * k + 4 * w);
  const uint32_t r0 = Load32(base, sp + kResult);
  switch (ret) {
    case '-': return 0;
    case 'f': lua_pushnumber(s, BitsFloat(r0)); return 1;
    case 'b': lua_pushboolean(s, r0 != 0); return 1;
    case 's': {
      const std::string text = ReadGuestString(r0);
      lua_pushlstring(s, text.data(), text.size());
      return 1;
    }
    case 'v':
      for (int k = 0; k < 3; k++) lua_pushnumber(s, BitsFloat(Load32(base, sp + kResult + 4 * k)));
      return 3;
    default: lua_pushinteger(s, int32_t(r0)); return 1;
  }
}

// Pushes the callable for a command: by name (string) or hash (integer).
void PushNative(lua_State* s, int key, char ret) {
  uint32_t hash;
  std::string name;
  if (lua_type(s, key) == LUA_TNUMBER) {
    hash = uint32_t(lua_tointeger(s, key));
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08X", hash);
    name = buf;
  } else {
    name = luaL_checkstring(s, key);
    hash = Joaat(name);
  }
  lua_pushinteger(s, hash);
  lua_pushstring(s, name.c_str());
  const char r[2] = {ret, 0};
  lua_pushstring(s, r);
  lua_pushcclosure(s, CallNative, 3);
}

// __index of N, Nf, ... and the namespace tables: the command's callable, cached in the table.
int NativeIndex(lua_State* s) {
  lua_getmetatable(s, 1);
  lua_getfield(s, -1, "ret");
  const char ret = *lua_tostring(s, -1);
  lua_pop(s, 2);
  PushNative(s, 2, ret);
  lua_pushvalue(s, 2);
  lua_pushvalue(s, -2);
  lua_rawset(s, 1);
  return 1;
}

void MakeNativeTable(lua_State* s, const char* global, char ret) {
  lua_newtable(s);
  lua_newtable(s);
  const char r[2] = {ret, 0};
  lua_pushstring(s, r);
  lua_setfield(s, -2, "ret");
  lua_pushcfunction(s, NativeIndex);
  lua_setfield(s, -2, "__index");
  lua_setmetatable(s, -2);
  lua_setglobal(s, global);
}

// native.call(name_or_hash, ...) and the typed variants.
template <char Ret>
int NativeCallBy(lua_State* s) {
  PushNative(s, 1, Ret);
  lua_replace(s, 1);
  lua_call(s, lua_gettop(s) - 1, LUA_MULTRET);
  return lua_gettop(s);
}

int NativeHash(lua_State* s) {
  // Signed, as commands return hashes (N.GET_HASH_KEY("adder") == joaat("adder")).
  lua_pushinteger(s, int32_t(Joaat(luaL_checkstring(s, 1))));
  return 1;
}
int NativeExists(lua_State* s) {
  const uint32_t hash = lua_type(s, 1) == LUA_TNUMBER ? uint32_t(lua_tointeger(s, 1)) : Joaat(luaL_checkstring(s, 1));
  lua_pushboolean(s, HandlerAddress(hash) != 0);
  return 1;
}
int NativeCount(lua_State* s) {
  lua_pushinteger(s, lua_Integer(gtav::script::NativeCount()));
  return 1;
}
// native.sig("NAME", "v:ib"): return type, then argument types (i int, f float, b bool, s string,
// p native.ref). Lets a compatibility list give commands their real types.
int NativeSig(lua_State* s) {
  const uint32_t hash = Joaat(luaL_checkstring(s, 1));
  const std::string spec = luaL_checkstring(s, 2);
  Sig sig;
  const size_t colon = spec.find(':');
  const std::string ret = spec.substr(0, colon);
  if (ret.size() != 1 || !std::strchr("ifbvs-", ret[0])) return luaL_error(s, "bad return type in '%s'", spec.c_str());
  sig.ret = ret[0];
  if (colon != std::string::npos) sig.args = spec.substr(colon + 1);
  if (sig.args.find_first_not_of("ifbsp") != std::string::npos)
    return luaL_error(s, "bad argument types in '%s'", spec.c_str());
  g_sigs[hash] = sig;
  return 0;
}

//--- require: shared libraries from scripts/lib --------------------------------------------------

constexpr const char* kLoaded = "gtav.loaded";

// require("name"): scripts/lib/name.lua, run once with its own globals; returns what it returns
// (or its globals table). Names are letters, digits, '_', '-' and '.', so nothing outside lib/.
int Require(lua_State* s) {
  const std::string name = luaL_checkstring(s, 1);
  if (name.empty() || name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-.") !=
                          std::string::npos || name.find("..") != std::string::npos)
    return luaL_error(s, "require: bad library name '%s'", name.c_str());
  luaL_getsubtable(s, LUA_REGISTRYINDEX, kLoaded);
  if (lua_getfield(s, -1, name.c_str()) != LUA_TNIL) return 1;
  lua_pop(s, 1);
  const fs::path path = ScriptsDir() / "lib" / (name + ".lua");
  std::ifstream in(path, std::ios::binary);
  if (!in) return luaL_error(s, "require: no library %s", path.string().c_str());
  std::stringstream text;
  text << in.rdbuf();
  const std::string code = text.str(), chunk = "@lib/" + name + ".lua";
  if (luaL_loadbufferx(s, code.data(), code.size(), chunk.c_str(), "t") != LUA_OK) return lua_error(s);
  lua_newtable(s);  // its globals, falling through to the shared ones
  lua_newtable(s);
  lua_pushglobaltable(s);
  lua_setfield(s, -2, "__index");
  lua_setmetatable(s, -2);
  lua_pushvalue(s, -1);
  lua_setupvalue(s, -3, 1);  // _ENV
  lua_insert(s, -2);         // env below the chunk
  lua_call(s, 0, 1);         // (a library can't wait() while it loads)
  if (lua_isnil(s, -1)) {
    lua_pop(s, 1);
  } else {
    lua_remove(s, -2);
  }
  lua_pushvalue(s, -1);
  lua_setfield(s, -3, name.c_str());
  return 1;
}

void JournalBegin(const char* command) {
  Journal* j = g_journal;
  if (!j) return;
  const char* script = g_current ? g_current->name.c_str() : "?";
  std::strncpy(j->script, script, sizeof(j->script) - 1);
  std::strncpy(j->command, command, sizeof(j->command) - 1);
  std::atomic_signal_fence(std::memory_order_seq_cst);
  j->in_flight = 1;
}

//--- world.peds() / world.vehicles(): every entity, from the game's pools ---------------------------
// Found in the 360 build (the closest-ped and closest-vehicle commands walk these):
// - peds: a pool pointer at 0x83AAC7DC; storage +0, a flags byte per slot +4 (bit 7 = free),
//   slot count +8, item size +12, overflow table +28 from slot +32 on. A used slot is the ped.
// - vehicles: *(*0x83BC9D18) is the pool; slot count +4, a used-slot bitmap +48 (bit i&31 of word
//   i>>5), storage +0 with stride +12, overflow table +24 from slot +28 on; a slot's first word is
//   the vehicle.
// sub_82918F28 turns an entity into its script handle (creating it if needed), as commands do.
// - objects: *(*0x83A83E4C), the same pointer-slot layout as vehicles (800 slots), located with
//   world._find_pool on a spawned object.
constexpr uint32_t kPedPoolPtr = 0x83AAC7DC, kVehiclePoolPtrPtr = 0x83BC9D18, kObjectPoolPtrPtr = 0x83A83E4C,
                   kEntityToHandle = 0x82918F28;
constexpr uint32_t kMaxPoolSlots = 8192;

uint32_t EntityToHandle(PPCContext& ctx, uint8_t* base, uint32_t entity) {
  const PPCContext saved = ctx;
  ctx.r1.u32 = (ctx.r1.u32 - kScratch) & ~15u;
  ctx.r3.u64 = entity;
  HandlerAt(base, kEntityToHandle)(ctx, base);
  const uint32_t handle = ctx.r3.u32;
  ctx = saved;
  return handle;
}

bool GuestPtr(uint32_t a) { return a >= 0x40000000u && a < 0xF0000000u; }

int WorldPeds(lua_State* s) {
  if (!g_ctx) return luaL_error(s, "world.peds: only while scripts run");
  uint8_t* base = g_base;
  lua_newtable(s);
  const uint32_t pool = Load32(base, kPedPoolPtr);
  if (!GuestPtr(pool)) return 1;
  const uint32_t storage = Load32(base, pool + 0), flags = Load32(base, pool + 4), size = Load32(base, pool + 8),
                 item = Load32(base, pool + 12), overflow = Load32(base, pool + 28), first = Load32(base, pool + 32);
  if (!GuestPtr(flags) || size > kMaxPoolSlots) return 1;
  lua_Integer n = 0;
  for (uint32_t i = 0; i < size; i++) {
    if (base[flags + i] & 0x80) continue;  // free
    uint32_t ped;
    if (overflow && i >= first) ped = Load32(base, overflow + (i - first) * 4);
    else ped = storage + item * i;
    if (!GuestPtr(ped)) continue;
    const uint32_t h = EntityToHandle(*g_ctx, base, ped);
    if (h && h != 0xFFFFFFFFu) {
      lua_pushinteger(s, int32_t(h));
      lua_rawseti(s, -2, ++n);
    }
  }
  return 1;
}

// A pointer-slot pool (vehicles, objects) into a new table of handles.
int PointerPool(lua_State* s, uint32_t pool_ptr_ptr, const char* what) {
  if (!g_ctx) return luaL_error(s, "world.%s: only while scripts run", what);
  uint8_t* base = g_base;
  lua_newtable(s);
  const uint32_t holder = Load32(base, pool_ptr_ptr);
  if (!GuestPtr(holder)) return 1;
  const uint32_t pool = Load32(base, holder);
  if (!GuestPtr(pool)) return 1;
  const uint32_t count = Load32(base, pool + 4), bitmap = Load32(base, pool + 48), storage = Load32(base, pool + 0),
                 stride = Load32(base, pool + 12), overflow = Load32(base, pool + 24), first = Load32(base, pool + 28);
  if (!GuestPtr(bitmap) || count > kMaxPoolSlots) return 1;
  lua_Integer n = 0;
  for (uint32_t i = 0; i < count; i++) {
    if (!(Load32(base, bitmap + (i >> 5) * 4) & (1u << (i & 31)))) continue;
    const uint32_t slot = (overflow && i >= first) ? Load32(base, overflow + (i - first) * 4) : storage + stride * i;
    if (!GuestPtr(slot)) continue;
    const uint32_t entity = Load32(base, slot);
    if (!GuestPtr(entity)) continue;
    const uint32_t h = EntityToHandle(*g_ctx, base, entity);
    if (h && h != 0xFFFFFFFFu) {
      lua_pushinteger(s, int32_t(h));
      lua_rawseti(s, -2, ++n);
    }
  }
  return 1;
}

int WorldVehicles(lua_State* s) { return PointerPool(s, kVehiclePoolPtrPtr, "vehicles"); }
int WorldObjects(lua_State* s) { return PointerPool(s, kObjectPoolPtrPtr, "objects"); }

// world._find_pool(handle) (--gtav_scripts_test only, for locating pools): the entity's address
// (sub_8352A738, the game's handle -> entity), then every global in the image pointing at a pool
// (storage +0, flags +4, size +8, item size +12) whose storage holds that address.
constexpr uint32_t kHandleToEntity = 0x8352A738;
uint32_t HandleToEntity(PPCContext& ctx, uint8_t* base, uint32_t handle) {
  const PPCContext saved = ctx;
  ctx.r1.u32 = (ctx.r1.u32 - kScratch) & ~15u;
  ctx.r3.u64 = handle;
  HandlerAt(base, kHandleToEntity)(ctx, base);
  const uint32_t e = ctx.r3.u32;
  ctx = saved;
  return e;
}
int WorldFindPool(lua_State* s) {
  if (!REXCVAR_GET(gtav_scripts_test)) return luaL_error(s, "world._find_pool needs --gtav_scripts_test=true");
  if (!g_ctx) return luaL_error(s, "world._find_pool: only while scripts run");
  uint8_t* base = g_base;
  const uint32_t entity = HandleToEntity(*g_ctx, base, uint32_t(luaL_checkinteger(s, 1)));
  std::string out = fmt::format("entity {:08X}:", entity);
  if (!GuestPtr(entity)) {
    lua_pushstring(s, out.c_str());
    return 1;
  }
  std::vector<uint8_t> chunk(1u << 20);
  for (uint32_t a = 0x82000000; a < 0x84000000; a += uint32_t(chunk.size())) {
    if (!gtav::native::SafeReadMemory(chunk.data(), base + a, chunk.size())) continue;
    for (size_t o = 0; o + 4 <= chunk.size(); o += 4) {
      const uint32_t p = uint32_t(chunk[o]) << 24 | uint32_t(chunk[o + 1]) << 16 | uint32_t(chunk[o + 2]) << 8 | chunk[o + 3];
      if (!GuestPtr(p)) continue;
      uint8_t hdr[16];
      if (!gtav::native::SafeReadMemory(hdr, base + p, 16)) continue;
      auto w = [&](int i) { return uint32_t(hdr[i]) << 24 | uint32_t(hdr[i + 1]) << 16 | uint32_t(hdr[i + 2]) << 8 | hdr[i + 3]; };
      const uint32_t storage = w(0), flags = w(4), size = w(8), item = w(12);
      if (!GuestPtr(storage) || !GuestPtr(flags) || size == 0 || size > kMaxPoolSlots || item < 16 || item > 0x4000) continue;
      if (entity < storage || entity >= storage + size * item || (entity - storage) % item) continue;
      out += fmt::format(" global {:08X} -> pool {:08X} (size {}, item {:#x}, slot {})", a + uint32_t(o), p, size, item,
                         (entity - storage) / item);
    }
  }
  // Pointer-slot pools (as vehicles): storage +0, count +4, stride +12, used bitmap +48, a slot's
  // first word is the entity; the global points at the pool or at a pointer to it.
  for (uint32_t a = 0x82000000; a < 0x84000000; a += uint32_t(chunk.size())) {
    if (!gtav::native::SafeReadMemory(chunk.data(), base + a, chunk.size())) continue;
    for (size_t o = 0; o + 4 <= chunk.size(); o += 4) {
      const uint32_t p1 = uint32_t(chunk[o]) << 24 | uint32_t(chunk[o + 1]) << 16 | uint32_t(chunk[o + 2]) << 8 | chunk[o + 3];
      if (!GuestPtr(p1)) continue;
      for (int level = 0; level < 2; level++) {
        uint32_t q = p1;
        if (level == 1) {
          uint8_t b4[4];
          if (!gtav::native::SafeReadMemory(b4, base + p1, 4)) break;
          q = uint32_t(b4[0]) << 24 | uint32_t(b4[1]) << 16 | uint32_t(b4[2]) << 8 | b4[3];
          if (!GuestPtr(q)) break;
        }
        uint8_t hdr[52];
        if (!gtav::native::SafeReadMemory(hdr, base + q, 52)) continue;
        auto w = [&](int i) { return uint32_t(hdr[i]) << 24 | uint32_t(hdr[i + 1]) << 16 | uint32_t(hdr[i + 2]) << 8 | hdr[i + 3]; };
        const uint32_t storage = w(0), count = w(4), stride = w(12), bitmap = w(48);
        if (!GuestPtr(storage) || !GuestPtr(bitmap) || count == 0 || count > kMaxPoolSlots || stride < 4 || stride > 0x400) continue;
        std::vector<uint8_t> slots(size_t(count) * stride);
        if (!gtav::native::SafeReadMemory(slots.data(), base + storage, slots.size())) continue;
        for (uint32_t i = 0; i < count; i++) {
          const uint8_t* sp = slots.data() + size_t(i) * stride;
          if ((uint32_t(sp[0]) << 24 | uint32_t(sp[1]) << 16 | uint32_t(sp[2]) << 8 | sp[3]) == entity)
            out += fmt::format(" [pointer pool] global {:08X}{} -> pool {:08X} (count {}, stride {}, slot {})",
                               a + uint32_t(o), level ? " (via pointer)" : "", q, count, stride, i);
        }
      }
    }
  }
  lua_pushstring(s, out.c_str());
  return 1;
}

//--- the rest of the API -------------------------------------------------------------------------

int Wait(lua_State* s) {
  lua_settop(s, 1);
  if (lua_isnil(s, 1)) {
    lua_pop(s, 1);
    lua_pushnumber(s, 0);
  }
  luaL_checknumber(s, 1);
  return lua_yield(s, 1);
}

int Log(lua_State* s) {
  std::string line;
  for (int i = 1; i <= lua_gettop(s); i++) {
    if (i > 1) line += ' ';
    line += luaL_tolstring(s, i, nullptr);
    lua_pop(s, 1);
  }
  REXLOG_INFO("[script {}] {}", g_current ? g_current->name : "?", line);
  return 0;
}

int GameFrame(lua_State* s) {
  lua_pushinteger(s, g_frame.load());
  return 1;
}
int GameTime(lua_State* s) {
  lua_pushnumber(s, NowMs());
  return 1;
}
// "windows", "linux", "macos", "ios" or "android": phones have touch only (no keyboard or mouse).
int GamePlatform(lua_State* s) {
#if defined(_WIN32)
  lua_pushstring(s, "windows");
#elif defined(__ANDROID__)
  lua_pushstring(s, "android");
#elif defined(__APPLE__) && TARGET_OS_IPHONE
  lua_pushstring(s, "ios");
#elif defined(__APPLE__)
  lua_pushstring(s, "macos");
#else
  lua_pushstring(s, "linux");
#endif
  return 1;
}
int GameHost(lua_State* s) {
  lua_pushstring(s, g_host_name.c_str());
  return 1;
}
int ScriptName(lua_State* s) {
  lua_pushstring(s, g_current ? g_current->name.c_str() : "");
  return 1;
}

// A script that runs over a second without wait() would freeze the game: stop it.
void Watchdog(lua_State* s, lua_Debug*) {
  if (NowMs() - g_resume_start > 1000) luaL_error(s, "ran for over a second without wait()");
}

// ScriptHook V's native namespaces, so scripts written as PLAYER.PLAYER_PED_ID() run unchanged
// (the namespace is only a label: commands are found by name).
constexpr const char* kNamespaces[] = {
    "PLAYER",   "ENTITY",    "PED",      "VEHICLE",    "OBJECT",   "AI",        "GAMEPLAY", "MISC",
    "AUDIO",    "CUTSCENE",  "INTERIOR", "CAM",        "WEAPON",   "ITEMSET",   "STREAMING", "SCRIPT",
    "UI",       "HUD",       "GRAPHICS", "STATS",      "BRAIN",    "MOBILE",    "APP",      "TIME",
    "CLOCK",    "PATHFIND",  "CONTROLS", "PAD",        "DATAFILE", "FIRE",      "DECISIONEVENT", "EVENT",
    "ZONE",     "ROPE",      "PHYSICS",  "WATER",      "WORLDPROBE", "SHAPETEST", "NETWORK", "SYSTEM",
    "DECORATOR", "SOCIALCLUB", "DLC",    "DLC1",       "DLC2",     "TASK",      "MONEY",
};

bool CreateState() {
  L = luaL_newstate();
  if (!L) return false;
  const luaL_Reg libs[] = {{LUA_GNAME, luaopen_base},       {LUA_COLIBNAME, luaopen_coroutine},
                           {LUA_TABLIBNAME, luaopen_table}, {LUA_STRLIBNAME, luaopen_string},
                           {LUA_MATHLIBNAME, luaopen_math}, {LUA_UTF8LIBNAME, luaopen_utf8}};
  for (const auto& lib : libs) {
    luaL_requiref(L, lib.name, lib.func, 1);
    lua_pop(L, 1);
  }
  for (const char* unsafe : {"dofile", "loadfile", "load", "collectgarbage"}) {
    lua_pushnil(L);
    lua_setglobal(L, unsafe);
  }
  luaL_newmetatable(L, kRefMeta);
  const luaL_Reg ref_methods[] = {{"int", RefInt}, {"float", RefFloat}, {"bool", RefBool}, {"vec", RefVec}, {nullptr, nullptr}};
  luaL_newlib(L, ref_methods);
  lua_setfield(L, -2, "__index");
  lua_pop(L, 1);

  MakeNativeTable(L, "N", 'i');
  MakeNativeTable(L, "Nf", 'f');
  MakeNativeTable(L, "Nb", 'b');
  MakeNativeTable(L, "Nv", 'v');
  MakeNativeTable(L, "Ns", 's');
  for (const char* ns : kNamespaces) MakeNativeTable(L, ns, '?');

  const luaL_Reg native_lib[] = {{"call", NativeCallBy<'?'>}, {"callf", NativeCallBy<'f'>}, {"callb", NativeCallBy<'b'>},
                                 {"callv", NativeCallBy<'v'>}, {"calls", NativeCallBy<'s'>}, {"hash", NativeHash},
                                 {"exists", NativeExists},     {"count", NativeCount},       {"ref", RefNew},
                                 {"sig", NativeSig},           {nullptr, nullptr}};
  luaL_newlib(L, native_lib);
  lua_setglobal(L, "native");
  const luaL_Reg key_lib[] = {{"down", KeyDown}, {"pressed", KeyPressed}, {"released", KeyReleased}, {"any", KeyAny}, {"inject", KeyInject}, {nullptr, nullptr}};
  luaL_newlib(L, key_lib);
  lua_setglobal(L, "key");
  const luaL_Reg mouse_lib[] = {{"pos", MousePos},         {"down", MouseDown},       {"pressed", MousePressed},
                                {"released", MouseReleased}, {"wheel", MouseWheel},     {"release", MouseRelease},
                                {"capture", MouseCapture},   {"is_free", MouseIsFree}, {nullptr, nullptr}};
  luaL_newlib(L, mouse_lib);
  lua_setglobal(L, "mouse");
  const luaL_Reg pad_lib[] = {{"down", PadDown},       {"pressed", PadPressed},     {"released", PadReleased},
                              {"stick", PadStick},     {"trigger", PadTrigger},     {"connected", PadConnected},
                              {"inject", PadInject},   {nullptr, nullptr}};
  luaL_newlib(L, pad_lib);
  lua_setglobal(L, "pad");
  const luaL_Reg storage_lib[] = {{"get", StorageGet},               {"set", StorageSet},
                                  {"get_shared", StorageGetShared}, {"set_shared", StorageSetShared},
                                  {nullptr, nullptr}};
  luaL_newlib(L, storage_lib);
  lua_setglobal(L, "storage");
  const luaL_Reg world_lib[] = {{"peds", WorldPeds}, {"vehicles", WorldVehicles}, {"objects", WorldObjects},
                                {"_find_pool", WorldFindPool},
                                {nullptr, nullptr}};
  luaL_newlib(L, world_lib);
  lua_setglobal(L, "world");
  const luaL_Reg game_lib[] = {{"frame", GameFrame}, {"time", GameTime}, {"platform", GamePlatform}, {"host", GameHost}, {nullptr, nullptr}};
  luaL_newlib(L, game_lib);
  lua_setglobal(L, "game");
  lua_register(L, "wait", Wait);
  lua_register(L, "WAIT", Wait);  // ScriptHook V spelling
  lua_register(L, "log", Log);
  lua_register(L, "print", Log);
  lua_register(L, "joaat", NativeHash);
  lua_register(L, "script_name", ScriptName);
  lua_register(L, "require", Require);
  lua_sethook(L, Watchdog, LUA_MASKCOUNT, 100000);  // new coroutines inherit it
  return true;
}

//--- loading and running scripts -----------------------------------------------------------------

void DropCursor(const Script& s);

void Unload(Script& s) {
  DropCursor(s);
  luaL_unref(L, LUA_REGISTRYINDEX, s.thread_ref);
  luaL_unref(L, LUA_REGISTRYINDEX, s.env_ref);
  s.thread_ref = s.env_ref = LUA_NOREF;
  s.co = nullptr;
}

int MouseRelease(lua_State*) {
  g_cursor_owner = g_current ? g_current->name : "";
  g_wants_cursor = true;
  return 0;
}
int MouseCapture(lua_State*) {
  g_wants_cursor = false;
  g_cursor_owner.clear();
  return 0;
}
// A script that stops (error, reload, removal) gives the mouse back.
void DropCursor(const Script& s) {
  if (g_wants_cursor && g_cursor_owner == s.name) g_wants_cursor = false, g_cursor_owner.clear();
}

void Fail(Script& s, const char* what) {
  DropCursor(s);
  luaL_traceback(L, s.co, lua_tostring(s.co, -1), 0);
  REXLOG_ERROR("[script {}] {}: {}", s.name, what, lua_tostring(L, -1));
  lua_pop(L, 1);
  s.dead = true;
}

void Load(Script& s) {
  if (const Quarantined* q = QuarantineFor(s.name, s.path)) {
    REXLOG_WARN("[script {}] disabled (it crashed the game in {}; see scripts/quarantine.txt)", s.name, q->command);
    s.dead = true;
    s.co = nullptr;
    return;
  }
  s.co = lua_newthread(L);
  s.thread_ref = luaL_ref(L, LUA_REGISTRYINDEX);
  // Its own globals; reads fall through to the shared ones.
  lua_newtable(L);
  lua_newtable(L);
  lua_pushglobaltable(L);
  lua_setfield(L, -2, "__index");
  lua_setmetatable(L, -2);
  s.env_ref = luaL_ref(L, LUA_REGISTRYINDEX);
  s.wake = 0, s.suspended = true, s.main_done = false, s.has_tick = false, s.dead = false;
  std::ifstream in(s.path, std::ios::binary);
  std::stringstream text;
  text << in.rdbuf();
  const std::string code = text.str();
  const std::string chunk = "@" + s.name;
  if (luaL_loadbufferx(s.co, code.data(), code.size(), chunk.c_str(), "t") != LUA_OK) {
    REXLOG_ERROR("[script {}] does not load: {}", s.name, lua_tostring(s.co, -1));
    s.dead = true;
    return;
  }
  lua_rawgeti(s.co, LUA_REGISTRYINDEX, s.env_ref);
  lua_setupvalue(s.co, -2, 1);  // _ENV
  REXLOG_INFO("[script {}] loaded", s.name);
}

void Run(Script& s, double now) {
  if (s.dead || now < s.wake) return;
  if (!s.suspended) {
    if (!s.has_tick) return;
    lua_rawgeti(s.co, LUA_REGISTRYINDEX, s.env_ref);
    lua_getfield(s.co, -1, "tick");
    lua_remove(s.co, -2);
  }
  g_current = &s;
  g_resume_start = now;
  int results = 0;
  const int status = lua_resume(s.co, L, 0, &results);
  g_current = nullptr;
  if (status == LUA_YIELD) {
    s.suspended = true;
    s.wake = now + std::max(0.0, lua_tonumber(s.co, -1));
    lua_pop(s.co, results);
    return;
  }
  if (status != LUA_OK) return Fail(s, s.main_done ? "tick failed" : "failed");
  lua_pop(s.co, results);
  s.suspended = false;
  if (!s.main_done) {
    s.main_done = true;
    lua_rawgeti(L, LUA_REGISTRYINDEX, s.env_ref);
    lua_getfield(L, -1, "tick");
    s.has_tick = lua_isfunction(L, -1);
    lua_pop(L, 2);
  }
}

// The scripts folder against what is loaded: new and changed files are (re)loaded, removed ones
// dropped.
fs::file_time_type g_lib_mtime{};

void Sync() {
  std::error_code ec;
  // A changed library: forget loaded libraries and reload every script.
  fs::file_time_type lib{};
  for (const auto& e : fs::directory_iterator(ScriptsDir() / "lib", ec))
    if (e.path().extension() == ".lua") lib = std::max(lib, e.last_write_time(ec));
  if (lib != g_lib_mtime) {
    if (g_lib_mtime != fs::file_time_type{}) REXLOG_INFO("[script] a library changed: reloading every script");
    g_lib_mtime = lib;
    lua_pushnil(L);
    lua_setfield(L, LUA_REGISTRYINDEX, kLoaded);
    for (auto& sc : g_scripts) sc.mtime = {};
  }
  std::vector<std::pair<fs::path, fs::file_time_type>> files;
  for (const auto& e : fs::directory_iterator(ScriptsDir(), ec))
    if (e.is_regular_file(ec) && e.path().extension() == ".lua") files.emplace_back(e.path(), e.last_write_time(ec));
  std::sort(files.begin(), files.end());
  for (auto it = g_scripts.begin(); it != g_scripts.end();) {
    const bool kept = std::any_of(files.begin(), files.end(), [&](const auto& f) { return f.first == it->path; });
    if (kept) {
      ++it;
      continue;
    }
    REXLOG_INFO("[script {}] removed", it->name);
    Unload(*it);
    it = g_scripts.erase(it);
  }
  for (const auto& [path, mtime] : files) {
    auto it = std::find_if(g_scripts.begin(), g_scripts.end(), [&](const Script& s) { return s.path == path; });
    if (it != g_scripts.end() && it->mtime == mtime) continue;
    if (it == g_scripts.end()) {
      g_scripts.push_back({});
      it = g_scripts.end() - 1;
      it->path = path;
      it->name = path.filename().string();
    } else {
      REXLOG_INFO("[script {}] changed: reloading", it->name);
      Unload(*it);
    }
    it->mtime = mtime;
    Load(*it);
  }
}

bool HasScripts() {
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(ScriptsDir(), ec))
    if (e.path().extension() == ".lua") return true;
  return false;
}

}  // namespace

bool WantsCursor() { return g_wants_cursor.load(std::memory_order_relaxed); }

// A command with no arguments from C++ (same convention as CallNative). 0 if unknown.
uint32_t CallRaw(PPCContext& ctx, uint8_t* base, uint32_t hash) {
  const uint32_t address = HandlerAddress(hash);
  if (!address) return 0;
  const uint32_t sp = (ctx.r1.u32 - kScratch) & ~15u;
  Store32(base, sp + 0, sp + kResult);
  Store32(base, sp + 4, 0);
  Store32(base, sp + 8, sp + kArgv);
  Store32(base, sp + kVecCount, 0);
  Store32(base, sp + kResult, 0);
  const PPCContext saved = ctx;
  ctx.r1.u32 = sp;
  ctx.r3.u64 = sp;
  HandlerAt(base, address)(ctx, base);
  ctx = saved;
  return Load32(base, sp + kResult);
}

// --gtav_scripts_probe: which game scripts call PLAYER_PED_ID (and so could host the Lua scripts),
// how many frames each was seen in, and which one called first in each frame.
void Probe(PPCContext& ctx, uint8_t* base, uint32_t frame) {
  static std::unordered_map<std::string, std::pair<uint32_t, uint32_t>> seen;  // frames seen, frames first
  static uint32_t last_frame = ~0u, window_start = 0;
  static std::vector<std::string> this_frame;
  g_base = base;  // (ReadGuestString reads through it)
  const uint32_t name_ptr = CallRaw(ctx, base, Joaat("GET_THIS_SCRIPT_NAME"));
  const std::string name = name_ptr >= 0x40000000u ? ReadGuestString(name_ptr) : std::string("?");
  if (frame != last_frame) {
    this_frame.clear();
    last_frame = frame;
    seen[name].second++;  // first caller this frame
  }
  if (std::find(this_frame.begin(), this_frame.end(), name) == this_frame.end()) {
    this_frame.push_back(name);
    seen[name].first++;
  }
  if (frame - window_start >= 300) {
    std::string line;
    for (const auto& [n, c] : seen) line += fmt::format(" {}:{}/{}", n, c.first, c.second);
    REXLOG_INFO("[script] probe, scripts calling PLAYER_PED_ID over {} frames (name:frames seen/frames first):{}",
                frame - window_start, line);
    seen.clear();
    window_start = frame;
  }
}

// Entities a script creates belong to the game script that is running, and are cleaned up when it
// ends. PLAYER_PED_ID is called by ~25 game scripts a frame, some short-lived (launchers, family
// scenes): the Lua scripts run only inside a long-lived one (gtav_scripts_hosts), so what they
// create persists. Thread ids are classified once (GET_ID_OF_THIS_THREAD, GET_THIS_SCRIPT_NAME).
bool IsHostThread(PPCContext& ctx, uint8_t* base, uint32_t frame) {
  static std::unordered_map<uint32_t, std::pair<bool, std::string>> threads;  // id -> host?, name
  static uint32_t last_host_frame = 0;
  static bool warned = false;
  const uint32_t id = CallRaw(ctx, base, Joaat("GET_ID_OF_THIS_THREAD"));
  auto it = threads.find(id);
  if (it == threads.end()) {
    g_base = base;
    const uint32_t name_ptr = CallRaw(ctx, base, Joaat("GET_THIS_SCRIPT_NAME"));
    std::string name = name_ptr >= 0x40000000u ? ReadGuestString(name_ptr) : std::string();
    std::string lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    bool host = false;
    std::stringstream list(REXCVAR_GET(gtav_scripts_hosts));
    for (std::string h; std::getline(list, h, ',');)
      if (!h.empty() && h == lower) host = true;
    if (threads.size() > 4096) threads.clear();
    it = threads.emplace(id, std::make_pair(host, name)).first;
  }
  if (it->second.first) {
    // Always the same host while it runs (draws from one script every frame, no flicker); another
    // host takes over when it hasn't called for 60 frames (it ended or waits long).
    static uint32_t pinned = 0;
    if (pinned && id != pinned && frame - last_host_frame <= 60) return false;
    pinned = id;
    last_host_frame = frame;
    g_host_name = it->second.second;
    return true;
  }
  // No long-lived script called for a second (unusual): run anyway, so scripts don't stall.
  if (frame - last_host_frame > 60) {
    if (!warned) REXLOG_WARN("[script] no long-lived game script called in 60 frames: running inside {}", it->second.second);
    warned = true;
    g_host_name = it->second.second;
    return true;
  }
  return false;
}

void NoteFrame() { g_frame.fetch_add(1, std::memory_order_relaxed); }

void OnScriptThread(PPCContext& ctx, uint8_t* base) {
  if (!REXCVAR_GET(gtav_scripts)) return;
  const uint32_t frame = g_frame.load(std::memory_order_relaxed);
  if (REXCVAR_GET(gtav_scripts_probe) && NativeScanState() == ScanState::kReady) Probe(ctx, base, frame);
  static bool inside = false;  // a command a script calls may come back through the hook
  if (inside) return;
  // Once per script update: the game's own frame count (GET_FRAME_COUNT), not the frame limiter's
  // hook, which isn't in step with script updates (twice in one update and none in the next made
  // everything scripts draw flicker).
  uint32_t update = frame;
  if (NativeScanState() == ScanState::kReady) {
    static const uint32_t kFrameCount = Joaat("GET_FRAME_COUNT");
    g_base = base;
    if (HandlerAddress(kFrameCount)) update = CallRaw(ctx, base, kFrameCount);
  }
  if (update == g_ran_frame) return;

  switch (NativeScanState()) {
    case ScanState::kNotStarted:
      // Nothing to do (and no table scan) until there is a script; checked every few seconds.
      if (frame % 300 == 0 && HasScripts()) StartNativeScan(base);
      return;
    case ScanState::kRunning: return;
    case ScanState::kFailed: {
      static bool logged = false;
      if (!logged) REXLOG_ERROR("[script] the script command table was not found: scripts disabled");
      logged = true;
      return;
    }
    case ScanState::kReady: break;
  }
  if (!IsHostThread(ctx, base, frame)) return;
  g_ran_frame = update;
  if (!L) {
    if (!CreateState()) return;
    OpenJournal();
  }
  inside = true;
  g_ctx = &ctx;
  g_base = base;
  static bool synced = false;
  if (frame % 60 == 0 || !synced) Sync(), FlushStores();
  synced = true;
  PollKeys();
  ApplyInjected();
  PollMouse();
  PollPad();
  const double now = NowMs();
  if (!g_crash_notice.empty()) {
    // The notice through the game's feed (a tiny chunk on the host's own command bindings).
    lua_getglobal(L, "N");
    if (luaL_loadstring(L, "local t = ... N.BEGIN_TEXT_COMMAND_THEFEED_POST('STRING') "
                           "for i = 1, #t, 99 do N.ADD_TEXT_COMPONENT_SUBSTRING_PLAYER_NAME(t:sub(i, i + 98)) end "
                           "N.END_TEXT_COMMAND_THEFEED_POST_TICKER(true, true)") == LUA_OK) {
      lua_pushstring(L, g_crash_notice.c_str());
      if (lua_pcall(L, 1, 0, 0) != LUA_OK) lua_pop(L, 1);
    } else {
      lua_pop(L, 1);
    }
    lua_pop(L, 1);
    g_crash_notice.clear();
  }
  for (auto& s : g_scripts) Run(s, now);
  g_ctx = nullptr;
  inside = false;
}

}  // namespace gtav::script
