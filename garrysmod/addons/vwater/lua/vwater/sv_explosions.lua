-- Vanilla Water, server side: where explosions go off over or in water.
--
-- Clients are not told of explosions, so the server reports those near water to the players
-- who can hear them, and cl_ripples.lua turns them into a blast wave, foam and a splash. Seen:
-- env_explosion (made by grenades, rockets, barrels and the like in the engine, and by maps
-- and addons) and util.BlastDamage. Another addon's explosion can be reported with
-- VWater.Explosion(pos, damage).
--
-- A report is the point and the power: 1 for 100 damage, up to 4.

util.AddNetworkString("vwater_blasts")

VWater = VWater or {}

local LIQUID = bit.bor(CONTENTS_WATER, CONTENTS_SLIME)
local MAX_BLASTS = 7  -- one message's blasts
local REACH = 130     -- how far over water a blast of power 1 still shows (cl_ripples.lua: R.Blast)

local queue, recent = {}, {}

local function send()
	local n = math.min(#queue, MAX_BLASTS)
	if n == 0 then return end
	local rf = RecipientFilter()
	net.Start("vwater_blasts", true)
	net.WriteUInt(n, 3)
	for i = 1, n do
		local q = queue[i]
		net.WriteVector(q.pos)
		net.WriteUInt(q.power, 8)
		rf:AddPAS(q.pos)
	end
	if game.SinglePlayer() then net.Broadcast() else net.Send(rf) end
	queue = {}
end

local function powerOf(damage)
	damage = tonumber(damage) or 0
	if damage <= 0 then damage = 100 end  -- (what env_explosion makes of none)
	return math.Clamp(math.sqrt(damage / 100), 0.5, 4)
end

-- An explosion of `damage` at pos.
function VWater.Explosion(pos, damage)
	if not isvector(pos) then return end
	local now = CurTime()
	-- the same explosion seen twice (an addon that makes an env_explosion and a BlastDamage)
	for i = #recent, 1, -1 do
		local r = recent[i]
		if now - r.t > 0.2 then table.remove(recent, i)
		elseif r.pos:DistToSqr(pos) < 48 * 48 then return end
	end
	recent[#recent + 1] = { pos = pos, t = now }
	local p = powerOf(damage)
	if #queue >= MAX_BLASTS then return end
	-- only near water: in it, or over it within reach
	if bit.band(util.PointContents(pos), LIQUID) == 0 then
		local w = util.TraceLine({ start = pos, endpos = pos - Vector(0, 0, REACH * p), mask = LIQUID })
		if not w.Hit then return end
	end
	if #queue == 0 then timer.Simple(0, send) end
	queue[#queue + 1] = { pos = pos, power = math.Clamp(math.Round(p * 32), 1, 255) }
end

local function magnitude(ent)
	return tonumber(ent:GetInternalVariable("m_iMagnitude")) or 0
end

-- Maps and addons set one off with the input.
hook.Add("AcceptInput", "VWater_Blasts", function(ent, name)
	if IsValid(ent) and string.lower(name) == "explode" and ent:GetClass() == "env_explosion" then
		VWater.Explosion(ent:GetPos(), magnitude(ent))
	end
end)

-- The engine makes one (ExplosionCreate) and sets it off at once, which is not an input. Those
-- that exist when the map starts are the map's own, which go off by input.
hook.Add("OnEntityCreated", "VWater_Blasts", function(ent)
	if CurTime() < 1 or not IsValid(ent) or ent:GetClass() ~= "env_explosion" then return end
	timer.Simple(0, function()
		if IsValid(ent) then VWater.Explosion(ent:GetPos(), magnitude(ent)) end
	end)
end)

-- (kept across a reload of this file, so as not to wrap it twice)
VWater.BlastDamage = VWater.BlastDamage or util.BlastDamage
if VWater.BlastDamage then
	function util.BlastDamage(inflictor, attacker, pos, radius, damage)
		VWater.Explosion(pos, damage)
		return VWater.BlastDamage(inflictor, attacker, pos, radius, damage)
	end
end
