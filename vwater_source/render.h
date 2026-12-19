// Vanilla Water: the Direct3D 9 renderer. GPL-2.0 (see LICENSE).
// Every function that takes a device must run on the thread that drives it.
#pragma once

#include "water.h"

#include <d3d9.h>

#include <string>

namespace render {

struct DrawParams {
	float eye[3], fwd[3], right[3], up[3];
	float fov = 90, aspect = 16.0f / 9.0f, znear = 7, zfar = 28000;  // fov: horizontal, degrees
	float time = 0;
	float tint[3] = { 0.5f, 0.8f, 0.85f };  // what survives `clarity` units of water
	float clarity = 150, ior = 1.333f;
	float deep[3] = { 0.02f, 0.09f, 0.1f };
	float ambient = 1;
	float sunDir[3] = { 0.4f, 0.3f, 0.85f };
	float sun = 1;
	float fogColor[3] = { 0.7f, 0.75f, 0.8f };
	float fogDensity = 0, fogStart = 0, fogEnd = 1;
	float strength = 1;      // detail normal strength
	float repeat = 256;      // units per repeat of the detail normals
	float motion[4] = { 0.05f, 0.035f, -0.03f, -0.055f };  // repeats per second, two layers
	float reflectZ = 0;      // height of the plane the reflection capture belongs to
	float refraction = 1;    // distortion strength
	float depth = 48;        // water depth assumed where none is known, units
	bool useDepth = true;    // false: assume it everywhere
	float shoreFoam = 1;     // thickness of the foam along land (0: none)
	float shoreWidth = 24;   // how far from land it reaches, units
	// Gerstner waves, moved in the vertex shader: six groups of one number for each of four
	// waves: direction x, direction y, wave number, phase now, height, steepness (0 to 1).
	// All heights 0: none.
	float gerstner[24] = {};
	float gerstnerFade = 48;  // water shallower than this is calmed towards the land, units
	bool underwater = false;
	bool useReflection = true;  // false (another view): the reflection capture is kept for later
	// a number one higher each frame has the pixels this draw shows counted (0: not counted)
	uint32_t query = 0;
	float horizon[3] = { 0.62f, 0.72f, 0.82f };
	float zenith[3] = { 0.25f, 0.43f, 0.7f };
	// looking from under water (drawUnderwater)
	float surfaceZ = 0;      // height of the water over the eye
	float wobble = 1;        // how much the view wavers (0: not at all)
	float rays = 1;          // brightness of the sun's shafts (0: none)
};

enum Capture { kRefraction = 0, kReflection = 1, kScene = 2 };

// Remembers the texture behind the current render target 0 until the next draw.
void capture(IDirect3DDevice9* dev, Capture which);
// Draws the frame, then lets go of the captures it was allowed to use. All device state is
// put back.
void draw(IDirect3DDevice9* dev, const water::Frame& frame, const DrawParams& p);
void releaseCaptures();
// Fills what nothing was drawn on (the depth still 1) with the sky's colours, above the
// horizon: the engine draws no sky for an eye under water.
void drawSky(IDirect3DDevice9* dev, const DrawParams& p);
// Redraws the view captured as kScene into the current target, wavering and with the sun's
// shafts in it, then lets the capture go.
void drawUnderwater(IDirect3DDevice9* dev, const DrawParams& p);

// Since which numbered draw (query, above) none of them has shown a single pixel, the world
// hiding all the water; 0 if it has shown, or that is not known (yet). Any thread.
uint32_t hiddenSince();
// Drops the counts under way and what is known from the earlier ones.
void forgetSeen();

struct Info {
	int draws = 0;
	int buffers = 0;       // meshes kept on the card
	std::string bufferError;  // why they could not be
	bool refraction = false, reflection = false;  // used by the last draw
	std::string error;
};
Info info();

}  // namespace render
