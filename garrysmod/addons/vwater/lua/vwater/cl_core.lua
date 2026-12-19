-- Vanilla Water core: settings, water types and the map's own water materials.
--
-- How it works:
-- * Source draws what lies below an opaque water surface only into its refraction
--   texture. The map's water materials are flagged translucent, which makes it draw the
--   underwater world in the main view.
-- * The engine's own surface is not drawn (vwater_hide_engine). The module draws every
--   world water surface instead (cl_render.lua), bent into waves by its simulation, which
--   cl_bodies.lua feeds.
-- * The engine's own water effects are flat sprites at the map's water height. Its ripple
--   and wake quads are hidden while this addon draws the surface (its waves are real), and
--   the spray of bullet and body splashes while it makes splashes of its own.
-- Water on brush entities (func_water_analog...) is left as the map has it.

VWater = VWater or {}
local W = VWater
local D = VWater_Data

local MATERIAL_VAR_NO_DRAW = 4
local MATERIAL_VAR_TRANSLUCENT = 2097152

-- The engine's water effect materials (client.dll's effects): FX_WaterRipple's quad, which
-- bullets, splashes and explosions leave on the water, and vehicles' wakes; the spray of
-- FX_GunshotSplash (bullets, and bodies going in). Explosions keep their columns (splash1,
-- splash3).
local EFFECT_WAKES = { "effects/splashwake1", "effects/splashwake3", "effects/splashwake4" }
local EFFECT_SPRAY = { "effects/splash2" }

function W.log(fmt, ...)
	MsgC(Color(90, 200, 255), "[VanillaWater] ", Color(225, 225, 225), string.format(fmt, ...), "\n")
end
local log = W.log

-- vwater_trace 1: every step of a start goes to data/vwater_trace.txt as it happens, so that
-- after a freeze the last line says where it stopped.
local traceCv = CreateClientConVar("vwater_trace", "0", false, false, "Write start-up steps to data/vwater_trace.txt (to find a freeze)", 0, 1)
function W.trace(fmt, ...)
	if not traceCv:GetBool() then return end
	file.Append("vwater_trace.txt", string.format("%.3f ", SysTime()) .. string.format(fmt, ...) .. "\n")
end
local trace = W.trace

-- Game-thread time, in seconds, averaged over recent frames and scans (vwater_status).
W.perf = W.perf or { draw = 0, scan = 0 }
W.perf.copy, W.perf.submit, W.perf.pre, W.perf.waves = W.perf.copy or 0, W.perf.submit or 0, W.perf.pre or 0, W.perf.waves or 0 -- of the draw: the screen copy, the water's draw calls

---------------------------------------------------------------- settings

local function cvar(name, default, help, lo, hi)
	return CreateClientConVar(name, default, true, false, help, lo, hi)
end

