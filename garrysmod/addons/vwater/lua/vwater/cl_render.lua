-- Drawing: the picture the water's shader needs and the numbers it is given.
-- The shader refracts a copy of the view taken just before the water is drawn. It reflects
-- a mirrored view of the world, rendered before the main one, and the sky's colours where
-- that view shows nothing.
-- The module can only be given a render target while it is pushed, and everything it does
-- is queued behind the engine's own draw calls, in order.

local W = VWater
local S = W.Surface
local D = VWater_Data
local V = W.Render or {}
W.Render = V

local LIQUID = bit.bor(CONTENTS_WATER, CONTENTS_SLIME)
local CLAMP = bit.bor(4, 8)  -- TEXTUREFLAGS_CLAMPS, CLAMPT

local targets = {}

local function refractionTarget(w, h)
	local name = string.format("vwater_refract_%dx%d", w, h)
	local rt = targets[name]
	if not rt then
		rt = GetRenderTargetEx(name, w, h, RT_SIZE_LITERAL, MATERIAL_RT_DEPTH_NONE, CLAMP, 0, IMAGE_FORMAT_BGRA8888)
		targets[name] = rt
	end
	return rt
end

local function inWater(pos)
	return bit.band(util.PointContents(pos), LIQUID) ~= 0
end

---------------------------------------------------------------- light, sky, fog

local P = { tint = {}, deep = {}, motion = {}, useReflection = false, reflectZ = 0,
	surfaceZ = 0, wobble = 0, rays = 0, query = 0 }
local UP = Vector(0, 0, 1)

-- How bright it is on the water being looked at, 0 to about 1.
local function lighting(eye, fwd)
	local hit = S.RayHit(eye, fwd, 4000)
	local pos = hit and Vector(hit.x, hit.y, hit.plane.z + 8) or eye
	local c = render.ComputeLighting(pos, UP)
	local lum = math.max(c.x * 0.3 + c.y * 0.55 + c.z * 0.15, 0)
	return math.Clamp(lum ^ (1 / 2.2) * 1.1, 0.04, 1.2)
end

local function environment(eye, fwd)
	local now = RealTime()
	if now >= (V.nextLight or 0) then
		V.nextLight = now + 0.1
		V.wantLight = lighting(eye, fwd)
		V.sun = util.GetSunInfo()
	end
	V.light = Lerp(math.min(FrameTime() * 5, 1), V.light or V.wantLight, V.wantLight)
	P.ambient = V.light

	local sun = V.sun
	P.sunDir = sun and sun.direction or UP
	P.sun = (sun and sun.direction.z > 0) and 1 or 0

	if IsValid(g_SkyPaint) then
		P.horizon, P.zenith = g_SkyPaint:GetBottomColor(), g_SkyPaint:GetTopColor()
	else
		P.horizon, P.zenith = { 0.62, 0.72, 0.82 }, { 0.25, 0.43, 0.7 }
	end

	P.fogDensity = 0
	-- under water it is the water's own fog that is set, and the surface fades into it too
	local mode = render.GetFogMode()
	if mode == MATERIAL_FOG_LINEAR or (P.underwater and mode ~= MATERIAL_FOG_NONE) then
		local r, g, b = render.GetFogColor()
		local start, stop = render.GetFogDistances()
		P.fogColor = { r / 255, g / 255, b / 255 }
		P.fogStart, P.fogEnd = start, stop
		P.fogDensity = render.GetFogMaxDensity and render.GetFogMaxDensity() or 1
	end
end

---------------------------------------------------------------- the water's own numbers

local function customColor()
	local t = string.Explode(" ", string.Trim(W.cv.color:GetString()))
	local r, g, b = tonumber(t[1]), tonumber(t[2]), tonumber(t[3])
	if not (r and g and b) then return nil end
	return { math.Clamp(r, 0.001, 1), math.Clamp(g, 0.001, 1), math.Clamp(b, 0.001, 1) }
end

