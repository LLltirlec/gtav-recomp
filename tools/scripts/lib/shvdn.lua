-- shvdn.lua: a ScriptHookVDotNet-like layer over the game's script commands, so C# mods port
-- to Lua almost line by line.
--
--   local S = require("shvdn")
--   local me = S.Game.Player.Character          -- a Ped
--   me.Health = 200
--   local car = S.World.CreateVehicle("adder", me.Position + me.ForwardVector * 5.0, me.Heading)
--   S.UI.Notify("Spawned an ~g~Adder")
--
-- Objects are Lua tables with properties (get/set) like SHVDN's: Entity, Ped, Vehicle, Player,
-- Vector3, Model, Blip. Only commands the Xbox 360 build has are used.

local S = {}

--- Vector3 -------------------------------------------------------------------------------------

local Vector3 = {}
Vector3.__index = Vector3
local function V(x, y, z) return setmetatable({X = x or 0.0, Y = y or 0.0, Z = z or 0.0}, Vector3) end
Vector3.new = V
Vector3.Zero = V(0, 0, 0)
Vector3.__add = function(a, b) return V(a.X + b.X, a.Y + b.Y, a.Z + b.Z) end
Vector3.__sub = function(a, b) return V(a.X - b.X, a.Y - b.Y, a.Z - b.Z) end
Vector3.__unm = function(a) return V(-a.X, -a.Y, -a.Z) end
Vector3.__mul = function(a, b)
  if type(a) == "number" then a, b = b, a end
  return V(a.X * b, a.Y * b, a.Z * b)
end
Vector3.__div = function(a, b) return V(a.X / b, a.Y / b, a.Z / b) end
Vector3.__eq = function(a, b) return a.X == b.X and a.Y == b.Y and a.Z == b.Z end
Vector3.__tostring = function(a) return string.format("X:%.2f Y:%.2f Z:%.2f", a.X, a.Y, a.Z) end
function Vector3:Length() return math.sqrt(self.X * self.X + self.Y * self.Y + self.Z * self.Z) end
function Vector3:DistanceTo(o) return (self - o):Length() end
function Vector3:DistanceTo2D(o) return math.sqrt((self.X - o.X) ^ 2 + (self.Y - o.Y) ^ 2) end
function Vector3:Normalized()
  local l = self:Length()
  return l > 0 and self / l or V(0, 0, 0)
end
function Vector3:Around(radius)
  local a = math.random() * 2 * math.pi
  return V(self.X + math.cos(a) * radius, self.Y + math.sin(a) * radius, self.Z)
end
S.Vector3 = Vector3

local function unpackv(v) return v.X + 0.0, v.Y + 0.0, v.Z + 0.0 end
local function vec(x, y, z) return V(x, y, z) end

--- objects with properties --------------------------------------------------------------------

-- class{get = {Prop = fn(self)}, set = {Prop = fn(self, v)}, methods...}, with a base class.
local function class(base)
  local c = {get = {}, set = {}}
  c.__index = function(self, k)
    local cls = getmetatable(self)
    while cls do
      local g = rawget(cls, "get")[k]
      if g then return g(self) end
      local m = rawget(cls, k)
      if m ~= nil and k ~= "get" and k ~= "set" then return m end
      cls = rawget(cls, "base")
    end
  end
  c.__newindex = function(self, k, v)
    local cls = getmetatable(self)
    while cls do
      local s = rawget(cls, "set")[k]
      if s then return s(self, v) end
      cls = rawget(cls, "base")
    end
    rawset(self, k, v)
  end
  c.__eq = function(a, b) return a.Handle == b.Handle end
  c.base = base
  return c
end

--- Model ---------------------------------------------------------------------------------------