W.cv = {
	enable = cvar("vwater_enable", "1", "Draw water with Vanilla Water", 0, 1),
	type = cvar("vwater_type", "auto", "Water type: auto, " .. table.concat(D.order.types, ", ")),
	waves = cvar("vwater_waves", "auto", "Wave pattern: auto, " .. table.concat(D.order.waves, ", ")),
	strength = cvar("vwater_wave_strength", "1", "Strength of the small waves", 0, 3),
	speed = cvar("vwater_wave_speed", "1", "Wave speed multiplier", 0, 5),
	direction = cvar("vwater_wave_direction", "35", "Direction the waves travel, degrees", 0, 360),
	scale = cvar("vwater_wave_scale", "1", "Wave size multiplier", 0.25, 4),
	gerstnerHeight = cvar("vwater_gerstner_height", "1", "Height of the Gerstner waves (multiplier; with the Gerstner wave pattern)", 0, 1.6),
	gerstnerFloat = cvar("vwater_gerstner_buoyancy", "1", "How much the Gerstner waves lift, rock and drift floating things (when you host the game)", 0, 2),
	gerstnerSharp = cvar("vwater_gerstner_sharpness", "0.55", "How sharp the Gerstner waves' crests are (0: round, 1: sharp)", 0, 1),
	interaction = cvar("vwater_interaction", "1", "Waves from players, NPCs and objects", 0, 1),
	interactionStrength = cvar("vwater_interaction_strength", "1", "How hard bodies and bullets push the water", 0, 3),
	reach = cvar("vwater_interaction_reach", "1", "How far waves from bodies and bullets travel before they die out (multiplier)", 0.25, 4),
	threads = cvar("vwater_threads", "0", "Processor threads the waves are worked out on (0: by your processor's cores)", 0, 8),
	quality = cvar("vwater_interaction_quality", "2", "Wave detail: 1 low, 2 medium, 3 high", 1, 3),
	bullets = cvar("vwater_bullets", "1", "Bullet impacts make waves", 0, 1),
	explosions = cvar("vwater_explosions", "1", "Explosions over or in water make waves, foam and splashes", 0, 1),
	splashes = cvar("vwater_splashes", "1", "Splashes: drops, sheets and jets thrown up by bodies and bullets", 0, 1),
	splashStrength = cvar("vwater_splash_strength", "1", "How high and how much water splashes (multiplier)", 0, 3),
	splashDrops = cvar("vwater_splash_drops", "200", "Splash drops in the air at most", 0, 1000),
	splashRandom = cvar("vwater_splash_randomness", "0.5", "How much splashes vary (0: the same every time)", 0, 1),
	foam = cvar("vwater_foam", "1", "Foam where waves break, bodies churn the water and things splash (needs waves from objects)", 0, 1),
	foamAmount = cvar("vwater_foam_amount", "1", "How much foam is made (multiplier)", 0, 3),
	foamLife = cvar("vwater_foam_life", "5", "About how long foam takes to fade, seconds", 1, 30),
	maxTiles = cvar("vwater_max_tiles", "0", "Most 64-unit tiles of water simulated at once (0: no limit; big wakes cost a lot)", 0, 100000),
	drawRadius = cvar("vwater_draw_radius", "0", "Water interaction is drawn only within this many units of the camera (0: no limit, all in view)", 0, 20000),
	noBudget = cvar("vwater_no_budget", "0", "Draw all water interaction in view, however much (no vertex limit; can cost fps)", 0, 1),
	maxProp = cvar("vwater_max_prop_size", "1150", "Widest prop that pushes the water, units (0: no limit; very large ones cost a lot)", 0, 8192),
	refraction = cvar("vwater_refraction", "1", "How much the waves distort what lies below", 0, 3),
	depth = cvar("vwater_depth", "1", "Clear shallows and dark deep water, from the map's real depth", 0, 1),
	shoreFoam = cvar("vwater_shore_foam", "1", "Foam where the water meets land: how thick (0: none)", 0, 2),
	shoreWidth = cvar("vwater_shore_width", "24", "How far shoreline foam reaches from land, units", 4, 48),
	reflections = cvar("vwater_reflections", "1", "Mirror the world in the water (draws the view a second time)", 0, 1),
	reflectionScale = cvar("vwater_reflection_scale", "0.5", "Resolution of the reflections, share of the screen's", 0.25, 1),
	reflectionSkip = cvar("vwater_reflection_skip", "1", "No mirrored view while no water can be seen", 0, 1),
	showStats = cvar("vwater_show_stats", "0", "Show where the water's time goes, on the screen (for finding what is slow)", 0, 1),
	reflectionCheap = cvar("vwater_reflection_cheap", "0", "Cheaper reflections: no entities in them (props, players, NPCs)", 0, 1),
	underSky = cvar("vwater_underwater_sky", "1", "Show the sky when looking up from under water", 0, 1),
	underWobble = cvar("vwater_underwater_wobble", "1", "How much the view wavers under water (0: not at all)", 0, 2),
	underRays = cvar("vwater_underwater_rays", "1", "Sun shafts under water: how bright (0: none)", 0, 2),
	floating = cvar("vwater_floating", "1", "Waves push and rock floating things (when you host the game)", 0, 1),
	wavePush = cvar("vwater_wave_push", "1", "How hard waves push and rock floating things", 0, 3),
	hideEngine = cvar("vwater_hide_engine", "1", "Hide the game's own water surface (0 to troubleshoot)", 0, 1),
	custom = cvar("vwater_custom", "0", "Use vwater_color/clarity/ior instead of the water type's look", 0, 1),
	color = cvar("vwater_color", "0.62 0.89 0.97", "Custom water colour: what survives the clarity distance (r g b, 0-1)"),
	clarity = cvar("vwater_clarity", "150", "Custom water clarity: distance in units for the colour above", 5, 5000),
	ior = cvar("vwater_ior", "1.333", "Custom water index of refraction", 1, 2),
}

