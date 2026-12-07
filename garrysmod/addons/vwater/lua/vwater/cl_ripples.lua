-- Vanilla Water ripples: what disturbs the water. The module simulates the waves (a height
-- field with the dispersion of real water, pushed by the shapes of the bodies in it, see
-- cl_bodies.lua and native/wavesim.cpp); this file tracks which entities are near water and
-- turns impacts into impulses: bodies hitting the water (as hard as they hit it) or leaving
-- it, bullets (reported by the server, sv_bullets.lua) and splash drops coming down.

local W = VWater
local S = W.Surface
local R = W.Ripples or {}
W.Ripples = R

local floor, sqrt, abs, max, min = math.floor, math.sqrt, math.abs, math.max, math.min

---------------------------------------------------------------- settings

-- The module draws its simulation's nodes (16 a tile side, every other one at low detail
-- and far away): cells per tile side and vertex budget, by vwater_interaction_quality.
local QUALITY = {
	[1] = { n = 8, budget = 24000 },
	[2] = { n = 16, budget = 50000 },
	[3] = { n = 16, budget = 100000 },
}
local NEAR = 900  -- full detail within NEAR, half beyond
local NO_BUDGET = 2000000  -- vertices: the most the module takes
local DAMPING = 0.35         -- 1/s: the simulation's damping (wavesim.h), over vwater_interaction_reach
local DROPS_PER_FRAME = 40   -- splash drops coming down that make rings, per frame at most

R.tracked = R.tracked or {}
R.later = R.later or {}      -- impulses waiting for their time (cavities closing)
R.dropRings = 0
R.stats = { verts = 0, tiles = 0, ms = 0 }

local rateCvar = CreateClientConVar("vwater_interaction_rate", "30",
	true, false, "Wave mesh updates per second (0: every frame)", 0, 240)
cvars.AddChangeCallback("vwater_interaction_rate", function() R.rate = rateCvar:GetFloat() end, "VWater")
W.cv.rate = rateCvar

function R.Configure(s)
	R.enabled = s.interaction
	R.strength = s.interactionStrength
	R.quality = QUALITY[s.quality] or QUALITY[2]
	-- drawn as far as asked (0: all that is in view), as much as the budget lets (or all of it)
	R.far = s.drawRadius or 0
	R.budget = s.noBudget and NO_BUDGET or R.quality.budget
	R.bullets = s.bullets
	R.explosions = s.explosions
	R.rate = rateCvar:GetFloat()
	R.nextUpdate = 0
	-- reach: waves lose their energy over 1 / damping seconds, so they travel that much
	-- further before they die out
	VWaterNative.SetWaves({ strength = s.interactionStrength, damping = DAMPING / s.reach,
		foam = s.foam, foamLife = s.foamLife, threads = s.threads, maxBody = s.maxProp, maxTiles = s.maxTiles })
	if not R.enabled then R.Clear() end
end

-- Bodies pushing the water.
function R.Count()
	return VWaterNative and VWaterNative.Stats().bodies or 0
end

function R.Clear()
	if VWaterNative then VWaterNative.ClearRipples() end
	R.later = {}
end

---------------------------------------------------------------- per frame

local function viewCone()
	local vs = render.GetViewSetup(true)
	local fov = vs and vs.fov or 90
	-- generous: the cached geometry has to cover small turns between updates
	return math.cos(math.rad(math.min(fov * 0.75 + 15, 89)))
end

-- Called once per frame before the surface is drawn. With interaction off there is nothing
-- to ask for: the module's flat meshes are drawn as they are.
function R.Update()
	local frame = FrameNumber()
	if R.frame == frame then return end
	R.frame = frame
	R.dropRings = 0
	if not R.enabled then return end
	R.Track()
	W.Splash.Think()
	W.Bodies.Send()
	W.Float.Send()
	local now = CurTime()
	for i = #R.later, 1, -1 do
		local im = R.later[i]
		if now >= im.t then
			VWaterNative.AddImpulse(im.plane.index, im.x, im.y, im.depth, im.radius, im.carries)
			table.remove(R.later, i)
		end
	end
	local real = RealTime()
	if (R.rate or 0) > 0 then
		if real < (R.nextUpdate or 0) then return end
		R.nextUpdate = real + 1 / R.rate
	end
	local eye, fwd, q = EyePos(), EyeVector(), R.quality
	local verts, tiles, ms = VWaterNative.Update(CurTime(), eye.x, eye.y, eye.z, fwd.x, fwd.y, fwd.z, viewCone(),
		q.n, R.budget or q.budget, NEAR, R.far or 0)
	R.stats.verts, R.stats.tiles, R.stats.ms = verts, tiles, ms
