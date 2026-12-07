-- Vanilla Water, server side: waves push and rock what floats. The waves are simulated on
-- the players' machines; the host's reports what they do to each thing afloat (cl_float.lua)
-- and it is done to the thing's physics here. A dedicated server has no host, so there
-- nothing is pushed.

util.AddNetworkString("vwater_float")

local allowed = CreateConVar("vwater_sv_floating", "1", FCVAR_ARCHIVE, "Let waves push and rock floating things")

local HOLD = 0.2    -- seconds a report is acted on
local DRIFT = 60    -- units/s: waves drive a thing no faster than this
local LEVER = 0.7   -- where a thing's sides are lifted, as a share of half its size
local SIDES = { { "x", 1 }, { "x", -1 }, { "y", 1 }, { "y", -1 }, { "z", 1 }, { "z", -1 } }
local MOST = 32
local LIQUID = bit.bor(CONTENTS_WATER, CONTENTS_SLIME)

local pushed = {}   -- entity -> { ax, ay, up +x, up -x, up +y, up -y, till = time }

local function claim(ply)
	if game.SinglePlayer() or ply:IsListenServerHost() then SetGlobalEntity("VWater_WaveSource", ply) end
end
hook.Add("PlayerInitialSpawn", "VWater_WaveSource", claim)
for _, ply in ipairs(player.GetAll()) do claim(ply) end

-- Loose physics things only: those that get about by themselves make the waves.
local function movable(ent)
	return IsValid(ent) and not ent:IsPlayer() and not ent:IsNPC() and not ent:IsNextBot() and not ent:IsVehicle()
		and ent:GetMoveType() == MOVETYPE_VPHYSICS and not IsValid(ent:GetParent())
end

net.Receive("vwater_float", function(_, ply)
	if not allowed:GetBool() or ply ~= GetGlobalEntity("VWater_WaveSource") then return end
	local till = CurTime() + HOLD
	for _ = 1, math.min(net.ReadUInt(6), MOST) do
		local ent = Entity(net.ReadUInt(13))
		local push = { till = till }
		for k = 1, 6 do push[k] = net.ReadInt(10) end
		if movable(ent) then pushed[ent] = push end
	end
end)

-- Where a thing's sides are, from its middle: along its own axes, so that a plank is
-- levered by no more than its width whichever way it lies.
local function levers(ent)
	local mins, maxs = ent:OBBMins(), ent:OBBMaxs()
	local mid, half = (mins + maxs) * 0.5, (maxs - mins) * 0.5
	local middle, out = ent:LocalToWorld(mid), {}
	for i, side in ipairs(SIDES) do
		local axis, at = side[1], Vector(mid.x, mid.y, mid.z)
		at[axis] = at[axis] + side[2] * half[axis] * LEVER
		out[i] = ent:LocalToWorld(at) - middle
	end
	return out
end

local function push(ent, p, dt)
	local mins, maxs = ent:WorldSpaceAABB()
	local cx, cy = (mins.x + maxs.x) * 0.5, (mins.y + maxs.y) * 0.5
	-- its underside still in the water
	if bit.band(util.PointContents(Vector(cx, cy, mins.z + 0.5)), LIQUID) == 0 then return end
	-- the lift as a slope across the thing: p[3] to p[6] are its +x, -x, +y and -y sides
	local mean = (p[3] + p[4] + p[5] + p[6]) * 0.25
	local gx, gy = (p[3] - p[4]) * 0.5, (p[5] - p[6]) * 0.5
	local hx, hy = math.max((maxs.x - mins.x) * 0.5, 1), math.max((maxs.y - mins.y) * 0.5, 1)
	local count = ent:GetPhysicsObjectCount()
	local arms = count == 1 and levers(ent)
	for i = 0, count - 1 do
		local phys = ent:GetPhysicsObjectNum(i)
		-- not frozen, not in somebody's hands
		if IsValid(phys) and phys:IsMoveable() and phys:IsMotionEnabled() and not phys:HasGameFlag(FVPHYSICS_PLAYER_HELD) then
			local ax, ay = p[1], p[2]
			local a, v = math.sqrt(ax * ax + ay * ay), phys:GetVelocity()
			if a > 0 and (v.x * ax + v.y * ay) / a >= DRIFT then ax, ay = 0, 0 end
			local k = phys:GetMass() * dt  -- impulse for an acceleration over a tick
			phys:Wake()
			phys:ApplyForceCenter(Vector(ax * k, ay * k, 0))
			if arms then
				-- each side lifted by the water on its side: the thing rocks
				local middle = phys:LocalToWorld(phys:GetMassCenter())
				for _, arm in ipairs(arms) do
					local lift = mean + gx * math.Clamp(arm.x / hx, -1, 1) + gy * math.Clamp(arm.y / hy, -1, 1)
					phys:ApplyForceOffset(Vector(0, 0, lift * k / #arms), middle + arm)
				end
			else
				-- a ragdoll bends by itself
				phys:ApplyForceCenter(Vector(0, 0, mean * k))
			end
		end
	end
end

hook.Add("Tick", "VWater_Floating", function()
	if next(pushed) == nil then return end
	local now, dt = CurTime(), engine.TickInterval()
	for ent, p in pairs(pushed) do
		if now > p.till or not allowed:GetBool() or not movable(ent) then
			pushed[ent] = nil
		elseif not ent:IsPlayerHolding() then
			push(ent, p, dt)
		end
	end
end)