-- The Gerstner waves' numbers for the shader (see DrawParams::gerstner): for the four waves
-- their heading, wave number, where each is in its cycle now, height and steepness. `.omega`
-- (the angular speeds) is kept beside them for the floating things. Nil when the pattern
-- has none.
local TAU = math.pi * 2
function V.GerstnerSet(s, wave, into)
	local G = D.gerstner
	if not (wave and wave.gerstner) or s.gerstnerHeight <= 0 then return nil end
	local out, now = into or {}, CurTime()
	out.omega = out.omega or {}
	local base = math.rad(s.direction)
	for i, w in ipairs(G.set) do
		local a = base + math.rad(w.angle)
		local k = TAU / math.max(w.length * s.scale, G.minLength)
		local speed = math.sqrt(G.gravity * k) * s.speed
		out[i], out[4 + i], out[8 + i] = math.cos(a), math.sin(a), k
		out[12 + i] = (w.phase - speed * now) % TAU
		out[16 + i], out[20 + i] = w.height * s.gerstnerHeight, s.gerstnerSharp
		out.omega[i] = speed
	end
	return out
end

-- What the waves of V.GerstnerSet do at a place: the height of the surface there (as the
-- shader has it: worked out on a 64-unit grid and blended between), and how fast the water
-- there is being accelerated: across (x, y) and up (z), units/s^2.
local GRID = 64
local function heightAt(g, x, y)
	local h = 0
	for i = 1, 4 do
		h = h + g[16 + i] * math.sin(g[8 + i] * (g[i] * x + g[4 + i] * y) + g[12 + i])
	end
	return h
end
function V.GerstnerAt(g, x, y)
	local gx, gy = math.floor(x / GRID), math.floor(y / GRID)
	local fx, fy = x / GRID - gx, y / GRID - gy
	gx, gy = gx * GRID, gy * GRID
	local h = heightAt(g, gx, gy) * (1 - fx) * (1 - fy) + heightAt(g, gx + GRID, gy) * fx * (1 - fy)
		+ heightAt(g, gx, gy + GRID) * (1 - fx) * fy + heightAt(g, gx + GRID, gy + GRID) * fx * fy
	local ax, ay, az = 0, 0, 0
	for i = 1, 4 do
		local th = g[8 + i] * (g[i] * x + g[4 + i] * y) + g[12 + i]
		local w2 = g.omega[i] * g.omega[i]
		local across = -w2 * g[20 + i] * g[16 + i] * math.cos(th)
		ax, ay = ax + across * g[i], ay + across * g[4 + i]
		az = az - w2 * g[16 + i] * math.sin(th)
	end
	return h, ax, ay, az
end

local function gerstner(s, wave)
	P.gerstner = V.GerstnerSet(s, wave, P.gerstner)
	P.gerstnerFade = P.gerstner and D.gerstner.fade or nil
end

local function water(s)
	local t, wave = D.types[s.type], D.waves[s.waves]
	local color, clarity, ior = t.color, t.clarity, t.ior
	if W.cv.custom:GetBool() then
		color = customColor() or color
		clarity = math.Clamp(W.cv.clarity:GetFloat(), 5, 5000)
		ior = math.Clamp(W.cv.ior:GetFloat(), 1, 2)
	end
	P.tint, P.clarity, P.ior, P.deep, P.depth = color, clarity, ior, t.deep, t.depth
	gerstner(s, wave)
	P.strength = wave.detail * s.strength
	P.repeatUnits = wave.repeatUnits * s.scale
	P.refraction = W.cv.refraction:GetFloat()
	P.useDepth, P.shoreFoam, P.shoreWidth = s.realDepth, s.shoreFoam, s.shoreWidth

	-- the pattern keeps its speed over the ground when it is resized, turned to the chosen
	-- heading; the shader moves it against its offset
	local m1, m2 = wave.motion[1], wave.motion[2]
	local turn = math.rad(s.direction - math.deg(math.atan2(m1[2], m1[1])))
	local c, n, k = math.cos(turn), math.sin(turn), s.speed / s.scale
	local ax, ay = (m1[1] * c - m1[2] * n) * k, (m1[1] * n + m1[2] * c) * k
	local bx, by = (m2[1] * c - m2[2] * n) * k, (m2[1] * n + m2[2] * c) * k
	-- the second layer is sampled through a turned and scaled map (see render.cpp)
	local mx, my = (bx * 1.37 + by * 0.64) * 1.31, (by * 1.37 - bx * 0.64) * 1.31
	P.motion[1], P.motion[2], P.motion[3], P.motion[4] = -ax, -ay, -mx, -my
end

---------------------------------------------------------------- the mirrored world

local CLIP_UNDER = 4  -- mirrored down to this far under the surface, so its edges leave no gaps
local mirroring = false