end

---------------------------------------------------------------- what disturbs the water

-- Entities that can disturb the water are collected as they are created, so a scan never
-- walks every entity of the map. Those near water (tracked) are looked at on every scan,
-- the others a slice at a time, so each of them is still checked twice a second.
local SCAN = 0.05         -- seconds between scans
local NEAR_MARGIN = 400   -- units around a water plane's bounds that count as near
local FAR_SLICES = 10     -- scans over which the entities away from water are spread

R.candidates = R.candidates or {}

-- Can this kind of entity make waves? (Whether it currently does is checked per scan.)
local function candidate(ent)
	if ent:IsPlayer() or ent:IsNPC() or ent:IsNextBot() or ent:IsVehicle() or ent:IsScripted() then return true end
	local c = ent:GetClass()
	return c == "prop_physics" or c == "prop_physics_multiplayer" or c == "prop_ragdoll"
end

-- What gets about by itself. Only these things' waves push floating ones, and what splashes
-- in hard: a floating thing fed its own bobbing back would drive itself about.
function R.Moves(ent)
	-- (not what is fixed to something else, such as a seat on a boat: that would push its boat)
	return (ent:IsPlayer() or ent:IsNPC() or ent:IsNextBot() or ent:IsVehicle()) and not IsValid(ent:GetParent())
end

local function active(ent)
	if ent:IsDormant() then return false end
	if ent:IsPlayer() then return ent:Alive() and ent:GetObserverMode() == OBS_MODE_NONE end
	if ent:IsScripted() and not ent:IsNPC() and not ent:IsNextBot() and not ent:IsVehicle() then
		return ent:GetMoveType() == MOVETYPE_VPHYSICS
	end
	return true
end
R.Active = active

-- Is any of a thing near water? By its bounds: a large one's origin can be far from the
-- part of it that is.
local function nearWater(ent)
	local mins, maxs = ent:WorldSpaceAABB()
	for _, plane in ipairs(S.planes) do
		local b = plane.bounds
		if maxs.x > b[1] - NEAR_MARGIN and mins.x < b[3] + NEAR_MARGIN and maxs.y > b[2] - NEAR_MARGIN
			and mins.y < b[4] + NEAR_MARGIN and maxs.z > plane.z - NEAR_MARGIN and mins.z < plane.z + NEAR_MARGIN then
			return true
		end
	end
	return false
end