-- The quality preset the settings are at, or nil if they match none.
function W.Preset()
	for _, id in ipairs(D.order.presets) do
		local all = true
		for name, value in pairs(D.presets[id].values) do
			local c = GetConVar(name)
			all = all and c ~= nil and math.abs(c:GetFloat() - value) < 0.001
		end
		if all then return id end
	end
end

function W.ApplyPreset(id)
	local preset = D.presets[id]
	if not preset then return false end
	for name, value in pairs(preset.values) do RunConsoleCommand(name, tostring(value)) end
	return true
end

-- Map profiles. Map addons can answer hook "VWater_MapProfile" (map name) with a
-- table: type, waves, wave_strength, wave_speed, wave_scale, interaction.
W.BuiltinProfiles = {
	gm_construct = { type = "lake", waves = "ripple" },
}

function W.Resolve()
	local p = W.profile or {}
	local t = W.cv.type:GetString()
	if not D.types[t] then t = (D.types[p.type or ""] and p.type) or W.detectedType or "lake" end
	local w = W.cv.waves:GetString()
	if not D.waves[w] then w = (D.waves[p.waves or ""] and p.waves) or "ripple" end
	local interaction = W.cv.interaction:GetBool() and p.interaction ~= false
	return {
		type = t,
		waves = w,
		strength = W.cv.strength:GetFloat() * (p.wave_strength or 1),
		speed = W.cv.speed:GetFloat() * (p.wave_speed or 1),
		direction = W.cv.direction:GetFloat(),
		scale = math.max(W.cv.scale:GetFloat() * (p.wave_scale or 1), 0.05),
		gerstnerHeight = math.Clamp(W.cv.gerstnerHeight:GetFloat(), 0, 1.6),
		gerstnerSharp = math.Clamp(W.cv.gerstnerSharp:GetFloat(), 0, 1),
		gerstnerFloat = math.Clamp(W.cv.gerstnerFloat:GetFloat(), 0, 2),
		interaction = interaction,
		interactionStrength = W.cv.interactionStrength:GetFloat(),
		reach = math.Clamp(W.cv.reach:GetFloat(), 0.25, 4),
		threads = math.Clamp(math.floor(W.cv.threads:GetFloat()), 0, 8),
		quality = math.Clamp(W.cv.quality:GetInt(), 1, 3),
		bullets = W.cv.bullets:GetBool(),
		explosions = W.cv.explosions:GetBool(),
		-- splashes come from what the interaction tracks
		splashes = interaction and W.cv.splashes:GetBool(),
		splashStrength = math.Clamp(W.cv.splashStrength:GetFloat(), 0, 3),
		splashDrops = math.Clamp(W.cv.splashDrops:GetInt(), 0, 1000),
		splashRandom = math.Clamp(W.cv.splashRandom:GetFloat(), 0, 1),
		hideEngine = W.cv.hideEngine:GetBool(),
		realDepth = W.cv.depth:GetBool(),
		floating = interaction and W.cv.floating:GetBool(),
		wavePush = math.Clamp(W.cv.wavePush:GetFloat(), 0, 3),
		underSky = W.cv.underSky:GetBool(),
		underWobble = math.Clamp(W.cv.underWobble:GetFloat(), 0, 2),
		underRays = math.Clamp(W.cv.underRays:GetFloat(), 0, 2),
		reflections = W.cv.reflections:GetBool(),
		reflectionScale = math.Clamp(W.cv.reflectionScale:GetFloat(), 0.25, 1),
		reflectionSkip = W.cv.reflectionSkip:GetBool(),
		reflectionCheap = W.cv.reflectionCheap:GetBool(),
		shoreFoam = math.Clamp(W.cv.shoreFoam:GetFloat(), 0, 2),
		shoreWidth = math.Clamp(W.cv.shoreWidth:GetFloat(), 4, 48),
		-- 0: none (the simulation is what makes it, so none without the interaction either)
		foam = (interaction and W.cv.foam:GetBool()) and math.Clamp(W.cv.foamAmount:GetFloat(), 0, 3) or 0,
		foamLife = math.Clamp(W.cv.foamLife:GetFloat(), 1, 30),
		maxProp = math.Clamp(W.cv.maxProp:GetFloat(), 0, 8192),
		maxTiles = math.Clamp(W.cv.maxTiles:GetFloat(), 0, 100000),
		drawRadius = math.Clamp(W.cv.drawRadius:GetFloat(), 0, 20000),
		noBudget = W.cv.noBudget:GetBool(),
	}
