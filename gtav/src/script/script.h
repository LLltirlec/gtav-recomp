// gtav - Lua scripts that call the game's script commands (natives), a la ScriptHook V.
//
// Scripts are plain Lua 5.4 files in <exe folder>/scripts (gtav_scripts_dir). Each runs as a
// coroutine on the game's main thread, inside one of the game's own script threads (from the
// PLAYER_PED_ID hook in pc_controls.cpp), once per frame, and calls commands by name:
//
//   local ped = N.PLAYER_PED_ID()
//   local x, y, z = Nv.GET_ENTITY_COORDS(ped, true)
//   wait(1000)
//
// See docs/SCRIPTING.md for the API.
#pragma once

#include <cstdint>

struct PPCContext;

namespace gtav::script {

// Once per game frame, from the frame-pacing hook (main thread).
void NoteFrame();

// From inside a game script command (main thread, a live script thread): runs the Lua scripts,
// at most once per game frame.
void OnScriptThread(PPCContext& ctx, uint8_t* base);

// A script asked for the mouse cursor (mouse.release()): the renderer stops mouse look and shows
// the system cursor until it calls mouse.capture() (or stops). Any thread.
bool WantsCursor();

}  // namespace gtav::script