-- One look at an entity near the water. (Going in and coming out are R.Track's: it sees
-- them on the frame they happen. The waves of a body in the water are the simulation's.)
local function visit(ent)
	if not R.tracked[ent] then R.tracked[ent] = {} end
end

-- A new entity, or one that came into view: one near the water is watched from now on rather
-- than from its turn in the slices (a prop dropped in may be in the water by then).
local function consider(ent)
	if not IsValid(ent) or not candidate(ent) then return end
	R.candidates[ent] = true
	if not R.tracked[ent] and active(ent) and nearWater(ent) then visit(ent) end
end

function R.Scan()
	if not R.enabled or #S.planes == 0 then return end
	R.scanCount = (R.scanCount or 0) + 1
	local slice, i = R.scanCount % FAR_SLICES, 0
	for ent in pairs(R.candidates) do
		i = i + 1
		local st = R.tracked[ent]
		if not IsValid(ent) then
			R.candidates[ent], R.tracked[ent] = nil, nil
		elseif st or i % FAR_SLICES == slice then
			if active(ent) and nearWater(ent) then
				visit(ent)
				W.Bodies.Want(ent)
			elseif st then
				R.tracked[ent] = nil
			end
		end
	end
	-- shapes (for the module, and the outlines of splashes) are made here, outside the frame
	-- (see cl_bodies.lua)
	W.Bodies.Prepare()
end

-- A patch of foam, amount 0 to 1. (The simulation makes more of its own where waves break
-- and behind moving bodies, and scales and fades all of it.)
local function foam(plane, x, y, radius, amount)
	if amount > 0.05 then VWaterNative.AddFoam(plane.index, x, y, radius, min(amount, 1)) end
end

---------------------------------------------------------------- going in and coming out

-- Bodies crossing the surface are seen on the frame it happens (a scan comes every 50 ms, in
-- which a falling body crosses the surface and more), at the speed of their lowest point.
-- What goes in is the plan of the body's lowest units (W.Bodies.Footprint): one outline, or
-- several (two legs). Going in, a body opens a cavity along its outline, wider and deeper
-- the harder it hits, which closes about 2 sqrt(D / g) later into waves that grow with the
-- speed. (The simulation's push of the body's shape alone makes the same waves however fast it
-- comes in; the cavity's impulse, landing while that push is still forming, would make them
-- smaller instead.) Coming out, a body lifts the water under it, which falls back. Both
-- splash (cl_splash.lua). Everything grows from nothing with speed: there is no speed below
-- which a body makes no splash, only one below which there is nothing to see.
local CROSS_SPEED = 12  -- units/s: slower crossings (floating, bobbing) are left alone
local CROSS_GAP = 0.3   -- s between two crossings of one body
local GOING_IN = 0.6    -- s after it hits during which more of a body going under splashes too
local CARRY_SPEED = 100 -- units/s: faster than bobbing, a splash that pushes floating things
local SLICE = 12        -- units: the slice of a body whose plan goes into the water first
local FLAT = 3          -- units: ...and the slice that tells how flat its underside is

local gravity = GetConVar("sv_gravity")

-- An outline's long axis: its length and width along it, the middle of that, and the axis.
local function axes(o)
	local p = o.poly
	local sxx, syy, sxy = 0, 0, 0
	for k = 1, #p, 2 do
		local dx, dy = p[k] - o.x, p[k + 1] - o.y
		sxx, syy, sxy = sxx + dx * dx, syy + dy * dy, sxy + dx * dy
	end
	local a = 0.5 * math.atan2(2 * sxy, sxx - syy)
	local ux, uy = math.cos(a), math.sin(a)
	local l0, l1, w0, w1 = math.huge, -math.huge, math.huge, -math.huge
	for k = 1, #p, 2 do
		local dx, dy = p[k] - o.x, p[k + 1] - o.y
		local s, t = dx * ux + dy * uy, dy * ux - dx * uy
		l0, l1, w0, w1 = min(l0, s), max(l1, s), min(w0, t), max(w1, t)
	end
	local cs, ct = (l0 + l1) * 0.5, (w0 + w1) * 0.5
	return l1 - l0, w1 - w0, o.x + ux * cs - uy * ct, o.y + uy * cs + ux * ct, ux, uy
end

-- Impulses along an outline: one where it is round or square, a row along a long one, each
-- as wide as the outline. each(x, y, re) is called for every one.
local function alongAxis(o, each)
	local len, wid, cx, cy, ux, uy = axes(o)
	wid = max(wid, 2)
	local n = max(1, math.floor(len / wid + 0.5))
	local step = n > 1 and (len - wid) / (n - 1) or 0
	for i = 1, n do
		local s = (i - (n + 1) * 0.5) * step
		each(cx + ux * s, cy + uy * s, wid * 0.5)
	end
end

-- The plan of a body's underside going in or out: its outlines, and how flat it is (the
-- share of its plan already in the water within FLAT units).
local function plan(ent, mins, maxs)
	local B = W.Bodies
	local slice = math.Clamp((maxs.z - mins.z) * 0.5, 2, SLICE)
	local outlines = B.Footprint(ent, mins.z, slice)
	local a1, a2 = 0, 0
	for _, o in ipairs(B.Footprint(ent, mins.z, min(FLAT, slice))) do a1 = a1 + o.area end
	for _, o in ipairs(outlines) do a2 = a2 + o.area end
	return outlines, a2 > 0 and math.Clamp(a1 / a2, 0, 1) or 0
end