end

-- Closest water type to the map's own water colour ($fogcolor), so maps look like
-- their authors meant: murky ponds stay murky, swimming pools stay blue.
function W.DetectType(materialNames)
	local best, bestD
	for name in pairs(materialNames) do
		local m = Material(name)
		local fc = (not m:IsError()) and m:GetVector("$fogcolor")
		if fc and (fc.x + fc.y + fc.z) > 0 then
			local fogEnd = m:GetFloat("$fogend") or 0
			for id, t in pairs(D.types) do
				local c = t.match
				local d = (fc.x - c[1]) ^ 2 + (fc.y - c[2]) ^ 2 + (fc.z - c[3]) ^ 2
				-- short fog (under ~200 units) reads as cloudy water
				if fogEnd > 0 and fogEnd < 200 and (id == "murky" or id == "muddy") then d = d * 0.5 end
				if not bestD or d < bestD then best, bestD = id, d end
			end
			break
		end
	end
	return best
end

---------------------------------------------------------------- the map's water materials

W.original = W.original or {}

-- What we change on materials is kept on disk as well: they are not restored
-- while a map unloads (see W.Stop), and a material another map shares may still be cached,
-- with our flags, when the next map starts.
local ORIGINALS = "vwater/originals.json"

local function saveOriginals()
	if next(W.original) == nil then
		file.Delete(ORIGINALS)
		return
	end
	file.CreateDir("vwater")
	file.Write(ORIGINALS, util.TableToJSON(W.original))
end

-- A material left over from another map can be there with none of its variables.
local function usable(m)
	return not m:IsError() and m:GetInt("$flags") ~= nil
end

-- Sets or clears flag bits of a material.
local function setBits(m, mask, bits)
	local f = m:GetInt("$flags")
	local new = bit.bor(bit.band(f, bit.bnot(mask)), bits)
	if new ~= f then m:SetInt("$flags", new) end
end

-- Changes the bits in `mask` to `bits`, remembering what they were.
local function change(name, mask, bits)
	local m = Material(name)
	if not usable(m) then return false end
	local o = W.original[name]
	if not o then
		o = { mask = 0, bits = 0 }
		W.original[name] = o
	end
	local unseen = bit.band(mask, bit.bnot(o.mask))
	if unseen ~= 0 then
		o.bits = bit.bor(o.bits, bit.band(m:GetInt("$flags"), unseen))
		o.mask = bit.bor(o.mask, unseen)
		saveOriginals()
	end
	setBits(m, mask, bits)
	return true
end

-- Holds a material's whole-number variable at a value, or with none puts back what it was.
-- Call after change() for the same material.
local function hold(name, var, key, value)
	local o = W.original[name]
	if not o then return end
	local m = Material(name)
	if value then
		if not o[key] then
			o[key] = m:GetInt(var) or 0
			saveOriginals()
		end
		if m:GetInt(var) ~= value then m:SetInt(var, value) end
	elseif o[key] then
		m:SetInt(var, o[key])
		o[key] = nil
		saveOriginals()
	end
end

-- The mirrored view looks from under the surface, where the engine fogs everything with the
-- water material's own fog. It is switched off while the view is above the water (where
-- nothing else shows it) and put back for looking from below. It stays that way between
-- frames: a change made around the mirrored view alone may come too late with multicore
-- rendering.
function W.WaterFog(off)
	for name in pairs(W.Surface.worldMaterials) do
		hold(name, "$fogenable", "fog", off and 0 or nil)
	end
