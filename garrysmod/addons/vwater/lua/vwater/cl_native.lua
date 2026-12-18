-- The module (lua/bin/gmcl_vwater_win64.dll): it builds the water surface and simulates its
-- waves on a worker thread, and draws both with its own Direct3D 9 shaders.

local W = VWater
local N = W.Native or {}
W.Native = N

function N.Load()
	if N.ok then return true end
	if N.dead then return false end
	if jit.arch ~= "x64" then
		N.error = "needs the x86-64 branch of Garry's Mod (Properties > Betas)"
		return false
	end
	if not util.IsBinaryModuleInstalled("vwater") then
		N.error = "garrysmod/lua/bin/gmcl_vwater_win64.dll is not installed" -- checked again on the next start
		return false
	end
	local ok, err = pcall(require, "vwater")
	if not ok or not VWaterNative then
		N.error = "the module did not load: " .. tostring(err)
		return false
	end
	if (VWaterNative.Version or 0) < 12 then
		N.error = "garrysmod/lua/bin/gmcl_vwater_win64.dll is out of date: close the game and replace it"
		N.outdated = true
		return false
	end
	-- the water is drawn with the Direct3D 9 device inside shaderapidx9.dll: the DirectX 11
	-- and 12 shaderapis (-shaderapi shaderapidx12) have none, and cannot change within a session
	local api = VWaterNative.ShaderApi() or ""
	if api ~= "" and api ~= "shaderapidx9" then
		N.error = "the game is running on " .. api .. ", but the water only draws on the default DirectX 9 renderer"
		N.wrongApi, N.dead = api, true
		return false
	end
	W.trace("module: Init")
	local inited, why = VWaterNative.Init()
	W.trace("module: Init returned %s", tostring(inited))
	if not inited then
		N.error = why
		return false
	end
	N.ok, N.error = true, nil
	return true
end

-- The discovered water planes in the module's format (same order as S.planes).
function N.SurfaceTable()
	local planes = {}
	for i, plane in ipairs(W.Surface.planes) do
		plane.index = i
		planes[i] = { z = plane.z, polys = plane.polys }
	end
	return planes
end

function N.Apply(surfaceChanged)
	if surfaceChanged or not N.surfaceSet then
		W.trace("module: SetSurface")
		N.tiles = VWaterNative.SetSurface(N.SurfaceTable())
		N.surfaceSet = true
		W.trace("module: depth survey")
		W.Depth.Start()
		W.trace("module: surface set, %s tiles", tostring(N.tiles))
	end
end

function N.Stop()
	W.Depth.Stop()
	if N.surfaceSet then VWaterNative.Shutdown() end
	N.surfaceSet = false
end

-- Tells the console what the renderer could not do, once per problem.
function N.Check()
	local e = VWaterNative.Stats().renderError
	if e ~= "" and e ~= N.renderError then W.log("renderer: %s", e) end
	N.renderError = e
end

-- The render queue cannot be used: the module stays off until the game restarts.
function N.Fail()
	local e = VWaterNative.Stats().renderError
	N.ok, N.dead = false, true
	N.error = e ~= "" and e or "the render queue cannot be used"
	W.log("stopping: %s", N.error)
	timer.Simple(0, function() W.Stop() end)
end