local function reflectionTarget(w, h)
	local name = string.format("vwater_reflect_%dx%d", w, h)
	local rt = targets[name]
	if not rt then
		rt = GetRenderTargetEx(name, w, h, RT_SIZE_LITERAL, MATERIAL_RT_DEPTH_SEPARATE, CLAMP, 0, IMAGE_FORMAT_BGRA8888)
		targets[name] = rt
	end
	return rt
end

-- Whether any of a plane's rectangle of water may be on screen.
local function onScreen(plane, eye, fwd, right, up, tanH, tanV)
	local b = plane.bounds
	local behind, past, short, over, under = true, true, true, true, true
	for k = 0, 3 do
		local x = (k % 2 == 0 and b[1] or b[3]) - eye.x
		local y = (k < 2 and b[2] or b[4]) - eye.y
		local z = plane.z - eye.z
		local f = x * fwd.x + y * fwd.y + z * fwd.z
		local r = x * right.x + y * right.y + z * right.z
		local u = x * up.x + y * up.y + z * up.z
		behind = behind and f < 0
		past = past and r > f * tanH
		short = short and r < -f * tanH
		over = over and u > f * tanV
		under = under and u < -f * tanV
	end
	return not (behind or past or short or over or under)
end

-- One height can be mirrored at a time: that of the water the view looks at, else of the
-- nearest water on screen. None if no water below the view is on it.
local function mirrorHeight(eye, angles, fov, aspect)
	local fwd, right, up = angles:Forward(), angles:Right(), angles:Up()
	local hit = S.RayHit(eye, fwd, 8000)
	if hit and hit.plane.z < eye.z - 1 then return hit.plane.z end
	local tanH = math.tan(math.rad(fov) / 2)
	local best, bestD
	for _, plane in ipairs(S.planes) do
		if plane.z < eye.z - 1 and onScreen(plane, eye, fwd, right, up, tanH, tanH / aspect) then
			local b = plane.bounds
			local d = (eye.x - math.Clamp(eye.x, b[1], b[3])) ^ 2 + (eye.y - math.Clamp(eye.y, b[2], b[4])) ^ 2
				+ (eye.z - plane.z) ^ 2
			if not bestD or d < bestD then best, bestD = plane.z, d end
		end
	end
	return best
end

---------------------------------------------------------------- is any of it in sight

