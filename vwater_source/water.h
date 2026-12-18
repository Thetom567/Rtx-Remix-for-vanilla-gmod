// Vanilla Water: water layout, wave updates and CPU meshes. GPL-2.0 (see LICENSE).
// Derived from SheepyLord / Xenthio RTX Water's rtxwater.cpp, with the RTX Remix backend
// replaced by CPU mesh snapshots that render.cpp draws.
#pragma once

#include "wavesim.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace water {

using Poly = std::vector<float>;  // x1, y1, x2, y2, ... counter-clockwise seen from above

// Depth is known on 8 x 8 cells of every 64-unit tile.
constexpr int kDepthCells = 8;
constexpr float kShoreFar = 64.0f;  // distances to land are not told apart beyond this

struct TileRef {
	int plane, gx, gy;
};

struct Vertex {
	float x, y, z, nx, ny, nz;
	float foam;   // 0 to 1
	float depth;  // of the water below, units; -1: not known
	float shore;  // distance to land, units, up to kShoreFar
};

struct Mesh {
	std::vector<Vertex> v;
	std::vector<uint32_t> idx;
	// the box around the vertices, for leaving out what is not in view (hi < lo: not worked out)
	float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
	// a number no other mesh has (0: none), for a mesh that stays as it is for a long time, so
	// that the renderer can keep its copy on the card for as long as it is drawn
	uint64_t id = 0;
	void keep() {
		static std::atomic<uint64_t> last { 0 };
		id = ++last;
	}
	void fit() {
		for (const Vertex& p : v) {
			lo[0] = p.x < lo[0] ? p.x : lo[0]; hi[0] = p.x > hi[0] ? p.x : hi[0];
			lo[1] = p.y < lo[1] ? p.y : lo[1]; hi[1] = p.y > hi[1] ? p.y : hi[1];
			lo[2] = p.z < lo[2] ? p.z : lo[2]; hi[2] = p.z > hi[2] ? p.z : hi[2];
		}
	}
};

// Everything to draw: the flat blocks and the rippling tiles, consistent with each other.
struct Frame {
	std::vector<std::shared_ptr<const Mesh>> meshes;
};

struct View {
	float ex, ey, ez, fx, fy, fz, cosView;
	int n, budget;
	float nearD, farD;  // full detail within nearD, half beyond; flat beyond farD (0: no limit)
};

struct Stats {
	int verts = 0, tiles = 0, simTiles = 0, simSteps = 0, bodies = 0, staticMeshes = 0, tilesTotal = 0;
	int threads = 1;  // that the last update's work was shared by
	double ms = 0, simMs = 0;
	int simSleeping = 0;                        // of simTiles: at rest under a body that holds still
	double bodyMs = 0, waveMs = 0, foamMs = 0;  // simMs, of it: bodies pushing, the waves, the foam
};

// Optional simulation settings: NaN leaves a value as it is.
struct WaveSettings {
	double damping, strength, headMax, tau, maxTiles, foam, foamLife;
	// threads an update's work is shared by, up to 8 (0: by the processor's cores)
	double threads;
	// the widest body that pushes the water, units (0: no limit, up to 8192)
	double maxBody;
};

void startWorker();
void stopWorker();

int setSurface(const std::vector<float>& planeZ, const std::vector<std::vector<Poly>>& planePolys);
// The tiles of the surface, to be told their depth.
std::vector<TileRef> tiles();
// The depth under the centre of each of a tile's cells, row by row from the tile's low x and
// y corner (0: land). False if the surface has no such tile.
bool setDepth(int plane, int gx, int gy, const float (&depth)[kDepthCells * kDepthCells]);
// Rebuilds what the depths given since the last call changed.
void applyDepth();
void setShape(int key, const std::vector<std::vector<float>>& parts);
void queueBodies(double time, std::vector<wave::BodyInput> bodies);
// carries: its waves push floating things (see pushes).
void queueImpulse(int plane, float x, float y, float depth, float radius, bool carries = true);
void queueFoam(int plane, float x, float y, float radius, float amount);
void setWaves(const WaveSettings& w);
void requestUpdate(double now, const View& view);  // handled by the worker
void updateNow(double now, const View& view);      // handled here (tests)
void clearRipples();
void destroyAll();

// A floating thing: where it is on a plane, and half its size.
struct Floater {
	int plane;
	float x, y, rx, ry;
};
// What the waves around it do to it, as accelerations (units/s^2): across the water, and up
// at its sides towards +x, -x, +y and -y.
struct Push {
	float ax = 0, ay = 0, lift[4] = {};
};
// Floating things are pushed by other things' waves only: those of the impulses that carry
// and of the bodies that move by themselves (wave::BodyInput::moves). Fed their own waves
// back, they would drive themselves about. These are simulated apart, from the first call
// until a while after the last. False while the waves are being updated: ask again.
bool pushes(const std::vector<Floater>& in, std::vector<Push>& out);

// A view: where it looks from, its axes, and half its width and height at distance 1.
struct Frustum {
	float eye[3], fwd[3], right[3], up[3], tanH, tanV;
};
// False only if none of the water can be in the view (it is not asked what hides it).
bool visible(const Frustum& view);

std::shared_ptr<const Frame> frame();
Stats stats();

}  // namespace water
