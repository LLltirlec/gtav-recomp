-- query.lua: XPath-style queries over the game world.
--
--   local Q = require("query")
--   Q("//vehicle[@model='police'][@distance < 80]/driver")      -- drivers of police cars near you
--   Q("//ped[not(@dead)][@armed][@distance < 30]")               -- armed, alive peds close by
--   Q("//object[@model='prop_atm_01']")[1]                       -- the nearest ATM
--   Q("//vehicle[@speed > 30]")                                  -- fast vehicles (m/s)
--
-- The game keeps entities in flat pools, not a tree: the "tree" here is made of the relationships
-- between entities (a vehicle's driver and passengers, a ped's vehicle, attachments), walked as
-- steps. Results are handles, sorted by distance from the player, without duplicates.
--
-- Steps:   //ped  //vehicle  //object  //entity   (every entity of that kind in the loaded world)
--          /driver  /passengers  /occupants        (of vehicles)
--          /vehicle                                (the vehicle a ped is in)
--          /attached  /parent                      (attachment children / the entity attached to)
-- Filters: [@attr op value]  [@attr]  [not(@attr)]  [N]  [position() <= N]
--          op: = != < > <= >=; value: number, 'string' (models compare by name), true/false
-- Attributes: model, distance, health, dead, armed, speed, x, y, z, heading, mission, visible,
--             player (the player's ped), invehicle

local M = {}

local function me() return N.PLAYER_PED_ID() end

--- attributes ----------------------------------------------------------------------------------

local attrs = {}
attrs.model = function(e) return N.GET_ENTITY_MODEL(e) end
attrs.health = function(e) return N.GET_ENTITY_HEALTH(e) end
attrs.dead = function(e) return Nb.IS_ENTITY_DEAD(e) end
attrs.visible = function(e) return Nb.IS_ENTITY_VISIBLE(e) end
attrs.mission = function(e) return Nb.IS_ENTITY_A_MISSION_ENTITY(e) end
attrs.heading = function(e) return Nf.GET_ENTITY_HEADING(e) end
attrs.speed = function(e) return Nf.GET_ENTITY_SPEED(e) end
attrs.player = function(e) return e == me() end
attrs.armed = function(e) return Nb.IS_ENTITY_A_PED(e) and Nb.IS_PED_ARMED(e, 7) end
attrs.invehicle = function(e) return Nb.IS_ENTITY_A_PED(e) and Nb.IS_PED_IN_ANY_VEHICLE(e, false) end
attrs.x = function(e) local x = Nv.GET_ENTITY_COORDS(e, true) return x end
attrs.y = function(e) local _, y = Nv.GET_ENTITY_COORDS(e, true) return y end
attrs.z = function(e) local _, _, z = Nv.GET_ENTITY_COORDS(e, true) return z end
local px, py, pz = 0, 0, 0  -- the player's position for this query
attrs.distance = function(e)
  local x, y, z = Nv.GET_ENTITY_COORDS(e, true)
  return math.sqrt((x - px) ^ 2 + (y - py) ^ 2 + (z - pz) ^ 2)
end
M.attrs = attrs  -- add your own: M.attrs.name = function(handle) return value end

--- steps -----------------------------------------------------------------------------------------

local function all(kind)
  if kind == "ped" then return world.peds() end
  if kind == "vehicle" then return world.vehicles() end
  if kind == "object" then return world.objects() end
  if kind == "entity" then
    local out = {}
    for _, l in ipairs({world.peds(), world.vehicles(), world.objects()}) do
      for _, h in ipairs(l) do out[#out + 1] = h end
    end
    return out
  end
  error("query: unknown kind '" .. kind .. "' (ped, vehicle, object, entity)")
end

local function seats(v, with_driver)
  local out = {}
  local max = N.GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(v)
  for seat = with_driver and -1 or 0, max - 1 do
    local p = N.GET_PED_IN_VEHICLE_SEAT(v, seat)
    if p ~= 0 then out[#out + 1] = p end
  end
  return out
end

local steps = {}
steps.driver = function(e)
  if not Nb.IS_ENTITY_A_VEHICLE(e) then return {} end
  local p = N.GET_PED_IN_VEHICLE_SEAT(e, -1)
  return p ~= 0 and {p} or {}
end
steps.passengers = function(e) return Nb.IS_ENTITY_A_VEHICLE(e) and seats(e, false) or {} end
steps.occupants = function(e) return Nb.IS_ENTITY_A_VEHICLE(e) and seats(e, true) or {} end
steps.vehicle = function(e)
  if not (Nb.IS_ENTITY_A_PED(e) and Nb.IS_PED_IN_ANY_VEHICLE(e, false)) then return {} end
  return {N.GET_VEHICLE_PED_IS_IN(e, false)}
end
steps.parent = function(e)
  if not Nb.IS_ENTITY_ATTACHED(e) then return {} end
  local p = N.GET_ENTITY_ATTACHED_TO(e)
  return p ~= 0 and {p} or {}
end
local attached_cache
steps.attached = function(e)
  if not attached_cache then  -- child -> parent, once per query
    attached_cache = {}
    for _, l in ipairs({world.peds(), world.vehicles(), world.objects()}) do
      for _, h in ipairs(l) do
        if Nb.IS_ENTITY_ATTACHED(h) then
          local p = N.GET_ENTITY_ATTACHED_TO(h)
          attached_cache[p] = attached_cache[p] or {}
          table.insert(attached_cache[p], h)
        end
      end
    end
  end
  return attached_cache[e] or {}
end
M.steps = steps  -- add your own: M.steps.name = function(handle) return {handles} end

--- parsing -----------------------------------------------------------------------------------

local function parse_value(v)
  v = v:match("^%s*(.-)%s*$")
  if v == "true" then return true elseif v == "false" then return false end
  local str = v:match("^'(.*)'$") or v:match('^"(.*)"$')
  if str then return str end
  local n = tonumber(v)
  if n then return n end
  error("query: bad value '" .. v .. "'")
end

-- One filter's text -> a function(handle, position) -> bool.
local function parse_filter(f)
  f = f:match("^%s*(.-)%s*$")
  local n = tonumber(f)
  if n then return function(_, pos) return pos == n end end
  local op, num = f:match("^position%(%)%s*([<>=!]+)%s*(%d+)$")
  if op then
    num = tonumber(num)
    return function(_, pos)
      if op == "<=" then return pos <= num elseif op == "<" then return pos < num
      elseif op == ">=" then return pos >= num elseif op == ">" then return pos > num
      elseif op == "!=" then return pos ~= num else return pos == num end
    end, true
  end
  local negated, inner = false, f
  local body = f:match("^not%((.*)%)$")
  if body then negated, inner = true, body:match("^%s*(.-)%s*$") end
  local name, cmp, value = inner:match("^@([%w_]+)%s*([<>=!]+)%s*(.+)$")
  if not name then
    name = inner:match("^@([%w_]+)$")
    if not name then error("query: bad filter [" .. f .. "]") end
    cmp, value = "=", true
  else
    value = parse_value(value)
  end
  local get = attrs[name] or error("query: unknown attribute @" .. name)
  if name == "model" and type(value) == "string" then value = joaat(value) end
  local test = function(e)
    local a = get(e)
    if name == "model" then a = a & 0xFFFFFFFF; if type(value) == "number" then value = value & 0xFFFFFFFF end end
    if cmp == "=" or cmp == "==" then return a == value
    elseif cmp == "!=" then return a ~= value
    elseif cmp == "<" then return a < value elseif cmp == ">" then return a > value
    elseif cmp == "<=" then return a <= value elseif cmp == ">=" then return a >= value end
    error("query: bad operator " .. cmp)
  end
  if negated then return function(e) return not test(e) end end
  return test
end

-- "//vehicle[...]/driver[...]" -> {{axis = "all"|"child", name = ..., filters = {...}}, ...}
local cache = {}
local function compile(q)
  if cache[q] then return cache[q] end
  local parts, i = {}, 1
  while i <= #q do
    local axis
    if q:sub(i, i + 1) == "//" then axis, i = "all", i + 2
    elseif q:sub(i, i) == "/" then axis, i = "child", i + 1
    else error("query: expected / or // at " .. i .. " in " .. q) end
    local name = q:match("^[%w_]+", i)
    if not name then error("query: expected a name at " .. i .. " in " .. q) end
    i = i + #name
    local filters = {}
    while q:sub(i, i) == "[" do
      local depth, j = 0, i
      repeat
        local c = q:sub(j, j)
        if c == "[" then depth = depth + 1 elseif c == "]" then depth = depth - 1 end
        j = j + 1
      until depth == 0 or j > #q
      if depth ~= 0 then error("query: unclosed [ in " .. q) end
      local fn, positional = parse_filter(q:sub(i + 1, j - 2))
      filters[#filters + 1] = {fn = fn, positional = positional or tonumber(q:sub(i + 1, j - 2)) ~= nil}
      i = j
    end
    if axis == "child" and not steps[name] then error("query: unknown step /" .. name) end
    parts[#parts + 1] = {axis = axis, name = name, filters = filters}
  end
  cache[q] = parts
  return parts
end

--- evaluation --------------------------------------------------------------------------------

local function sort_by_distance(list)
  local d = {}
  for _, h in ipairs(list) do d[h] = attrs.distance(h) end
  table.sort(list, function(a, b) return d[a] < d[b] end)
end

local function run(q)
  px, py, pz = Nv.GET_ENTITY_COORDS(me(), true)
  attached_cache = nil
  local current
  for _, part in ipairs(compile(q)) do
    local next_set, seen = {}, {}
    local sources = part.axis == "all" and {all(part.name)} or {}
    if part.axis == "child" then
      for _, e in ipairs(current) do sources[#sources + 1] = steps[part.name](e) end
    end
    for _, list in ipairs(sources) do
      for _, h in ipairs(list) do
        if h ~= 0 and not seen[h] and Nb.DOES_ENTITY_EXIST(h) then seen[h] = true next_set[#next_set + 1] = h end
      end
    end
    sort_by_distance(next_set)
    for _, f in ipairs(part.filters) do
      local kept = {}
      for pos, h in ipairs(next_set) do
        if f.fn(h, pos) then kept[#kept + 1] = h end
      end
      next_set = kept
    end
    current = next_set
  end
  return current or {}
end

M.query = run
M.first = function(q) return run(q)[1] end
setmetatable(M, {__call = function(_, q) return run(q) end})
return M