local Model = class()
function Model.new(m) return setmetatable({Hash = type(m) == "string" and joaat(m) or m}, Model) end
Model.get.IsValid = function(self) return Nb.IS_MODEL_VALID(self.Hash) end
Model.get.IsInCdImage = function(self) return Nb.IS_MODEL_IN_CDIMAGE(self.Hash) end
Model.get.IsLoaded = function(self) return Nb.HAS_MODEL_LOADED(self.Hash) end
Model.get.IsVehicle = function(self) return Nb.IS_MODEL_A_VEHICLE(self.Hash) end
-- Waits (in a script coroutine) until loaded; false after timeout ms.
function Model:Request(timeout)
  N.REQUEST_MODEL(self.Hash)
  local t0 = game.time()
  while not Nb.HAS_MODEL_LOADED(self.Hash) do
    if timeout and game.time() - t0 > timeout then return false end
    wait(0)
  end
  return true
end
function Model:MarkAsNoLongerNeeded() N.SET_MODEL_AS_NO_LONGER_NEEDED(self.Hash) end
S.Model = Model
local function model(m) return getmetatable(m) == Model and m or Model.new(m) end

--- Entity / Ped / Vehicle ------------------------------------------------------------------------

local Entity = class()
S.Entity = Entity
Entity.get.Position = function(self) return vec(Nv.GET_ENTITY_COORDS(self.Handle, true)) end
Entity.set.Position = function(self, v)
  local x, y, z = unpackv(v)
  N.SET_ENTITY_COORDS(self.Handle, x, y, z, false, false, false, false)
end
Entity.get.Heading = function(self) return Nf.GET_ENTITY_HEADING(self.Handle) end
Entity.set.Heading = function(self, h) N.SET_ENTITY_HEADING(self.Handle, h + 0.0) end
Entity.get.Health = function(self) return N.GET_ENTITY_HEALTH(self.Handle) end
Entity.set.Health = function(self, v) N.SET_ENTITY_HEALTH(self.Handle, v) end
Entity.get.MaxHealth = function(self) return N.GET_ENTITY_MAX_HEALTH(self.Handle) end
Entity.set.MaxHealth = function(self, v) N.SET_ENTITY_MAX_HEALTH(self.Handle, v) end
Entity.get.IsDead = function(self) return Nb.IS_ENTITY_DEAD(self.Handle) end
Entity.get.IsAlive = function(self) return not Nb.IS_ENTITY_DEAD(self.Handle) end
Entity.get.Velocity = function(self) return vec(Nv.GET_ENTITY_VELOCITY(self.Handle)) end
Entity.set.Velocity = function(self, v)
  local x, y, z = unpackv(v)
  N.SET_ENTITY_VELOCITY(self.Handle, x, y, z)
end
Entity.get.ForwardVector = function(self) return vec(Nv.GET_ENTITY_FORWARD_VECTOR(self.Handle)) end
Entity.get.Model = function(self) return Model.new(N.GET_ENTITY_MODEL(self.Handle)) end
Entity.get.IsVisible = function(self) return Nb.IS_ENTITY_VISIBLE(self.Handle) end
Entity.set.IsVisible = function(self, v) N.SET_ENTITY_VISIBLE(self.Handle, v and true or false) end
Entity.set.IsInvincible = function(self, v) N.SET_ENTITY_INVINCIBLE(self.Handle, v and true or false) end
Entity.set.IsPersistent = function(self, v) N.SET_ENTITY_AS_MISSION_ENTITY(self.Handle, v and true or false, true) end
Entity.set.FreezePosition = function(self, v) N.FREEZE_ENTITY_POSITION(self.Handle, v and true or false) end
Entity.get.IsInWater = function(self) return Nb.IS_ENTITY_IN_WATER(self.Handle) end
Entity.get.HeightAboveGround = function(self) return Nf.GET_ENTITY_HEIGHT_ABOVE_GROUND(self.Handle) end
function Entity:Exists() return self.Handle ~= 0 and Nb.DOES_ENTITY_EXIST(self.Handle) end
function Entity:GetOffsetInWorldCoords(off)
  local x, y, z = unpackv(off)
  return vec(Nv.GET_OFFSET_FROM_ENTITY_IN_WORLD_COORDS(self.Handle, x, y, z))
end
function Entity:IsNearEntity(other, dist) return self.Position:DistanceTo(other.Position) <= dist end
function Entity:AddBlip()
  return S.Blip.wrap(N.ADD_BLIP_FOR_ENTITY(self.Handle))
