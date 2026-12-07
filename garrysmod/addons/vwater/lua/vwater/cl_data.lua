-- Water types and wave patterns.
--   color     what survives `clarity` units of water (r, g, b)
--   deep      the water's own colour, seen where little of what lies below gets through
--   depth     how deep the water is taken to be where its depth is not known, units
--   match     the map $fogcolor that "auto" takes for this type
VWater_Data = {
	types = {
		pool = {
			label = "Swimming pool",
			match = { 0.25, 0.55, 0.6 },
			color = { 0.62, 0.89, 0.97 }, clarity = 150, ior = 1.333,
			deep = { 0.03, 0.16, 0.2 }, depth = 48,
		},
		clear = {
			label = "Clear spring",
			match = { 0.55, 0.65, 0.7 },
			color = { 0.9, 0.96, 0.97 }, clarity = 500, ior = 1.333,
			deep = { 0.02, 0.1, 0.13 }, depth = 48,
		},
		lake = {
			label = "Lake",
			match = { 0.18, 0.32, 0.28 },
			color = { 0.52, 0.8, 0.72 }, clarity = 100, ior = 1.333,
			deep = { 0.025, 0.09, 0.075 }, depth = 64,
		},
		ocean = {
			label = "Ocean",
			match = { 0.08, 0.22, 0.38 },
			color = { 0.25, 0.58, 0.82 }, clarity = 140, ior = 1.333,
			deep = { 0.01, 0.06, 0.11 }, depth = 96,
		},
		murky = {
			label = "Murky pond",
			match = { 0.2, 0.24, 0.14 },
			color = { 0.6, 0.68, 0.45 }, clarity = 45, ior = 1.333,
			deep = { 0.1, 0.12, 0.06 }, depth = 72,
		},
		muddy = {
			label = "Muddy / sewer",
			match = { 0.26, 0.2, 0.12 },
			color = { 0.62, 0.5, 0.33 }, clarity = 28, ior = 1.333,
			deep = { 0.13, 0.095, 0.05 }, depth = 80,
		},
	},
	-- detail: strength of the small waves; repeatUnits: size of their pattern; motion: the two
	-- layers' travel, in repeats a second
	waves = {
		calm = { label = "Calm (mirror flat)", detail = 0, repeatUnits = 256, motion = { { 0, 0 }, { 0, 0 } } },
		ripple = { label = "Ripples", detail = 0.6, repeatUnits = 160, motion = { { 0.05, 0.035 }, { -0.03, -0.055 } } },
		swell = { label = "Waves", detail = 0.9, repeatUnits = 480, motion = { { 0.018, 0.012 }, { -0.011, -0.02 } } },
	},
	-- Quality presets: what each sets of the options that cost frame or processor time (the
	-- water's look is left as it is). Medium is the defaults.
	presets = {
		minimal = { label = "Minimal", values = {
			vwater_interaction = 0, vwater_interaction_quality = 1, vwater_interaction_rate = 30, vwater_interaction_reach = 0.6,
			vwater_splashes = 0, vwater_splash_drops = 0, vwater_foam = 0, vwater_foam_amount = 0.6,
			vwater_reflections = 0, vwater_reflection_scale = 0.25, vwater_reflection_cheap = 1, vwater_reflection_skip = 1,
			vwater_underwater_wobble = 0, vwater_underwater_rays = 0, } },
		low = { label = "Low", values = {
			vwater_interaction = 1, vwater_interaction_quality = 1, vwater_interaction_rate = 20, vwater_interaction_reach = 0.6,
			vwater_splashes = 1, vwater_splash_drops = 80, vwater_foam = 1, vwater_foam_amount = 0.6,
			vwater_reflections = 0, vwater_reflection_scale = 0.25, vwater_reflection_cheap = 1, vwater_reflection_skip = 1,
			vwater_underwater_wobble = 1, vwater_underwater_rays = 0, } },
		medium = { label = "Medium", values = {
			vwater_interaction = 1, vwater_interaction_quality = 2, vwater_interaction_rate = 30, vwater_interaction_reach = 1,
			vwater_splashes = 1, vwater_splash_drops = 200, vwater_foam = 1, vwater_foam_amount = 1,
			vwater_reflections = 1, vwater_reflection_scale = 0.5, vwater_reflection_cheap = 0, vwater_reflection_skip = 1,
			vwater_underwater_wobble = 1, vwater_underwater_rays = 1, } },
		high = { label = "High", values = {
			vwater_interaction = 1, vwater_interaction_quality = 3, vwater_interaction_rate = 60, vwater_interaction_reach = 1,
			vwater_splashes = 1, vwater_splash_drops = 350, vwater_foam = 1, vwater_foam_amount = 1,
			vwater_reflections = 1, vwater_reflection_scale = 0.75, vwater_reflection_cheap = 0, vwater_reflection_skip = 1,
			vwater_underwater_wobble = 1, vwater_underwater_rays = 1, } },
		ultra = { label = "Ultra", values = {
			vwater_interaction = 1, vwater_interaction_quality = 3, vwater_interaction_rate = 0, vwater_interaction_reach = 1.5,
			vwater_splashes = 1, vwater_splash_drops = 600, vwater_foam = 1, vwater_foam_amount = 1,
			vwater_reflections = 1, vwater_reflection_scale = 1, vwater_reflection_cheap = 0, vwater_reflection_skip = 1,
			vwater_underwater_wobble = 1, vwater_underwater_rays = 1, } },
	},
	order = {
		types = { "pool", "clear", "lake", "ocean", "murky", "muddy" },
		waves = { "calm", "ripple", "swell" },
		presets = { "minimal", "low", "medium", "high", "ultra" },
	},
}