end

local function restore(name)
	local o = W.original[name]
	if not o then return false end
	local m = Material(name)
	if usable(m) then
		setBits(m, o.mask, o.bits)
		if o.cheap then m:SetInt("$forcecheap", o.cheap) end
		if o.fog then m:SetInt("$fogenable", o.fog) end
	end
	W.original[name] = nil
	return true
end

local function restoreMaterials()
	for name in pairs(table.Copy(W.original)) do restore(name) end
	saveOriginals()
end

-- Puts back materials a previous map left changed.
local function recoverOriginals()
	local saved = util.JSONToTable(file.Read(ORIGINALS, "DATA") or "", false, true) or {}
	local n = 0
	for name, o in pairs(saved) do
		if istable(o) and o.mask and o.bits then
			W.original[name] = o
			n = n + 1
		end
	end
	restoreMaterials()
	if n > 0 then log("restored %d materials an earlier map left changed", n) end
end

local function applyMaterials(s)
	local n = 0
	local flags = MATERIAL_VAR_TRANSLUCENT + (s.hideEngine and MATERIAL_VAR_NO_DRAW or 0)
	for name in pairs(W.Surface.worldMaterials) do
		if change(name, MATERIAL_VAR_TRANSLUCENT + MATERIAL_VAR_NO_DRAW, flags) then
			-- The engine draws "expensive" water in passes of its own, and puts what lies
			-- below the water only into a texture its water surface shows: with that surface
			-- hidden there would be nothing under the water. $forcecheap keeps the whole
			-- world in the main view.
			hold(name, "$forcecheap", "cheap", s.hideEngine and 1 or nil)
			n = n + 1
		end
	end
	local function effects(names, hide)
		for _, name in ipairs(names) do
			if hide then
				change(name, MATERIAL_VAR_NO_DRAW, MATERIAL_VAR_NO_DRAW)
			elseif restore(name) then
				saveOriginals()
			end
		end
	end
	effects(EFFECT_WAKES, true)
	effects(EFFECT_SPRAY, s.splashes)
	return n
end

---------------------------------------------------------------- lifecycle

function W.Refresh(force)
	if not W.running then return end
	local s = W.Resolve()
	local old = W.state
	W.state = s
	trace("refresh: materials")
	local n = applyMaterials(s)
	trace("refresh: module surface")
	W.Native.Apply(force)
	trace("refresh: ripples, splashes")
	W.Ripples.Configure(s)
	W.Splash.Configure(s)
	trace("refresh: done")
	if force or not old or old.type ~= s.type or old.waves ~= s.waves then
		log("%s, %s waves on %d water materials", D.types[s.type].label, string.lower(D.waves[s.waves].label), n)
	end
	hook.Run("VWater_StateChanged", s, old)
end

local function scheduleRefresh()
	timer.Create("VWater_Refresh", 0.15, 1, function()
		if not W.cv.enable:GetBool() then
			W.Stop()
		elseif W.running then
			W.Refresh()
		else
			W.Start()
		end
	end)
end

W.ScheduleRefresh = scheduleRefresh
for _, c in pairs(W.cv) do
	cvars.AddChangeCallback(c:GetName(), scheduleRefresh, "VWater")
end

-- A problem that keeps the water off for good (until the player acts): said in the chat and
-- on the screen, once each, because the water just stays off otherwise and the console is
-- not somewhere anyone looks.
local noticed = {}
local function notice(id, line1, line2)
	if noticed[id] then return end
	noticed[id] = true
	local shownUntil = RealTime() + 40
	timer.Simple(4, function() -- the chat is not up when the map has only just loaded
		chat.AddText(Color(255, 90, 90), "[Vanilla Water] ", Color(255, 255, 255), line1 .. " " .. line2)
	end)
	hook.Add("HUDPaint", "VWater_Notice_" .. id, function()
		local left = shownUntil - RealTime()
		if left <= 0 then hook.Remove("HUDPaint", "VWater_Notice_" .. id) return end
		local a = math.Clamp(left / 3, 0, 1) * 255 -- fades out at the end
		local x = ScrW() / 2
		draw.SimpleTextOutlined(line1, "DermaLarge", x, ScrH() * 0.12, Color(255, 90, 90, a), TEXT_ALIGN_CENTER, TEXT_ALIGN_CENTER, 2, Color(0, 0, 0, a))
		draw.SimpleTextOutlined(line2, "DermaDefaultBold", x, ScrH() * 0.12 + 32, Color(255, 255, 255, a), TEXT_ALIGN_CENTER, TEXT_ALIGN_CENTER, 1, Color(0, 0, 0, a))
	end)
