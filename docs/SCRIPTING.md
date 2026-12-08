# Lua scripts

The game runs Lua 5.4 scripts from the `scripts` folder next to `gtav_fast` (or the folder in
`gtav_scripts_dir`). They call the game's own script commands (natives), the way ScriptHook V mods
do on PC. Turn them off with `--gtav_scripts=false`.

- Every `.lua` file in the folder is a script. Each one runs as its own coroutine on the game's main
  thread, once per frame, inside one of the game's script threads.
- Scripts are reloaded when you save them, and new files start on their own (checked every second).
- A script error is written to the log (`[script NAME] failed: ...` with a traceback) and stops only
  that script.
- A script that runs for more than a second without `wait()` is stopped, so a mistake can't freeze
  the game.
- If the game crashes inside a script command, the next start disables the script that called it
  and says why: a notification, the log, and `scripts/quarantine.txt`. The script comes back when
  its file changes, or when you delete its line. (`scripts/.crash_guard` is a small memory-mapped
  journal of the command in flight, which survives the crash.)
- Scripts can't touch files or run programs. They only get Lua's base, `coroutine`, `string`,
  `table`, `math` and `utf8` libraries, without `io`, `os`, `package` or `debug`. (`storage`
  keeps a few settings for them in one small file each, which they don't name.)

## Example

```lua
-- scripts/night_car.lua: F5 makes it midnight and puts an Adder next to you.
function tick()
  if key.pressed("F5") then
    N.SET_CLOCK_TIME(0, 0, 0)
    local ped = PLAYER.PLAYER_PED_ID()
    local x, y, z = Nv.GET_ENTITY_COORDS(ped, true)
    local model = joaat("adder")
    N.REQUEST_MODEL(model)
    while not Nb.HAS_MODEL_LOADED(model) do wait(0) end
    N.CREATE_VEHICLE(model, x + 3.0, y, z, 0.0, false, false)
    N.SET_MODEL_AS_NO_LONGER_NEEDED(model)
  end
end
```

A script's main chunk runs first. It can loop forever with `wait()` in the loop, ScriptHook style.
If the main chunk returns and the script defines a global `tick` function, `tick` is then called
every frame. `tick` may also `wait()`.

## Calling script commands

Commands are found by name in the game's own command table: the hash is joaat of the lower-case
name, as in the Xbox 360 version. Names are the real command names (for example
`GET_ENTITY_COORDS`). Community placeholder names that start with `_` only work if they are the
real name.

| Call | Returns |
|---|---|
| `N.NAME(...)` | integer (handles, ints, hashes) |
| `Nf.NAME(...)` | float |
| `Nb.NAME(...)` | boolean |
| `Nv.NAME(...)` | x, y, z (Vector3 results) |
| `Ns.NAME(...)` | string (`const char*` results) |
| `PLAYER.NAME(...)`, `ENTITY.NAME(...)`, ... | ScriptHook V namespaces: the type from `native.sig`, otherwise integer |
| `native.call(name_or_hash, ...)` | integer (`callf`, `callb`, `callv`, `calls` for the other types) |

Arguments:
- Lua integers are passed as ints, and Lua floats (`1.0`, `x + 0.5`) as floats.
- Booleans become 0 or 1, `nil` becomes 0, and strings are passed as `const char*`.
- Vector3 arguments are three separate floats.

Write `5.0`, not `5`, for a float argument, or declare the command's types with `native.sig`.

Out parameters (`int*`, `float*`, `BOOL*`, `Vector3*`) use `native.ref()`:

```lua
local z = native.ref()
if Nb.GET_GROUND_Z_FOR_3D_COORD(x, y, 1000.0, z) then log("ground at", z:float()) end
-- also z:int(), z:bool(), z:vec() (three floats); native.ref(1.5) / native.ref(3) set a start value
```

`native.sig("NAME", "r:args")` gives a command its types:
- `r` is the return type: `i`, `f`, `b`, `v`, `s` or `-` (nothing).
- `args` are the argument types, one letter each: `i`, `f`, `b`, `s` or `p` (a `native.ref`).

With a signature, `5` is passed as a float where the command takes a float, and namespace calls
return the declared type. This lets a compatibility file make ScriptHook-style scripts run
unchanged. The game ships no such list.

- `native.exists(name)` is true if this version of the game has the command.
- `native.hash(name)` and `joaat(name)` give the signed 32-bit joaat hash.
- `native.count()` is the number of commands in the table.

A command that this version doesn't have raises a Lua error. The 360 build predates commands added
in later PC updates.

## Finding entities: queries

`require("query")` gives XPath-style queries over the world. The game keeps entities in flat pools,
so the "tree" is the relationships between them: a vehicle's driver and passengers, a ped's
vehicle, and attachments. Results are handles, nearest first.

```lua
local Q = require("query")
Q("//vehicle[@model='police'][@distance < 80]/driver")   -- drivers of nearby police cars
Q("//ped[not(@dead)][@armed][@distance < 30]")            -- armed peds close by
Q("//object[@model='prop_atm_01']")[1]                    -- the nearest ATM
Q("//vehicle[position() <= 3]")                           -- the three nearest vehicles
```

- Kinds: `//ped`, `//vehicle`, `//object`, `//entity`.
- Steps: `/driver`, `/passengers`, `/occupants`, `/vehicle`, `/attached`, `/parent`.
- Filters: `[@attr op value]`, `[@attr]`, `[not(@attr)]`, `[N]`, `[position() <= N]`, where `op` is
  one of `= != < > <= >=`.
- Attributes: `model` (compares by name), `distance`, `health`, `dead`, `armed`, `speed`,
  `x`/`y`/`z`, `heading`, `mission`, `visible`, `player`, `invehicle`.
- Add your own through `Q.attrs.name = function(h) ... end` and `Q.steps.name = function(h) return {...} end`.

## Other functions

| Function | |
|---|---|
| `wait(ms)` / `WAIT(ms)` | pause this script; `wait(0)` = until the next frame |
| `key.down(name)`, `key.pressed(name)`, `key.released(name)` | keyboard state; names as SDL's: `"F5"`, `"A"`, `"Left Shift"`, `"Keypad 5"`, `"Space"` |
| `mouse.pos()` | cursor position, x and y in 0..1 of the window |
| `mouse.down(b)`, `mouse.pressed(b)`, `mouse.released(b)` | `"left"`, `"right"`, `"middle"` (phones: a tap is `"left"`) |
| `mouse.wheel()` | wheel movement this frame (+ up) |
| `mouse.release()`, `mouse.capture()`, `mouse.is_free()` | show the system cursor instead of mouse look (a menu), and give it back |
| `require(name)` | `scripts/lib/name.lua`, loaded once (`shvdn`, `menu`, ...) |
| `key.any()` | true while any key is held |
| `key.inject(name, down)` | tests only (`--gtav_scripts_test=true`): press keys for scripts |
| `pad.down(b)`, `pad.pressed(b)`, `pad.released(b)` | controller buttons: `"A"`, `"B"`, `"X"`, `"Y"`, `"LB"`, `"RB"`, `"LT"`, `"RT"`, `"Back"`, `"Start"`, `"LS"`, `"RS"`, `"Up"`, `"Down"`, `"Left"`, `"Right"` (the D-pad) |
| `pad.stick("left"/"right")`, `pad.trigger("left"/"right")` | stick x, y in -1..1 (up is +); trigger 0..1 |
| `pad.connected()`, `pad.inject(b, down)` | a controller is there; tests only: press buttons for scripts |
| `storage.get(key, default)`, `storage.set(key, value)` | settings that last between sessions: strings, numbers, booleans (`nil` removes) |
| `storage.get_shared(...)`, `storage.set_shared(...)` | the same, shared by every script |
| `log(...)` / `print(...)` | a line in the game log, tagged with the script's name |
| `game.frame()`, `game.time()` | the game frame counter; milliseconds since the scripts started |
| `world.peds()`, `world.vehicles()`, `world.objects()` | handles of every ped / vehicle / object in the loaded world (the game's pools; ~0.01 ms) |
| `game.host()` | the long-lived game script the Lua scripts run inside this frame |
| `game.platform()` | `"windows"`, `"linux"`, `"macos"`, `"ios"` or `"android"` (phones: touch only) |
| `script_name()` | this script's file name |

## Things to know

- Scripts run inside a long-lived game script (`main_persistent`, `main`, the controllers; the list
  is in `gtav_scripts_hosts`), so the entities they create belong to a script that runs all game
  long and aren't cleaned up early. `game.host()` names this frame's host. Release entities you no
  longer need (`SET_ENTITY_AS_NO_LONGER_NEEDED`, `SET_PED_AS_NO_LONGER_NEEDED`, ...).
- Changes a script makes (money, stats, mission flags) are saved with your game. Keep a backup save.
- A command called with wrong arguments can crash the game, exactly as it would on PC.
- Windows reads keys with `GetAsyncKeyState`: letters, digits, `F1`-`F24` and the common named keys.
- `pad` is player 1's controller as the game sees it (every connected pad, with the controller
  remap), read before the game's controls are applied, so it works while a menu disables them. In
  keyboard/mouse mode keys also arrive as pad buttons (Q is RB, E is D-pad Right, Space is A, ...):
  ignore the pad while `key.any()` is true, as `menu.lua` does.
- `storage` writes `scripts/settings/<script>.txt` (and `_shared.txt`) within a second of a
  change. It is the only file a script can write: at most 256 keys, values up to 4 KB.

## Picking keys

Scripts see every key, but so do the game and the runtime, so a key that is already used does both
things. Taken by default:

- The game's keyboard controls (F1 > Controls; `gtav/src/native/controls.cpp`): WASD, QERFGHCVXZ,
  1-9, Space, Shift, Control, Alt (character wheel), Tab, CapsLock, Return, Backspace, Escape, P,
  arrows, Home, Insert, Delete, PageUp/PageDown, the brackets, Numpad 4-9 (aircraft, submarines)
  and F5-F7 (switch to Michael, Franklin, Trevor).
- The runtime: F1 (settings), F8 (replay), F9 and N (frame dump, ~350 MB each), F10 and M
  (screenshot), F11 (fullscreen).

Free: F2-F4, F12, B, I, J, K, L, O, T, U, Y, End, 0, the other numpad keys (the examples use F2,
F3, F4, F12, O, K, L, J, B, Y, U, T and End between them). Players can rebind
the game's controls, so make your keys settings at the top of the script. On Mac keyboards the
F-keys are brightness, Mission Control, volume and so on unless the player holds fn (or turns on
"Use F1, F2, etc. keys as standard function keys"); a letter key avoids that.

## Controller

Every menu made with `menu.lua` also works with a controller, with nothing to add to the script:

- RB + D-pad Right opens the Mods menu: one entry per script that has a menu, and Controller
  shortcuts, where each script's menu can get its own combo (a held LB or RB plus a D-pad
  direction). The choices are saved. The Mods menu's own combo can be changed there too.