end
function Entity:MarkAsNoLongerNeeded()
  local h = native.ref(self.Handle)
  N.SET_ENTITY_AS_NO_LONGER_NEEDED(h)
end
function Entity:Delete()
  N.SET_ENTITY_AS_MISSION_ENTITY(self.Handle, true, true)
  local h = native.ref(self.Handle)
  N.DELETE_ENTITY(h)
end

local Ped = class(Entity)
S.Ped = Ped
local Vehicle = class(Entity)
S.Vehicle = Vehicle
local function ped(h) return h ~= 0 and setmetatable({Handle = h}, Ped) or nil end
local function vehicle(h) return h ~= 0 and setmetatable({Handle = h}, Vehicle) or nil end
Ped.wrap, Vehicle.wrap = ped, vehicle

Ped.get.IsInVehicle = function(self) return Nb.IS_PED_IN_ANY_VEHICLE(self.Handle, false) end
Ped.get.CurrentVehicle = function(self)
  if not Nb.IS_PED_IN_ANY_VEHICLE(self.Handle, false) then return nil end
  return vehicle(N.GET_VEHICLE_PED_IS_IN(self.Handle, false))
end
Ped.get.LastVehicle = function(self) return vehicle(N.GET_VEHICLE_PED_IS_IN(self.Handle, true)) end
Ped.get.Armor = function(self) return N.GET_PED_ARMOUR(self.Handle) end
Ped.set.Armor = function(self, v) N.SET_PED_ARMOUR(self.Handle, v) end
Ped.get.IsPlayer = function(self) return Nb.IS_PED_A_PLAYER(self.Handle) end
Ped.get.IsShooting = function(self) return Nb.IS_PED_SHOOTING(self.Handle) end
Ped.get.IsRagdoll = function(self) return Nb.IS_PED_RAGDOLL(self.Handle) end
Ped.get.IsOnFoot = function(self) return Nb.IS_PED_ON_FOOT(self.Handle) end
Ped.get.IsInCombat = function(self) return Nb.IS_PED_IN_COMBAT(self.Handle, 0) end
Ped.set.CanRagdoll = function(self, v) N.SET_PED_CAN_RAGDOLL(self.Handle, v and true or false) end
Ped.set.BlockPermanentEvents = function(self, v) N.SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(self.Handle, v and true or false) end
Ped.set.RelationshipGroup = function(self, g) N.SET_PED_RELATIONSHIP_GROUP_HASH(self.Handle, g) end
Ped.get.RelationshipGroup = function(self) return N.GET_PED_RELATIONSHIP_GROUP_HASH(self.Handle) end
function Ped:IsInVehicleOf(v) return Nb.IS_PED_IN_VEHICLE(self.Handle, v.Handle, false) end
function Ped:SetIntoVehicle(v, seat) N.SET_PED_INTO_VEHICLE(self.Handle, v.Handle, seat or -1) end
function Ped:GiveWeapon(name, ammo, equip)
  N.GIVE_WEAPON_TO_PED(self.Handle, type(name) == "string" and joaat(name) or name, ammo or 250, false, equip ~= false)
end
function Ped:RemoveAllWeapons() N.REMOVE_ALL_PED_WEAPONS(self.Handle, true) end
function Ped:Kill() N.SET_ENTITY_HEALTH(self.Handle, 0) end
function Ped:Resurrect() N.RESURRECT_PED(self.Handle) end
-- A few AI tasks, by SHVDN's names.
Ped.Task = nil
local Tasks = {}
Tasks.__index = Tasks
Ped.get.Task = function(self) return setmetatable({ped = self.Handle}, Tasks) end
function Tasks:ClearAll() N.CLEAR_PED_TASKS(self.ped) end
function Tasks:ClearAllImmediately() N.CLEAR_PED_TASKS_IMMEDIATELY(self.ped) end
function Tasks:HandsUp(ms) N.TASK_HANDS_UP(self.ped, ms or -1, 0, -1, false) end
function Tasks:FightAgainst(target) N.TASK_COMBAT_PED(self.ped, target.Handle, 0, 16) end
function Tasks:FleeFrom(target) N.TASK_SMART_FLEE_PED(self.ped, target.Handle, 100.0, -1, false, false) end
function Tasks:WanderAround() N.TASK_WANDER_STANDARD(self.ped, 10.0, 10) end
function Tasks:GoTo(pos)
  local x, y, z = unpackv(pos)
  N.TASK_GO_STRAIGHT_TO_COORD(self.ped, x, y, z, 1.0, -1, 0.0, 0.0)
