-- Vanilla Water: simulated water for Garry's Mod, on any map, without RTX Remix.
-- Water type, waves, and the waves and splashes players, objects and bullets make in it, all
-- client side; the server reports where bullets go into the water (sv_bullets.lua) and where
-- explosions go off near it (sv_explosions.lua), and does
-- to floating things what the host's waves do to them (sv_float.lua).
-- Needs the module gmcl_vwater_win64.dll in garrysmod/lua/bin (x86-64 branch of the game).
--
-- Port of RTX Water by Xenthio and SheepyLord. GPL-2.0.

local FILES = {
	"vwater/cl_data.lua",
	"vwater/cl_core.lua",
	"vwater/cl_surface.lua",
	"vwater/cl_depth.lua",
	"vwater/cl_ripples.lua",
	"vwater/cl_bodies.lua",
	"vwater/cl_splash.lua",
	"vwater/cl_float.lua",
	"vwater/cl_native.lua",
	"vwater/cl_render.lua",
	"vwater/cl_menu.lua",
}

if SERVER then
	for _, f in ipairs(FILES) do AddCSLuaFile(f) end
	include("vwater/sv_bullets.lua")
	include("vwater/sv_explosions.lua")
	include("vwater/sv_float.lua")
	return
end

VWater = VWater or {}
for _, f in ipairs(FILES) do include(f) end

-- World brush surfaces exist from InitPostEntity on.
hook.Add("InitPostEntity", "VWater_Boot", function()
	timer.Simple(1, function() VWater.Start() end)
end)