-- The mirrored view draws the whole world again, so it is left out while it could not show:
-- with no water inside the view (judged here), or with the world hiding all of it (the
-- module counts the pixels the water gets, and answers a frame or two late: water coming
-- out from behind something is without the world's reflection for that long).

local Q = {}  -- what VWaterNative.Visible looks at

-- Whether to have the module count. Not while the game's menu is up or another program has
-- the screen: those are when the graphics device gets reset, with nothing of ours pending.
local function mayCount(s)
	return s.reflectionSkip and s.reflections and system.HasFocus() and not gui.IsGameUIVisible()
end

local function forgetCounts()
	if not V.counted then return end
	V.counted = nil
	VWaterNative.ForgetSeen()
end

-- The number to draw this view's water with: this frame's if its pixels are to be counted,
-- which only those of the player's own view above water are.
local function countNumber(s, eye)
	if not (mayCount(s) and not P.underwater and V.eye and eye:DistToSqr(V.eye) < 16) or V.counted == V.frame then
		return 0
	end
	if V.counted ~= V.frame - 1 then V.countedSince = V.frame end
	V.counted = V.frame
	return V.frame
end

local function unseen(eye, angles, fov, aspect)
	-- hidden in every one of the latest frames, up to the last
	if V.counted == V.frame - 1 and VWaterNative.HiddenSince() >= V.countedSince then return true end
	Q.eye, Q.fwd, Q.right, Q.up = eye, angles:Forward(), angles:Right(), angles:Up()
	-- (no narrower than the water was last drawn with)
	Q.fov, Q.aspect = math.max(fov, V.drawnFov or 0), aspect
	return not VWaterNative.Visible(Q)
end

-- Cheap reflections leave out what is drawn one thing at a time, which is most of what a
-- second view costs in a busy place. The sky box's view is left whole.
local function leaveOut(_, _, skybox3d)
	if mirroring and not skybox3d and W.state and W.state.reflectionCheap then return true end
end

local view = { x = 0, y = 0, drawviewmodel = false, drawhud = false, drawmonitors = false,
	dopostprocess = false, bloomtone = false }

-- Renders the world mirrored in the water and hands the picture to the module.
local function mirror(eye, angles, fov)
	if V.pending then
		-- last frame's picture was never drawn with
		VWaterNative.ReleaseCaptures()
		V.pending = false
	end
	V.mirrored = nil
	local s = W.state
	if not (s and W.Native.ok) then return end
	local above = s.reflections and not inWater(eye)
	W.WaterFog(above)
	if not above then return end
	local aspect = ScrW() / ScrH()
	if s.reflectionSkip and unseen(eye, angles, fov, aspect) then return end
	local z = mirrorHeight(eye, angles, fov, aspect)
	if not z then return end

	local w = math.max(math.floor(ScrW() * s.reflectionScale), 1)
	local h = math.max(math.floor(ScrH() * s.reflectionScale), 1)
	view.origin = Vector(eye.x, eye.y, 2 * z - eye.z)
	view.angles = Angle(-angles.p, angles.y, -angles.r)
	view.fov, view.aspectratio, view.w, view.h = fov, aspect, w, h

	render.PushRenderTarget(reflectionTarget(w, h))
	render.Clear(0, 0, 0, 0, true, true)
	local clipping = render.EnableClipping(true)
	render.PushCustomClipPlane(UP, z - CLIP_UNDER)
	mirroring = true
	-- (whatever goes wrong in there, the render target and clipping must be put back)
	local ok, err = pcall(render.RenderView, view)
	mirroring = false
	render.PopCustomClipPlane()
	render.EnableClipping(clipping)
	if ok then
		VWaterNative.CaptureReflection()
		V.mirrored = { z = z, eye = Vector(eye.x, eye.y, eye.z) }
		V.pending = true
	end
	render.PopRenderTarget()
	if not ok then ErrorNoHalt("[VanillaWater] mirrored view: " .. tostring(err) .. "\n") end
end

---------------------------------------------------------------- under water

local SUN_EVERY = 0.2  -- seconds between looking for the sun over the water

local function sceneTarget(w, h)
	local name = string.format("vwater_scene_%dx%d", w, h)
	local rt = targets[name]
	if not rt then
		rt = GetRenderTargetEx(name, w, h, RT_SIZE_LITERAL, MATERIAL_RT_DEPTH_NONE, CLAMP, 0, IMAGE_FORMAT_BGRA8888)
		targets[name] = rt
	end
	return rt
end

-- The height of the water over an eye under it.
local function surfaceOver(eye)
	local plane = S.PlaneAt(eye.x, eye.y, eye.z - 1, eye.z + 8192)
	return plane and plane.z
end

-- Whether the sun can shine on the water here: no shafts in a sewer.
local function sunReaches(eye, z, dir)
	if not dir or dir.z <= 0 then return false end
	local from = Vector(eye.x, eye.y, z + 2)
	local tr = util.TraceLine({ start = from, endpos = from + dir * 32768, mask = MASK_SOLID_BRUSHONLY })
	return tr.HitSky == true
end

-- Wavers the finished view and lays the sun's shafts in it.
local function underwaterView()
	local s = W.state
	local eye = EyePos()
	-- only the view the water was just drawn into from below
	if not (s and W.Native.ok and V.under and eye:DistToSqr(P.eye) < 16) then return end
	V.under = false
	local z = surfaceOver(eye)
	if not z then return end
	local now = RealTime()
	if now >= (V.nextSun or 0) then
		V.nextSun = now + SUN_EVERY
		V.sunSeen = sunReaches(eye, z, V.sun and V.sun.direction) and 1 or 0
	end
	V.rays = Lerp(math.min(FrameTime() * 4, 1), V.rays or V.sunSeen, V.sunSeen)
	P.surfaceZ, P.wobble, P.rays = z, s.underWobble, s.underRays * V.rays
	if P.wobble <= 0 and P.rays <= 0.001 then return end

	local scene = sceneTarget(ScrW(), ScrH())
	render.CopyRenderTargetToTexture(scene)
	render.PushRenderTarget(scene)
	VWaterNative.CaptureScene()
	render.PopRenderTarget()
	if not VWaterNative.DrawUnderwater(P) then W.Native.Fail() end
end

---------------------------------------------------------------- the draw hook

local function drawWater()
	local tStart = SysTime()
	local s = W.state
	local eye, ang = EyePos(), EyeAngles()
	local fwd = ang:Forward()

	local vs = render.GetViewSetup(true)
	P.eye, P.fwd, P.right, P.up = eye, fwd, ang:Right(), ang:Up()
	P.fov, P.znear, P.zfar = vs.fov, vs.znear, vs.zfar
	P.aspect = (vs.aspect and vs.aspect > 0) and vs.aspect or ScrW() / ScrH()
	V.drawnFov = P.fov
	P.underwater = inWater(eye)
	V.under = P.underwater
	-- looking away from all the water: no copy of the screen, nothing to draw (under water
	-- the view is treated whether or not the surface is in it)
	if not P.underwater and not VWaterNative.Visible(P) then return end
	-- the mirrored picture fits the view it was made for, and no other
	local m = V.mirrored
	if m and eye:DistToSqr(m.eye) < 16 then
		P.useReflection, P.reflectZ = true, m.z
		V.mirrored, V.pending = nil, false
	else
		P.useReflection = false
	end
	P.time = CurTime()
	water(s)
	environment(eye, fwd)

	-- the engine draws no sky for an eye under water; put it in before the water bends it
	if P.underwater and s.underSky then VWaterNative.DrawSky(P) end

	local t0 = SysTime()
	W.perf.pre = W.perf.pre * 0.98 + (t0 - tStart) * 0.02
	local refract = refractionTarget(ScrW(), ScrH())
	render.CopyRenderTargetToTexture(refract)
	render.PushRenderTarget(refract)
	VWaterNative.CaptureRefraction()
	render.PopRenderTarget()
	local t1 = SysTime()

	P.query = countNumber(s, eye)
	if not VWaterNative.Draw(P) then W.Native.Fail() end
	W.perf.copy = W.perf.copy * 0.98 + (t1 - t0) * 0.02
	W.perf.submit = W.perf.submit * 0.98 + (SysTime() - t1) * 0.02
end

local function onDraw(depth, skybox, skybox3d)
	if mirroring or depth or skybox or skybox3d or not (W.state and W.Native.ok) then return end
	local t0 = SysTime()
	-- the first frames are traced (vwater_trace)
	V.traced = (V.traced or 0) + 1
	local tr = V.traced <= 5
	-- the waves first: the view's update asks for the surface the module is about to draw
	if tr then W.trace("frame %d: waves", V.traced) end
	W.Ripples.Update()
	W.perf.waves = W.perf.waves * 0.98 + (SysTime() - t0) * 0.02
	if tr then W.trace("frame %d: water", V.traced) end
	drawWater()
	if tr then W.trace("frame %d: splashes", V.traced) end
	W.Splash.Draw()
	if tr then W.trace("frame %d: done", V.traced) end
	W.perf.draw = W.perf.draw * 0.98 + (SysTime() - t0) * 0.02
end

function V.Start()
	V.traced = 0
	hook.Add("RenderScene", "VWater_Mirror", function(origin, angles, fov)
		if mirroring then return end
		V.under = false
		V.frame = (V.frame or 0) + 1
		V.eye = Vector(origin.x, origin.y, origin.z)
		-- counts are only good frame after frame
		local s = W.state
		if V.counted and not (s and W.Native.ok and V.counted == V.frame - 1 and mayCount(s)) then forgetCounts() end
		mirror(origin, angles, fov)
	end)
	hook.Add("RenderScreenspaceEffects", "VWater_Underwater", function()
		underwaterView()
	end)
	-- you show up in your own reflection
	hook.Add("ShouldDrawLocalPlayer", "VWater_Mirror", function()
		if mirroring and not (W.state and W.state.reflectionCheap) then return true end
	end)
	hook.Add("PreDrawOpaqueRenderables", "VWater_Mirror", leaveOut)
	hook.Add("PreDrawTranslucentRenderables", "VWater_Mirror", leaveOut)
	hook.Add("PreDrawTranslucentRenderables", "VWater_Draw", function(depth, skybox, skybox3d)
		onDraw(depth, skybox, skybox3d)
	end)
end

function V.Stop()
	hook.Remove("RenderScene", "VWater_Mirror")
	hook.Remove("RenderScreenspaceEffects", "VWater_Underwater")
	hook.Remove("ShouldDrawLocalPlayer", "VWater_Mirror")
	hook.Remove("PreDrawOpaqueRenderables", "VWater_Mirror")
	hook.Remove("PreDrawTranslucentRenderables", "VWater_Mirror")
	V.mirrored, V.pending = nil, false
	if VWaterNative and VWaterNative.ForgetSeen then forgetCounts() end
	hook.Remove("PreDrawTranslucentRenderables", "VWater_Draw")
end