end
function Tasks:RunTo(pos)
  local x, y, z = unpackv(pos)
  N.TASK_GO_STRAIGHT_TO_COORD(self.ped, x, y, z, 3.0, -1, 0.0, 0.0)
end
function Tasks:LeaveVehicle(v, flags) N.TASK_LEAVE_VEHICLE(self.ped, v and v.Handle or 0, flags or 0) end
function Tasks:CruiseWithVehicle(v, speed, style)
  N.TASK_VEHICLE_DRIVE_WANDER(self.ped, v.Handle, (speed or 20.0) + 0.0, style or 786603)
end
function Tasks:VehicleChase(target) N.TASK_VEHICLE_CHASE(self.ped, target.Handle) end
function Tasks:EnterVehicle(v, seat)
  N.TASK_ENTER_VEHICLE(self.ped, v.Handle, -1, seat or -1, 1.0, 1, 0)
end

Vehicle.get.Speed = function(self) return Nf.GET_ENTITY_SPEED(self.Handle) end
Vehicle.get.EngineHealth = function(self) return Nf.GET_VEHICLE_ENGINE_HEALTH(self.Handle) end
Vehicle.set.EngineHealth = function(self, v) N.SET_VEHICLE_ENGINE_HEALTH(self.Handle, v + 0.0) end
Vehicle.get.BodyHealth = function(self) return Nf.GET_VEHICLE_BODY_HEALTH(self.Handle) end
Vehicle.get.Driver = function(self) return ped(N.GET_PED_IN_VEHICLE_SEAT(self.Handle, -1)) end
Vehicle.get.NumberPlate = function(self) return Ns.GET_VEHICLE_NUMBER_PLATE_TEXT(self.Handle) end
Vehicle.set.NumberPlate = function(self, t) N.SET_VEHICLE_NUMBER_PLATE_TEXT(self.Handle, t) end
Vehicle.set.IsEngineRunning = function(self, v) N.SET_VEHICLE_ENGINE_ON(self.Handle, v and true or false, true) end
Vehicle.set.SirenActive = function(self, v) N.SET_VEHICLE_SIREN(self.Handle, v and true or false) end
Vehicle.get.SirenActive = function(self) return Nb.IS_VEHICLE_SIREN_ON(self.Handle) end
function Vehicle:Repair() N.SET_VEHICLE_FIXED(self.Handle) end
function Vehicle:PlaceOnGround() N.SET_VEHICLE_ON_GROUND_PROPERLY(self.Handle) end
function Vehicle:IsSeatFree(seat) return Nb.IS_VEHICLE_SEAT_FREE(self.Handle, seat or -1) end
function Vehicle:CreatePedOnSeat(seat, m)
  m = model(m)
  if not m:Request(5000) then return nil end
  local p = ped(N.CREATE_PED_INSIDE_VEHICLE(self.Handle, 26, m.Hash, seat or -1, false, false))
  m:MarkAsNoLongerNeeded()
  return p
end

--- Player ------------------------------------------------------------------------------------

local Player = class()
S.Player = Player
Player.get.Character = function(self) return ped(N.GET_PLAYER_PED(self.Handle)) end
Player.get.WantedLevel = function(self) return N.GET_PLAYER_WANTED_LEVEL(self.Handle) end
Player.set.WantedLevel = function(self, v)
  N.SET_PLAYER_WANTED_LEVEL(self.Handle, v, false)
  N.SET_PLAYER_WANTED_LEVEL_NOW(self.Handle, false)
