-- Settings panel: Spawn menu > Utilities > Vanilla Water.

local W = VWater
local D = VWater_Data

local function combo(panel, label, convar, choices)
	local box = panel:ComboBox(label)
	box:SetSortItems(false) -- as listed, not alphabetically
	local current = GetConVar(convar):GetString()
	for _, c in ipairs(choices) do
		box:AddChoice(c[1], c[2], c[2] == current)
	end
	box.OnSelect = function(_, _, _, data) RunConsoleCommand(convar, data) end
	return box
end

local function build(panel)
	panel:ClearControls()
	panel:Help("Simulated water on any map: water type, waves, and the waves players, objects and bullets make in it.")
	panel:CheckBox("Enable Vanilla Water", "vwater_enable")

	local preset = panel:ComboBox("Quality preset")
	preset:SetSortItems(false) -- Minimal to Ultra, not alphabetically
	for _, id in ipairs(D.order.presets) do preset:AddChoice(D.presets[id].label, id) end
	local sync  -- (set below: the boxes that do not follow their settings by themselves)
	preset.OnSelect = function(_, _, _, id)
		W.ApplyPreset(id)
		timer.Simple(0.1, sync)
	end
	panel:Help("Presets set the performance options and leave the water's look alone. Minimal turns off waves from objects, splashes, foam and reflections.")

	local types = { { "Auto (map default)", "auto" } }
	for _, id in ipairs(D.order.types) do types[#types + 1] = { D.types[id].label, id } end
	combo(panel, "Water type", "vwater_type", types)

	local waves = { { "Auto (map default)", "auto" } }
	for _, id in ipairs(D.order.waves) do waves[#waves + 1] = { D.waves[id].label, id } end
	combo(panel, "Waves", "vwater_waves", waves)
	panel:NumSlider("Small wave strength", "vwater_wave_strength", 0, 3, 2)
	panel:NumSlider("Wave speed", "vwater_wave_speed", 0, 5, 2)
	panel:NumSlider("Wave direction", "vwater_wave_direction", 0, 360, 0)
	panel:NumSlider("Wave size", "vwater_wave_scale", 0.25, 4, 2)
	panel:NumSlider("Gerstner wave height (with the Gerstner waves pattern)", "vwater_gerstner_height", 0, 1.6, 2)
	panel:NumSlider("Gerstner wave sharpness", "vwater_gerstner_sharpness", 0, 1, 2)

	panel:NumSlider("Refraction distortion", "vwater_refraction", 0, 3, 2)
	panel:CheckBox("Real depth: clear shallows, dark deep water", "vwater_depth")
	panel:NumSlider("Shoreline foam (0 = none)", "vwater_shore_foam", 0, 2, 2)
	panel:NumSlider("Shoreline foam width", "vwater_shore_width", 4, 48, 0)
	panel:CheckBox("World reflections (costs frame rate)", "vwater_reflections")
	panel:NumSlider("Reflection resolution", "vwater_reflection_scale", 0.25, 1, 2)
	panel:CheckBox("Cheap reflections: map and sky, no props or players", "vwater_reflection_cheap")
	panel:CheckBox("Skip reflections while no water is in sight", "vwater_reflection_skip")
	panel:CheckBox("Under water: show the sky", "vwater_underwater_sky")
	panel:NumSlider("Under water: wavering view", "vwater_underwater_wobble", 0, 2, 2)
	panel:NumSlider("Under water: sun shafts", "vwater_underwater_rays", 0, 2, 2)

	panel:CheckBox("Waves from players, NPCs and objects", "vwater_interaction")
	panel:CheckBox("Bullet impacts make waves", "vwater_bullets")
	panel:CheckBox("Explosions make waves, foam and splashes", "vwater_explosions")
	panel:CheckBox("Waves push floating things (host only)", "vwater_floating")
	panel:NumSlider("Wave push strength", "vwater_wave_push", 0, 3, 2)
	panel:NumSlider("Gerstner waves lift and rock floating things (host only)", "vwater_gerstner_buoyancy", 0, 2, 2)
	panel:NumSlider("How hard bodies push the water", "vwater_interaction_strength", 0, 3, 2)
	panel:NumSlider("Wave reach (how far waves travel before they die out)", "vwater_interaction_reach", 0.25, 4, 2)
	panel:NumSlider("CPU threads for the waves (0 = auto)", "vwater_threads", 0, 8, 0)
	panel:CheckBox("Splashes: drops, sheets and jets thrown up by bodies and bullets", "vwater_splashes")
	panel:NumSlider("Splash strength", "vwater_splash_strength", 0, 3, 2)
	panel:NumSlider("Splash randomness (0 = the same every time)", "vwater_splash_randomness", 0, 1, 2)
	panel:NumSlider("Widest prop that pushes the water, units (0 = no limit)", "vwater_max_prop_size", 0, 4096, 0)
	panel:NumSlider("Draw radius for water interaction, units (0 = no limit, all in view)", "vwater_draw_radius", 0, 10000, 0)
	panel:NumSlider("Most water tiles simulated at once (0 = no limit)", "vwater_max_tiles", 0, 10000, 0)
	panel:CheckBox("No limit on how much water interaction is drawn (can cost fps)", "vwater_no_budget")
	panel:NumSlider("Maximum airborne droplets", "vwater_splash_drops", 0, 1000, 0)
	panel:CheckBox("Foam: wakes, splashes and breaking waves", "vwater_foam")
	panel:NumSlider("Foam amount", "vwater_foam_amount", 0, 3, 2)
	panel:NumSlider("Foam lifetime (seconds)", "vwater_foam_life", 1, 30, 0)
	local DETAIL = { { "Low", "1" }, { "Medium", "2" }, { "High", "3" } }
	local detail = combo(panel, "Wave detail", "vwater_interaction_quality", DETAIL)
	panel:NumSlider("Wave mesh updates per second (0 = every frame)", "vwater_interaction_rate", 0, 120, 0)

	panel:Help("Custom water look:")
	panel:CheckBox("Use a custom colour and clarity", "vwater_custom")
	local mixer = vgui.Create("DColorMixer", panel)
	mixer:SetPalette(false)
	mixer:SetAlphaBar(false)
	mixer:SetTall(140)
	local c = string.Explode(" ", GetConVar("vwater_color"):GetString())
	mixer:SetColor(Color((tonumber(c[1]) or 0.6) * 255, (tonumber(c[2]) or 0.9) * 255, (tonumber(c[3]) or 1) * 255))
	mixer.ValueChanged = function(_, col)
		timer.Create("VWater_Color", 0.2, 1, function()
			RunConsoleCommand("vwater_color", string.format("%.3f %.3f %.3f", col.r / 255, col.g / 255, col.b / 255))
		end)
	end
	panel:AddItem(mixer)
	panel:NumSlider("Clarity (units for that colour)", "vwater_clarity", 5, 2000, 0)
	panel:NumSlider("Refraction index", "vwater_ior", 1, 2, 3)

	panel:CheckBox("Hide the game's own water surface", "vwater_hide_engine")

	local status = panel:Help("")
	function sync()
		if not IsValid(status) then return end
		local id = W.Preset()
		preset:SetValue(id and D.presets[id].label or "Custom")
		local d = DETAIL[math.Clamp(GetConVar("vwater_interaction_quality"):GetInt(), 1, 3)]
		detail:SetValue(d[1])
	end
	local function refresh()
		if not IsValid(status) then return end
		sync()
		local s = W.state
		if not s then
			status:SetText(W.Native.error and ("Off: " .. W.Native.error) or "Not active on this map.")
		else
			local st = VWaterNative.Stats()
			status:SetText(string.format("%s, %s. Bodies in the water: %d, %d wave tiles, %d vertices, %.2f ms per update. Splash drops: %d.%s",
				D.types[s.type].label, D.waves[s.waves].label, st.bodies, st.tiles, st.verts, st.ms, W.Splash.Count(),
				st.renderError ~= "" and (" Renderer: " .. st.renderError) or ""))
		end
	end
	refresh()
	timer.Create("VWater_MenuStatus", 1, 0, function()
		if not IsValid(status) then timer.Remove("VWater_MenuStatus") return end
		refresh()
	end)

	panel:CheckBox("Show where the water's time goes (on the screen)", "vwater_show_stats")
	panel:Button("Reset settings", "vwater_reset")
	panel:Button("Rebuild water for this map", "vwater_reload")
end

hook.Add("PopulateToolMenu", "VWater_Menu", function()
	spawnmenu.AddToolMenuOption("Utilities", "Vanilla Water", "VWater", "Vanilla Water", "", "", build)
end)
