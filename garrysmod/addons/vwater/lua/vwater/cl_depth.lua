-- How deep the water is. Each 64-unit tile of the surface is traced down to the map's
-- brushes at 8 x 8 points, a few tiles every frame, the ones nearest the view first. With it
-- the module draws shallows clear and deep water dark, and foam where the water meets land.
-- Only the map itself counts: props and players do not.

local W = VWater
local R = W.Depth or {}
W.Depth = R

local TILE, CELLS = 64, 8
local CELL = TILE / CELLS
local REGION = 8          -- tiles are surveyed in squares of this many on a side
local ABOVE = 256         -- traces start this far above the surface...
local DEEPEST = 1024      -- ...and see this far below it
local SURFACE = 0.5       -- anything this close under the surface is land
local BUDGET = 0.0015     -- seconds a frame
local APPLY_EVERY = 0.25  -- seconds between showing what has been found

local hit = {}
local from, to = Vector(0, 0, 0), Vector(0, 0, 0)
local query = { start = from, endpos = to, output = hit, mask = MASK_SOLID_BRUSHONLY,
	filter = function() return false end }  -- no entities, only the map

local function depthAt(x, y, z)
	from.x, from.y, from.z = x, y, z + ABOVE
	to.x, to.y, to.z = x, y, z - DEEPEST
	util.TraceLine(query)
	if not hit.StartSolid then
		if not hit.Hit then return DEEPEST end
		local d = z - hit.HitPos.z
		if d > SURFACE then return d end
		-- terrain standing out of the water (it has no inside for a trace to start in)
		if hit.HitTexture == "**displacement**" then return 0 end
	end
	-- something at or above the surface: land, or a dock or bridge with water under it
	from.z = z - SURFACE
	util.TraceLine(query)
	if hit.StartSolid then return 0 end
	if not hit.Hit then return DEEPEST end
	return math.max(z - hit.HitPos.z, 0)
end

local values = {}

local function surveyTile(plane, z, gx, gy)
	for j = 0, CELLS - 1 do
		local y = gy * TILE + (j + 0.5) * CELL
		for i = 0, CELLS - 1 do
			values[j * CELLS + i + 1] = depthAt(gx * TILE + (i + 0.5) * CELL, y, z)
		end
	end
	VWaterNative.SetDepth(plane, gx, gy, values)
end

local function takeNearest()
	local eye = EyePos()
	local best, bestD
	for i, r in ipairs(R.regions) do
		local d = (r.x - eye.x) ^ 2 + (r.y - eye.y) ^ 2 + (r.z - eye.z) ^ 2
		if not bestD or d < bestD then best, bestD = i, d end
	end
	if not best then return nil end
	local r = R.regions[best]
	R.regions[best] = R.regions[#R.regions]
	R.regions[#R.regions] = nil
	r.next = 1
	return r
end

function R.Think()
	local t0 = SysTime()
	repeat
		local r = R.region or takeNearest()
		if not r then
			VWaterNative.ApplyDepth()
			R.Stop()
			return
		end
		surveyTile(r.plane, r.z, r[r.next], r[r.next + 1])
		R.done = R.done + 1
		r.next = r.next + 2
		R.region = r[r.next] and r or nil
	until SysTime() - t0 >= BUDGET
	if SysTime() >= R.nextApply then
		R.nextApply = SysTime() + APPLY_EVERY
		VWaterNative.ApplyDepth()
	end
end

-- Surveys the surface the module has now.
function R.Start()
	R.Stop()
	local list = VWaterNative.Tiles()
	local regions, byKey = {}, {}
	for i = 1, #list, 3 do
		local plane, gx, gy = list[i], list[i + 1], list[i + 2]
		local rx, ry = math.floor(gx / REGION), math.floor(gy / REGION)
		local key = plane .. " " .. rx .. " " .. ry
		local r = byKey[key]
		if not r then
			r = { plane = plane, z = W.Surface.planes[plane].z,
				x = (rx + 0.5) * REGION * TILE, y = (ry + 0.5) * REGION * TILE }
			byKey[key] = r
			regions[#regions + 1] = r
		end
		local n = #r
		r[n + 1], r[n + 2] = gx, gy
	end
	R.regions, R.done, R.total, R.nextApply = regions, 0, #list / 3, 0
	hook.Add("Think", "VWater_Depth", R.Think)
end

function R.Stop()
	hook.Remove("Think", "VWater_Depth")
	R.regions, R.region = nil, nil
end