end
Player.set.IgnoredByPolice = function(self, v) N.SET_POLICE_IGNORE_PLAYER(self.Handle, v and true or false) end
Player.set.IgnoredByEveryone = function(self, v) N.SET_EVERYONE_IGNORE_PLAYER(self.Handle, v and true or false) end
Player.get.IsAiming = function(self) return Nb.IS_PLAYER_FREE_AIMING(self.Handle) end
function Player:GetTargetedEntity()
  local r = native.ref()
  if Nb.GET_ENTITY_PLAYER_IS_FREE_AIMING_AT(self.Handle, r) then return r:int() end
  return 0
end
Player.set.Invincible = function(self, v) N.SET_PLAYER_INVINCIBLE(self.Handle, v and true or false) end

--- Game ----------------------------------------------------------------------------------------

S.Game = setmetatable({}, {__index = function(_, k)
  if k == "Player" then return setmetatable({Handle = N.PLAYER_ID()}, Player) end
  if k == "GameTime" then return N.GET_GAME_TIMER() end
  if k == "IsPaused" then return Nb.IS_PAUSE_MENU_ACTIVE() end
end, __newindex = function(t, k, v)
  if k == "TimeScale" then N.SET_TIME_SCALE(v + 0.0) else rawset(t, k, v) end
end})
-- Keys: SHVDN's System.Windows.Forms.Keys names -> key.* names.
local keymap = {Return = "Return", Enter = "Return", Space = "Space", Escape = "Escape", Back = "Backspace",
  Tab = "Tab", Up = "Up", Down = "Down", Left = "Left", Right = "Right", ShiftKey = "Left Shift",
  LShiftKey = "Left Shift", RShiftKey = "Right Shift", ControlKey = "Left Ctrl", LControlKey = "Left Ctrl",
  RControlKey = "Right Ctrl", Menu = "Left Alt", Insert = "Insert", Delete = "Delete", Home = "Home",
  End = "End", PageUp = "PageUp", PageDown = "PageDown", Add = "Keypad +", Subtract = "Keypad -",
  Multiply = "Keypad *", Divide = "Keypad /", Decimal = "Keypad ."}
S.Keys = setmetatable({}, {__index = function(_, k)
  if keymap[k] then return keymap[k] end
  local d = k:match("^D(%d)$")
  if d then return d end
  local np = k:match("^NumPad(%d)$")
  if np then return "Keypad " .. np end
  return k  -- F1..F24, A..Z
end})
function S.Game.IsKeyPressed(k) return key.down(k) end
function S.Game.IsControlPressed(c) return Nb.IS_CONTROL_PRESSED(0, c) end
function S.Game.IsControlJustPressed(c) return Nb.IS_CONTROL_JUST_PRESSED(0, c) end
function S.Game.DisableControlThisFrame(c) N.DISABLE_CONTROL_ACTION(0, c, true) end
function S.Game.GenerateHash(name) return joaat(name) end

--- World ---------------------------------------------------------------------------------------

S.World = {}
function S.World.CreateVehicle(m, pos, heading)
  m = model(m)
  if not m:Request(5000) then return nil end
  local x, y, z = unpackv(pos)
  local v = vehicle(N.CREATE_VEHICLE(m.Hash, x, y, z, (heading or 0) + 0.0, false, false))
  m:MarkAsNoLongerNeeded()
  return v
end
function S.World.CreatePed(m, pos, heading)
  m = model(m)
  if not m:Request(5000) then return nil end
  local x, y, z = unpackv(pos)
  local p = ped(N.CREATE_PED(26, m.Hash, x, y, z, (heading or 0) + 0.0, false, false))
  m:MarkAsNoLongerNeeded()
  return p