-- Outlines of a body going into the water at `speed` (units/s, down) and (vx, vy) across it;
-- share: how much of them is new (a body that is going in further).
local function impact(plane, outlines, speed, vx, vy, flat, share, carries)
	local E = W.Splash.Amount(speed)
	local g = gravity and gravity:GetFloat() or 600
	local shift = 1 / sqrt(vx * vx + vy * vy + speed * speed)
	for _, o in ipairs(outlines) do
		alongAxis(o, function(x, y, re)
			-- the cavity: one step of pressure as it closes, a Gaussian sigma wide; along the
			-- body's path from where it went in, when that was at a slant
			local sigma = re * (1 + sqrt(speed / 600)) + 4 * sqrt(speed / 300)
			local k = 0.55 * E * min(1, sqrt(16 / re))
			local depth = 0.35 * math.tanh(k / 0.35) * sigma * (R.strength or 1) * share * W.Splash.Jit(0.15)
			foam(plane, x, y, re + 4, (speed - 40) / 260 * share)
			if depth > 0.01 then
				R.later[#R.later + 1] = { t = CurTime() + 2 * sqrt(2 * re / g), plane = plane,
					x = x + vx * 0.5 * re * shift, y = y + vy * 0.5 * re * shift, depth = depth, radius = sigma,
					carries = carries }
			end
		end)
	end
	W.Splash.Entry(plane, outlines, speed, vx, vy, flat, share)
end

-- A body hit the water, going down at `speed` (units/s) and across it at (vx, vy). Returns
-- the area that went in.
function R.Entry(plane, ent, speed, vx, vy, mins, maxs)
	local outlines, flat = plan(ent, mins, maxs)
	impact(plane, outlines, speed, vx, vy, flat, 1, R.Moves(ent) or speed > CARRY_SPEED)
	local a = 0
	for _, o in ipairs(outlines) do a = a + o.area end
	return a
end

-- A body that is still going in: whatever has gone under since its last splash splashes as
-- it hits, at the speed the body has then (a ragdoll's hand goes in first, its body slaps
-- the water after).
local function goingIn(plane, ent, st)
	local outlines = W.Bodies.Footprint(ent, plane.z - SLICE, SLICE)
	local a = 0
	for _, o in ipairs(outlines) do a = a + o.area end
	if a > st.wetArea * 1.5 + 16 then
		local speed = max(-st.vcz, -st.vz)
		if speed > CROSS_SPEED then
			impact(plane, outlines, speed, st.vx, st.vy, 0.7, 1 - st.wetArea / a, R.Moves(ent) or speed > CARRY_SPEED)
		end
		st.wetArea = a
	end
end

-- A body left the water going up at `speed` (units/s).
function R.Exit(plane, ent, speed, mins, maxs)
	local outlines = plan(ent, mins, maxs)
	local E = W.Splash.Amount(speed)
	local carries = R.Moves(ent) or speed > CARRY_SPEED
	for _, o in ipairs(outlines) do
		alongAxis(o, function(x, y, re)
			foam(plane, x, y, re + 3, min((speed - 40) / 300, 0.7))
			-- the water it lifts: a suction under it for one step
			local sigma = re * 1.2 + 2
			VWaterNative.AddImpulse(plane.index, x, y, -0.25 * E * sigma * (R.strength or 1), sigma, carries)
		end)
	end
	W.Splash.Exit(plane, ent, outlines, speed)
end

local ACROSS = 128    -- units: a body wider than this is looked under in more places than its middle...
local MOST_ACROSS = 8 -- ...at most this many steps each way

-- The water a body is over, with its surface between zlo and zhi: under its middle, or
-- else anywhere under a large one's bounds (it can go in beside land its middle is over).
local function planeUnder(mins, maxs, zlo, zhi)
	local x, y, w, h = mins.x, mins.y, maxs.x - mins.x, maxs.y - mins.y
	local plane = S.PlaneAt(x + w * 0.5, y + h * 0.5, zlo, zhi)
	if plane or max(w, h) <= ACROSS then return plane end
	local level = false
	for _, p in ipairs(S.planes) do level = level or (p.z >= zlo and p.z <= zhi) end
	if not level then return nil end
	local nx = math.Clamp(math.ceil(w / ACROSS), 1, MOST_ACROSS)
	local ny = math.Clamp(math.ceil(h / ACROSS), 1, MOST_ACROSS)
	local ix, iy = min(8, w * 0.5), min(8, h * 0.5)
	for i = 0, nx do
		for j = 0, ny do
			-- (from just inside one side to just inside the other)
			plane = S.PlaneAt(x + ix + (w - 2 * ix) * i / nx, y + iy + (h - 2 * iy) * j / ny, zlo, zhi)
			if plane then return plane end
		end
	end