end

-- The DLL is older than the addon.
function W.WarnOutdated()
	notice("outdated", "Vanilla Water is OFF: its DLL is not up to date.",
		"Close the game and replace garrysmod/lua/bin/gmcl_vwater_win64.dll with the new one.")
end

-- The game runs on the DirectX 11 or 12 shaderapi (a launch option), which the water cannot draw on.
function W.WarnShaderApi(api)
	notice("shaderapi", "Vanilla Water is OFF: the game is running on " .. api .. ".",
		"The water only draws on the default DirectX 9 renderer. Remove -shaderapi " .. api .. " from the launch options to use it.")
end

function W.Start()
	if W.running then W.Stop() end
	if not W.recovered then
		recoverOriginals()
		W.recovered = true
	end
	if not W.cv.enable:GetBool() then return end
	trace("start: loading the module")
	if not W.Native.Load() then
		log("off: %s", W.Native.error)
		if W.Native.outdated then W.WarnOutdated() end
		if W.Native.wrongApi then W.WarnShaderApi(W.Native.wrongApi) end
		return
	end
	trace("start: module loaded, finding the water")
	local map = game.GetMap()
	W.profile = hook.Run("VWater_MapProfile", map) or W.BuiltinProfiles[map]
	local found = W.Surface.Discover()
	if found.faces == 0 then
		log("no world water on %s", map)
		return
	end
	W.detectedType = W.DetectType(W.Surface.worldMaterials)
	W.running = true
	trace("start: %d faces, refreshing", found.faces)
	W.Refresh(true)
	trace("start: ripples")
	W.Ripples.Start()
	trace("start: render hooks")
	W.Render.Start()
	trace("start: running")
	-- other addons and the game can change the materials back; keep our flags
	timer.Create("VWater_Maintain", 5, 0, function()
		if W.running and W.state then
			applyMaterials(W.state)
			W.Native.Check()
		end
	end)
	log("%d water faces on %d planes (%d tiles), type %s%s", found.faces, found.planes, found.tiles, W.state.type,
		W.profile and " from the map profile" or (W.detectedType and " matched to the map's water" or ""))
	hook.Run("VWater_Started", W.state)
end

-- unloading: the map is going away. Its materials go with it, and changing them now
-- leaves queued render work that GMod runs after they are freed (a crash on map
-- change), so they are left alone; shared ones are put back by the next start.
function W.Stop(unloading)
	if not W.running then return end
	W.running = false
	W.Render.Stop()
	timer.Remove("VWater_Maintain")
	W.Ripples.Stop()
	W.Native.Stop()
	if unloading then W.original = {} else restoreMaterials() end
	local old = W.state
	W.state = nil
	hook.Run("VWater_StateChanged", nil, old)
	log("stopped")
end

-- Public helpers for other addons
function W.GetState() return W.state end
function W.IsCalm() return not W.state or W.state.waves == "calm" or W.state.strength <= 0.01 end

hook.Add("ShutDown", "VWater_Shutdown", function() W.Stop(true) end)

