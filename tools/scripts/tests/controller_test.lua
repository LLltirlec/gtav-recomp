-- controller_test.lua: the pad API, the controller side of menu.lua (Mods menu, shortcuts) and
-- storage. Run alone with --gtav_scripts_test=true and an input script that holds RB for 0.5 s
-- every 3 s (tools/scripts/tests/input_rb.txt), twice: the second run checks what the first saved.
-- Logs PASS/FAIL lines and "controller test done: N failure(s)".
local Menu = require("menu")
local failures = 0
local function check(name, ok, detail)
  if not ok then failures = failures + 1 end
  log((ok and "PASS " or "FAIL ") .. name .. (detail ~= nil and (": " .. tostring(detail)) or ""))
end

local root = Menu.new("Controller test")
local hits = 0
root:Action("Hit", function() hits = hits + 1 end)
local function step(n) for _ = 1, n or 1 do Menu.Update(nil, root) wait(0) end end
local function press(...)
  local b = {...}
  for _, x in ipairs(b) do pad.inject(x, true) end
  step(3)
  for i = #b, 1, -1 do pad.inject(b[i], false) end
  step(3)
end
local function hold_press(held, b) pad.inject(held, true) step(2) press(b) pad.inject(held, false) step(2) end
local function release_all() for _, b in ipairs({"RB", "LB", "A", "B", "Up", "Down", "Left", "Right"}) do pad.inject(b, false) end end

while Nb.GET_IS_LOADING_SCREEN_ACTIVE() or not Nb.IS_SCREEN_FADED_IN() do step() end
step(300)

-- 1. Storage from the previous run.
local runs = storage.get("runs", 0)
log("previous runs: " .. runs)
if runs > 0 then
  check("storage kept the run count", runs >= 1, runs)
  check("storage kept a string with a tab and a newline", storage.get("text") == "a\tb\nc", storage.get("text"))
  check("storage kept a float and a boolean", storage.get("f") == 1.5 and storage.get("yes") == true)
  check("the shortcut set last run is still set", Menu.Shortcut("controller_test.lua", "Off") == "RB + Left",
    Menu.Shortcut("controller_test.lua", "Off"))
end
storage.set("runs", runs + 1)
storage.set("text", "a\tb\nc")
storage.set("f", 1.5)
storage.set("yes", true)
storage.set("gone", "x") storage.set("gone", nil)
check("storage.set(nil) removes a key", storage.get("gone", "default") == "default")
check("a missing key gives the default", storage.get("missing", 42) == 42)

-- 2. The real controller path: the input script's RB.
check("a controller is connected", pad.connected())
local seen, t0 = false, game.time()
while game.time() - t0 < 8000 and not seen do seen = pad.down("RB") step() end
check("RB from the input script reaches pad.down", seen)
local lt = pad.trigger("left")
check("pad.trigger returns 0..1", lt >= 0 and lt <= 1, lt)
local x, y = pad.stick("left")
check("pad.stick returns two numbers in -1..1", math.abs(x) <= 1 and math.abs(y) <= 1)
check("unknown button names raise an error", not pcall(pad.down, "Turbo"))

-- 3. The Mods menu (injected presses; wait until the input script's RB is up).
while pad.down("RB") do step() end
release_all()
Menu.SetShortcut("controller_test.lua", "Off")
hold_press("RB", "Right")
check("RB + D-pad Right opens the Mods menu", Menu.Active() == "Mods", Menu.Active())
press("A")  -- item 1: this script's menu
check("A opens this script's menu from the Mods menu", Menu.Active() == script_name(), Menu.Active())
press("A")
check("A selects inside it", hits == 1, hits)
press("B")
check("B at its root returns to the Mods menu", Menu.Active() == "Mods", Menu.Active())
press("Down") press("A")   -- Controller shortcuts
press("Down")              -- 1 Mods menu, 2 Controller test
press("Right")             -- Off -> RB + Left
check("the shortcut list saves the combo", Menu.Shortcut("controller_test.lua", "Off") == "RB + Left",
  Menu.Shortcut("controller_test.lua", "Off"))
press("B") press("B")
check("B closes the Mods menu", Menu.Active() == nil, Menu.Active())
while pad.down("RB") do step() end
hold_press("RB", "Left")
check("the new shortcut opens this script's menu", Menu.Active() == script_name(), Menu.Active())
hold_press("RB", "Left")
check("and closes it", Menu.Active() == nil, Menu.Active())
release_all()
step(90)  -- storage is written within a second
log("controller test done: " .. failures .. " failure(s)")