end

function R.Track()
	local now = CurTime()
	for ent, st in pairs(R.tracked) do
		if IsValid(ent) and active(ent) then
			local mins, maxs = ent:WorldSpaceAABB()
			local cx, cy, cz = (mins.x + maxs.x) * 0.5, (mins.y + maxs.y) * 0.5, (mins.z + maxs.z) * 0.5
			local bottom, last = mins.z, st.fz
			st.fz = bottom
			-- velocity over 15 ms or more: some entities only move once a tick
			if not st.wt or now - st.wt >= 0.015 then
				if st.wt and st.wcz then
					local inv = 1 / (now - st.wt)
					st.vx, st.vy = (cx - st.wx) * inv, (cy - st.wy) * inv
					st.vz, st.vcz = (bottom - st.wz) * inv, (cz - st.wcz) * inv
				else
					st.vx, st.vy, st.vz, st.vcz = 0, 0, 0, 0
				end
				st.wx, st.wy, st.wz, st.wcz, st.wt = cx, cy, bottom, cz, now
			end
			if last and bottom ~= last and now >= (st.nextCross or 0) then
				local plane = planeUnder(mins, maxs, min(bottom, last), max(bottom, last))
				if plane then
					local vz = st.vz
					if last >= plane.z and bottom < plane.z and vz < -CROSS_SPEED then
						st.nextCross, st.wetUntil = now + CROSS_GAP, now + GOING_IN
						st.wetArea = R.Entry(plane, ent, -vz, st.vx, st.vy, mins, maxs)
					elseif last < plane.z and bottom >= plane.z and vz > CROSS_SPEED then
						st.nextCross, st.wetArea = now + CROSS_GAP, nil
						R.Exit(plane, ent, vz, mins, maxs)
					end
				end
			end
			if st.wetArea then
				local plane = now < (st.wetUntil or 0) and planeUnder(mins, maxs, bottom, maxs.z)
				if plane then goingIn(plane, ent, st) else st.wetArea = nil end
			end
		end
	end
end

-- A splash drop of radius r coming down on the water at `speed`.
function R.Drop(plane, x, y, r, speed)
	if not R.enabled or R.dropRings >= DROPS_PER_FRAME then return end
	R.dropRings = R.dropRings + 1
	local k = min(speed / 250, 2)
	VWaterNative.AddImpulse(plane.index, x, y, 0.25 * r * k * (R.strength or 1), max(1.5, 2 * r), false)
	foam(plane, x, y, max(2, 2 * r), 0.3 * k)
end

---------------------------------------------------------------- bullets

-- A bullet went into the water at (x, y) of plane, along dir; power is 1 for a pistol round,
-- more for heavier ones. A pressure impulse, of which the simulation makes the crater and its
-- train of rings, and a spout of spray.
function R.Shot(plane, x, y, dir, power)
	-- the cavity runs along the shot's path under the water: at a slant, a row of dents
	-- along it, 3 units apart
	local hz = sqrt(dir.x * dir.x + dir.y * dir.y)
	local n = 1 + math.floor(2 * hz + 0.5)
	local sx, sy = hz > 1e-3 and dir.x / hz * 3 or 0, hz > 1e-3 and dir.y / hz * 3 or 0
	for i = 0, n - 1 do
		VWaterNative.AddImpulse(plane.index, x + sx * i, y + sy * i, 2.0 * (R.strength or 1) * power / n, 3.0 * sqrt(power))
	end
	foam(plane, x, y, 4 * sqrt(power), 0.55 * power)
	W.Splash.Shot(plane, x, y, dir, power)
end

-- The server reports every shot that reaches the water (sv_bullets.lua).
net.Receive("vwater_shots", function()
	for _ = 1, net.ReadUInt(5) do
		local pos, dir, power = net.ReadVector(), net.ReadNormal(), net.ReadUInt(8) / 32
		if R.enabled and R.bullets then
			local plane = S.PlaneAt(pos.x, pos.y, pos.z - 4, pos.z + 4)
			if plane then R.Shot(plane, pos.x, pos.y, dir, power) end
		end
	end
end)

---------------------------------------------------------------- explosions