concommand.Add("vwater_reload", function() W.Start() end, nil, "Rebuild Vanilla Water for this map")
concommand.Add("vwater_reset", function()
	for _, c in pairs(W.cv) do RunConsoleCommand(c:GetName(), c:GetDefault()) end
end, nil, "Reset all Vanilla Water settings")
concommand.Add("vwater_preset", function(_, _, args)
	local id = string.lower(args and args[1] or "")
	if W.ApplyPreset(id) then
		log("%s preset", D.presets[id].label)
	else
		local now = W.Preset()
		log("vwater_preset %s (now: %s)", table.concat(D.order.presets, " | "), now and D.presets[now].label or "custom")
	end
end, function(command)
	local out = {}
	for _, id in ipairs(D.order.presets) do out[#out + 1] = command .. " " .. id end
	return out
end, "Set Vanilla Water to a quality preset")
concommand.Add("vwater_status", function()
	local s = W.state
	if not s then log("not running%s", W.Native.error and (": " .. W.Native.error) or "") return end
	log("type %s, waves %s, strength %.2f, speed %.2f, direction %.0f, scale %.2f, interaction %s",
		s.type, s.waves, s.strength, s.speed, s.direction, s.scale, tostring(s.interaction))
	local st = VWaterNative.Stats()
	log("game thread %.3f ms a frame drawing, %.3f ms a scan; %d tiles, %d wave tiles, %d vertices, %.2f ms per update on %d threads; %d bodies",
		W.perf.draw * 1000, W.perf.scan * 1000, st.tilesTotal, st.tiles, st.verts, st.ms, st.threads or 1, st.bodies)
	log("update %.2f ms, of the simulation %.2f ms (bodies %.2f, waves %.2f, foam %.2f) in %d steps; %d tiles simulated",
		st.ms, st.simMs or 0, st.bodyMs or 0, st.waveMs or 0, st.foamMs or 0, st.simSteps or 0, st.simTiles or 0)
	log("of the drawing: wave update %.3f ms, view set-up %.3f ms, screen copy %.3f ms, water draw calls %.3f ms; %d draw calls, %d meshes kept on the card%s",
		W.perf.waves * 1000, W.perf.pre * 1000, W.perf.copy * 1000, W.perf.submit * 1000, st.draws, st.buffers or 0,
		(st.bufferError or "") ~= "" and (" (" .. st.bufferError .. ")") or "")
	log("depth known for %d of %d tiles", W.Depth.done or 0, W.Depth.total or 0)
	log("floating things: %s", not s.floating and "not pushed (off)"
		or (not W.Float.Listens() and "not pushed (you are not hosting, or the server lacks the addon)")
		or string.format("%d pushed in the last report", W.Float.count))
	log("draw calls %d, refraction %s, reflection %s, render thread %s%s; %d drops in the air", st.draws,
		tostring(st.refraction), tostring(st.reflection), st.jobsOnRenderThread and "separate" or "same",
		st.renderError ~= "" and (", error: " .. st.renderError) or "", W.Splash.Count())
end)

-- vwater_show_stats: where the water's time goes
hook.Add("HUDPaint", "VWater_Stats", function()
	if not W.cv.showStats:GetBool() or not VWaterNative or not W.Native.ok then return end
	local st = VWaterNative.Stats()
	local lines = {
		string.format("Vanilla Water: %.1f ms an update (%d vertices, %d wave tiles drawn)", st.ms, st.verts, st.tiles),
		string.format("simulation %.1f ms in %d steps: bodies %.1f, waves %.1f, foam %.1f   (%d tiles, %d asleep, %d bodies, %d threads)",
			st.simMs or 0, st.simSteps or 0, st.bodyMs or 0, st.waveMs or 0, st.foamMs or 0, st.simTiles or 0, st.simSleeping or 0, st.bodies or 0, st.threads or 1),
		string.format("mesh and the rest %.1f ms; game thread %.2f ms a frame drawing (waves %.2f, set-up %.2f, screen copy %.2f, draw calls %.2f; %d calls)", math.max(0, st.ms - (st.simMs or 0)), W.perf.draw * 1000, W.perf.waves * 1000, W.perf.pre * 1000, W.perf.copy * 1000, W.perf.submit * 1000, st.draws),
	}
	for i, l in ipairs(lines) do
		draw.SimpleText(l, "DermaDefault", 11, 41 + i * 15, Color(0, 0, 0, 200))
		draw.SimpleText(l, "DermaDefault", 10, 40 + i * 15, Color(255, 255, 255))
	end
end)