end
-- Every ped / vehicle in the loaded world (the game's pools, through world.peds/vehicles).
function S.World.GetAllPeds()
  local out = {}
  for _, h in ipairs(world.peds()) do out[#out + 1] = ped(h) end
  return out
end
function S.World.GetAllVehicles()
  local out = {}
  for _, h in ipairs(world.vehicles()) do out[#out + 1] = vehicle(h) end
  return out
end
-- Every object (prop) in the loaded world; plain handles (no Prop class here yet).
function S.World.GetAllProps() return world.objects() end
local function nearby(list, wrap, pos, radius)
  local out, r2 = {}, radius * radius
  for _, h in ipairs(list) do
    local x, y, z = Nv.GET_ENTITY_COORDS(h, true)
    if (x - pos.X) ^ 2 + (y - pos.Y) ^ 2 + (z - pos.Z) ^ 2 <= r2 then out[#out + 1] = wrap(h) end
  end
  return out
end
function S.World.GetNearbyPeds(pos, radius)
  if getmetatable(pos) == Ped then pos = pos.Position end
  return nearby(world.peds(), ped, pos, radius)
end
function S.World.GetNearbyVehicles(pos, radius)
  if getmetatable(pos) == Ped or getmetatable(pos) == Vehicle then pos = pos.Position end
  return nearby(world.vehicles(), vehicle, pos, radius)
end
function S.World.CreateRandomPed(pos)
  local x, y, z = unpackv(pos)
  return ped(N.CREATE_RANDOM_PED(x, y, z))
end
function S.World.SetTime(h, m, s) N.SET_CLOCK_TIME(h, m or 0, s or 0) end
function S.World.SetWeather(name) N.SET_WEATHER_TYPE_NOW_PERSIST(name) end  -- "CLEAR", "RAIN", "THUNDER", ...
function S.World.ClearWeather() N.CLEAR_WEATHER_TYPE_PERSIST() end
function S.World.GetGroundHeight(pos)
  local z = native.ref()
  local x, y = pos.X + 0.0, pos.Y + 0.0
  if Nb.GET_GROUND_Z_FOR_3D_COORD(x, y, 1000.0, z) then return z:float() end
  return pos.Z
end
-- The map waypoint (blip sprite 8), or nil.
function S.World.GetWaypointPosition()
  local b = N.GET_FIRST_BLIP_INFO_ID(8)
  if b == 0 or not Nb.DOES_BLIP_EXIST(b) then return nil end
  return vec(Nv.GET_BLIP_INFO_ID_COORD(b))
end
-- The road point closest to pos (within max_d metres, default 80; otherwise pos itself).
-- (GET_NTH_CLOSEST_VEHICLE_NODE as called on PC returned nodes ~1.4 km away on the 360 build.)
function S.World.GetNextPositionOnStreet(pos, max_d)
  local out, heading = native.ref(), native.ref()
  local x, y, z = unpackv(pos)
  max_d = max_d or 80.0
  if Nb.GET_CLOSEST_VEHICLE_NODE_WITH_HEADING(x, y, z, out, heading, 1, 3.0, 0) then
    local p = vec(out:vec())
    if p:DistanceTo(pos) <= max_d then return p, heading:float() end
  end
  if Nb.GET_CLOSEST_VEHICLE_NODE(x, y, z, out, 1, 3.0, 0) then
    local p = vec(out:vec())
    if p:DistanceTo(pos) <= max_d then return p end
  end
  return pos
end
function S.World.AddExplosion(pos, kind, scale)
  local x, y, z = unpackv(pos)
  N.ADD_EXPLOSION(x, y, z, kind or 2, (scale or 1.0) + 0.0, true, false, 1.0)
end
function S.World.AddRelationshipGroup(name)
  local r = native.ref()
  N.ADD_RELATIONSHIP_GROUP(name, r)
  return r:int()
end
function S.World.SetRelationshipBetweenGroups(rel, a, b)
  N.SET_RELATIONSHIP_BETWEEN_GROUPS(rel, a, b)
  N.SET_RELATIONSHIP_BETWEEN_GROUPS(rel, b, a)
end
S.Relationship = {Companion = 0, Respect = 1, Like = 2, Neutral = 3, Dislike = 4, Hate = 5}

--- Blip ----------------------------------------------------------------------------------------

local Blip = class()
S.Blip = Blip
function Blip.wrap(h) return setmetatable({Handle = h}, Blip) end
Blip.set.Sprite = function(self, v) N.SET_BLIP_SPRITE(self.Handle, v) end
Blip.set.Color = function(self, v) N.SET_BLIP_COLOUR(self.Handle, v) end
Blip.set.Scale = function(self, v) N.SET_BLIP_SCALE(self.Handle, v + 0.0) end
Blip.set.ShowRoute = function(self, v) N.SET_BLIP_ROUTE(self.Handle, v and true or false) end
Blip.set.IsFlashing = function(self, v) N.SET_BLIP_FLASHES(self.Handle, v and true or false) end
Blip.set.Name = function(self, text)
  N.BEGIN_TEXT_COMMAND_SET_BLIP_NAME("STRING")
  N.ADD_TEXT_COMPONENT_SUBSTRING_PLAYER_NAME(text)
  N.END_TEXT_COMMAND_SET_BLIP_NAME(self.Handle)
end
function Blip:Exists() return Nb.DOES_BLIP_EXIST(self.Handle) end
function Blip:Delete()
  local r = native.ref(self.Handle)
  N.REMOVE_BLIP(r)
end
function S.World.CreateBlip(pos, radius)
  local x, y, z = unpackv(pos)
  if radius then return Blip.wrap(N.ADD_BLIP_FOR_RADIUS(x, y, z, radius + 0.0)) end
  return Blip.wrap(N.ADD_BLIP_FOR_COORD(x, y, z))
end
S.BlipColor = {White = 0, Red = 1, Green = 2, Blue = 3, Yellow = 5}

--- UI ------------------------------------------------------------------------------------------

S.UI = {}
-- Long strings are split into 99-character pieces (the game's limit per text component).
local function components(text)
  text = tostring(text)
  for i = 1, #text, 99 do N.ADD_TEXT_COMPONENT_SUBSTRING_PLAYER_NAME(text:sub(i, i + 98)) end
end
function S.UI.Notify(text, blink)
  N.BEGIN_TEXT_COMMAND_THEFEED_POST("STRING")
  components(text)
  return N.END_TEXT_COMMAND_THEFEED_POST_TICKER(blink and true or false, true)
end
function S.UI.ShowSubtitle(text, ms)
  N.BEGIN_TEXT_COMMAND_PRINT("STRING")
  components(text)
  N.END_TEXT_COMMAND_PRINT(ms or 2500, true)
end
function S.UI.ShowHelpMessage(text, ms, beep)
  N.BEGIN_TEXT_COMMAND_DISPLAY_HELP("STRING")
  components(text)
  N.END_TEXT_COMMAND_DISPLAY_HELP(0, false, beep ~= false, ms or -1)
end
-- Text on screen this frame. x, y in 0..1 of the screen; font 0 (chalet) to 7.
function S.UI.DrawText(text, x, y, scale, r, g, b, a, font, centre, outline)
  N.SET_TEXT_FONT(font or 0)
  N.SET_TEXT_SCALE(0.0, (scale or 0.4) + 0.0)
  N.SET_TEXT_COLOUR(r or 255, g or 255, b or 255, a or 255)
  if centre then N.SET_TEXT_CENTRE(true) end
  if outline then N.SET_TEXT_OUTLINE() end
  N.BEGIN_TEXT_COMMAND_DISPLAY_TEXT("STRING")
  components(text)
  N.END_TEXT_COMMAND_DISPLAY_TEXT(x + 0.0, y + 0.0)
end
-- A rectangle this frame, centred at x, y, in 0..1 of the screen.
function S.UI.DrawRect(x, y, w, h, r, g, b, a)
  N.DRAW_RECT(x + 0.0, y + 0.0, w + 0.0, h + 0.0, r or 0, g or 0, b or 0, a or 255)
end

--- Function.Call(Hash.NAME, ...) as written in SHVDN mods ------------------------------------

S.Hash = setmetatable({}, {__index = function(_, k) return k end})
S.Function = {
  Call = function(h, ...) return native.call(h, ...) end,
  CallBool = function(h, ...) return native.callb(h, ...) end,
  CallFloat = function(h, ...) return native.callf(h, ...) end,
  CallVector = function(h, ...) return vec(native.callv(h, ...)) end,
  CallString = function(h, ...) return native.calls(h, ...) end,
}

return S
