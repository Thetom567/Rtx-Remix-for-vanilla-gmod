-- Vanilla Water: floating things ride the waves. The waves are simulated on each player's
-- own machine and the physics on the server, so the host of the game tells the server what
-- the waves do to each thing afloat (the module works that out), and sv_float.lua does it
-- to the thing. The game's own buoyancy is what keeps things up.

local W = VWater
local R = W.Ripples
local S = W.Surface
local F = W.Float or {}
W.Float = F

local EVERY = 0.05  -- seconds between reports
local REACH = 4     -- units: a thing this close to the surface is in it
local MOST = 32     -- things one report carries
local QUIET = 1.5   -- pushes all weaker than this (units/s^2) are not worth sending
local LIMIT = 511   -- the largest push a report can carry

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

	local out = {}
	for i, f in ipairs(list) do
		local push, strongest = { f.index }, 0
		for k = 1, 6 do
			local v = math.Clamp(math.Round((got[(i - 1) * 6 + k] or 0) * s.wavePush), -LIMIT, LIMIT)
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
