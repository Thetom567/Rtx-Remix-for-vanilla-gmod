-- Vanilla Water: floating things ride the waves. The waves are simulated on each player's
-- own machine and the physics on the server, so the host of the game tells the server what
-- the waves do to each thing afloat (the module works that out), and sv_float.lua does it
-- to the thing. The game's own buoyancy is what keeps things up.

local W = VWater
local R = W.Ripples
local S = W.Surface
local D = VWater_Data
local F = W.Float or {}
W.Float = F

local EVERY = 0.05  -- seconds between reports
local REACH = 4     -- units: a thing this close to the surface is in it
local MOST = 32     -- things one report carries
local QUIET = 1.5   -- pushes all weaker than this (units/s^2) are not worth sending
local LIMIT = 511   -- the largest push a report can carry
local GRAVITY = 600 -- units/s^2
local DRAFT = { 8, 400 }  -- units: how deep a thing is taken to sit

F.count = 0  -- things the last report pushed

-- Whether the server listens to this player: it does to the one hosting the game.
function F.Listens()
	return GetGlobalEntity("VWater_WaveSource") == LocalPlayer()
end

local function floats(ent)
	return IsValid(ent) and ent:EntIndex() > 0 and not R.Moves(ent) and R.Active(ent)
end

local function afloat()
	local list, eye = {}, EyePos()
	for ent in pairs(R.tracked) do
		if floats(ent) then
			local mins, maxs = ent:WorldSpaceAABB()
			local x, y = (mins.x + maxs.x) * 0.5, (mins.y + maxs.y) * 0.5
			local plane = S.PlaneAt(x, y, mins.z - REACH, maxs.z + REACH)
			if plane then
				list[#list + 1] = { index = ent:EntIndex(), plane = plane.index, x = x, y = y,
					rx = (maxs.x - mins.x) * 0.5, ry = (maxs.y - mins.y) * 0.5,
					draft = math.Clamp(plane.z - mins.z, DRAFT[1], DRAFT[2]),
					far = eye:DistToSqr(Vector(x, y, plane.z)) }
			end
		end
	end
	-- more than fit: the nearest ones
	if #list > MOST then
		table.sort(list, function(a, b) return a.far < b.far end)
		for i = #list, MOST + 1, -1 do list[i] = nil end
	end
	return list
end

-- Called each frame before the module's update, while its waves are at rest.
function F.Send()
	local s = W.state
	local now = CurTime()  -- (stands still in a paused game: nothing is sent)
	if not s or not s.floating or now < (F.next or 0) or not F.Listens() then return end
	local list = afloat()
	if #list == 0 then
		F.next, F.count = now + EVERY, 0
		return
	end
	local ask = {}
	for _, f in ipairs(list) do
		local n = #ask
		ask[n + 1], ask[n + 2], ask[n + 3], ask[n + 4], ask[n + 5] = f.plane, f.x, f.y, f.rx, f.ry
	end
	local got = VWaterNative.Pushes(ask)
	if not got then return end  -- the waves are being updated: ask again next frame
	F.next = now + EVERY

	-- the Gerstner waves, if there are any: the water under a thing rises and falls, and the
	-- game's own buoyancy (which knows only the flat water) is helped to follow it. The
	-- buoyancy of a thing sitting `draft` deep rises by gravity / draft for each unit the
	-- water does, which is what is added; each side gets the water's height there.
	local V = W.Render  -- (loaded after this file)
	local g = s.gerstnerFloat > 0 and V.GerstnerSet(s, D.waves[s.waves], F.gerstner) or nil
	F.gerstner = g or F.gerstner

	local out = {}
	for i, f in ipairs(list) do
		local push, strongest = { f.index }, 0
		local extra = { 0, 0, 0, 0, 0, 0 }
		if g then
			local _, ax, ay, az = V.GerstnerAt(g, f.x, f.y)
			local stiff = GRAVITY / f.draft
			extra[1], extra[2] = ax * s.gerstnerFloat, ay * s.gerstnerFloat
			for k, side in ipairs({ { f.rx, 0 }, { -f.rx, 0 }, { 0, f.ry }, { 0, -f.ry } }) do
				local h = V.GerstnerAt(g, f.x + side[1], f.y + side[2])
				extra[k + 2] = (stiff * h + az) * s.gerstnerFloat
			end
		end
		for k = 1, 6 do
			local v = math.Clamp(math.Round((got[(i - 1) * 6 + k] or 0) * s.wavePush + extra[k]), -LIMIT, LIMIT)
			push[k + 1] = v
			strongest = math.max(strongest, math.abs(v))
		end
		if strongest > QUIET then out[#out + 1] = push end
	end
	F.count = #out
	if #out == 0 then return end
	net.Start("vwater_float", true)
	net.WriteUInt(#out, 6)
	for _, push in ipairs(out) do
		net.WriteUInt(push[1], 13)
		for k = 2, 7 do net.WriteInt(push[k], 10) end
	end
	net.SendToServer()
end

function F.Reset()
	F.next, F.count = nil, 0
end