- In a menu: D-pad up/down chooses (held: repeats), left/right changes a list, A selects, B goes
  back. B at the top of a menu opened from the Mods menu returns to it.
- The combos only count while no key or mouse button is held, because the keyboard also arrives
  as pad buttons in keyboard/mouse mode. RB + Back is the runtime's settings menu.
- The game still sees a combo's buttons for that one press (RB takes cover, D-pad Up is the
  phone), as with any controller shortcut.

`tools/scripts/tests/controller_test.lua` tests this with injected presses and the input script
`tools/scripts/tests/input_rb.txt` (`--input_script`).

## Libraries

Copy `tools/scripts/lib/*.lua` into `scripts/lib/` to use the included compatibility,
menu and world-query libraries in your own scripts.

## Commands known to crash the Xbox 360 build

Some commands that are safe on PC crash this build, which takes the game down rather than raising
a Lua error. Avoid them, or use the safe alternative listed.

| Command | Seen | Use instead |
|---|---|---|
| `SET_VEHICLE_DAMAGE` (random offsets, damage 1000-10000) | guest read of 0xE4 straight away | `SET_VEHICLE_BODY_HEALTH`, `SET_VEHICLE_ENGINE_HEALTH`, `SMASH_VEHICLE_WINDOW`, `SET_VEHICLE_TYRE_BURST` |

Commands with `Vector3*` out-parameters (`GET_CLOSEST_VEHICLE_NODE`, `GET_SAFE_COORD_FOR_PED`, ...)
write through the game's own vector copy-back, which the host performs after each call, so
`native.ref()` vectors hold the result. (Early versions of the host skipped it: those commands
returned true with 0,0,0.)

Passing a handle for an entity that no longer exists can also crash. Check `DOES_ENTITY_EXIST`
before calling commands on entities you didn't just create.