-- An explosion of `power` (1 for 100 damage) at pos, in the air over the water or in it. The
-- blast presses the surface down about as wide as it is strong, less the higher it is: over
-- water by 40 power units it halves, a third as fast again in the water where it hits harder
-- (sv_explosions.lua's REACH is where it stops showing). A dent the simulation spreads into rings,
-- a second as the water that was thrown up comes back, foam on the churned water and, when it
-- is near the surface, the splash a bullet makes, larger.
local function blastReach(power) return 130 * power end

function R.Blast(pos, power)
	local plane = S.PlaneAt(pos.x, pos.y, pos.z - blastReach(power), pos.z + 360 * power)
	if not plane then return end
	local h = pos.z - plane.z  -- above the surface, below it if negative
	local f = h >= 0 and 1 / (1 + (h / (40 * power)) ^ 2) or 1 / (1 + (-h / (120 * power)) ^ 2)
	if f < 0.1 then return end
	local k = R.strength or 1
	local depth = math.min(9 * power * f, 30) * k
	local sigma = math.min(22 * power * (1 + math.max(h, 0) / (80 * power)), 70)
	VWaterNative.AddImpulse(plane.index, pos.x, pos.y, depth, sigma)
	if f > 0.5 then
		R.later[#R.later + 1] = { t = CurTime() + 0.35 * sqrt(power), plane = plane, x = pos.x, y = pos.y,
			depth = 0.5 * depth, radius = 0.6 * sigma, carries = true }
	end
	if f > 0.3 then foam(plane, pos.x, pos.y, min(30 * power * sqrt(f), 70), min(1.2 * f, 1)) end
	if f > 0.35 then W.Splash.Shot(plane, pos.x, pos.y, Vector(0, 0, -1), 2 * power * f) end
end

-- The server reports every explosion near water (sv_explosions.lua).
net.Receive("vwater_blasts", function()
	for _ = 1, net.ReadUInt(3) do
		local pos, power = net.ReadVector(), net.ReadUInt(8) / 32
		if R.enabled and R.explosions then R.Blast(pos, power) end
	end
end)

-- On a server without Vanilla Water, the shots this client predicts (its own, in multiplayer)
-- are all it sees.
local function onBullets(ent, data)
	if not (R.enabled and R.bullets) or not data.Src or not data.Dir then return end
	if util.NetworkStringToID("vwater_shots") ~= 0 or not IsFirstTimePredicted() then return end
	local dir = data.Dir:GetNormalized()
	local hit = S.RayHit(data.Src, dir, min(data.Distance or 32768, 32768))
	if not hit then return end
	-- only if the shot reaches the water before anything solid
	local tr = util.TraceLine({ start = data.Src, endpos = data.Src + dir * hit.t, mask = MASK_SHOT, filter = ent })
	if tr.Hit then return end
	R.Shot(hit.plane, hit.x, hit.y, dir, 1)
end

function R.Start()
	R.tracked, R.candidates = {}, {}
	for _, ent in ipairs(ents.GetAll()) do consider(ent) end
	-- an entity's class and type are settled a tick after it is created
	hook.Add("OnEntityCreated", "VWater_Candidates", function(ent)
		timer.Simple(0, function() consider(ent) end)
	end)
	hook.Add("EntityRemoved", "VWater_Candidates", function(ent)
		R.candidates[ent], R.tracked[ent] = nil, nil
	end)
	hook.Add("NotifyShouldTransmit", "VWater_Candidates", function(ent, transmit)
		if transmit then timer.Simple(0, function() consider(ent) end) end
	end)
	timer.Create("VWater_Scan", SCAN, 0, function()
		local t0 = SysTime()
		R.Scan()
		W.perf.scan = W.perf.scan * 0.95 + (SysTime() - t0) * 0.05
	end)
	hook.Add("EntityFireBullets", "VWater_Bullets", function(ent, data) onBullets(ent, data) end)
end

function R.Stop()
	timer.Remove("VWater_Scan")
	hook.Remove("OnEntityCreated", "VWater_Candidates")
	hook.Remove("EntityRemoved", "VWater_Candidates")
	hook.Remove("NotifyShouldTransmit", "VWater_Candidates")
	hook.Remove("EntityFireBullets", "VWater_Bullets")
	R.Clear()
	R.tracked, R.candidates = {}, {}
	if W.Bodies then W.Bodies.Reset() end
	if W.Splash then W.Splash.Clear() end
	if W.Float then W.Float.Reset() end
end
