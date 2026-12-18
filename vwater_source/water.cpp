// Vanilla Water: water layout, wave updates and CPU meshes. GPL-2.0 (see LICENSE).
// Derived from SheepyLord / Xenthio RTX Water's rtxwater.cpp (see water.h).
#include "water.h"
#include "pool.h"

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <tuple>
#include <map>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>

namespace water {
namespace {

constexpr float kTile = 64.0f;       // must match cl_surface.lua and wavesim.h
constexpr int kBlock = 16;           // tiles per block side
constexpr float kAmpMin = 0.02f;     // wave height below which a simulated tile is drawn flat...
constexpr float kFoamShown = 0.04f;  // ...unless its foam is at least this thick
constexpr size_t kMaxImpulses = 256; // queued between two updates at most
constexpr float kDepthCell = kTile / kDepthCells;
constexpr float kLandDepth = 1.0f;   // water shallower than this counts as land
// A tile away from land is drawn finely only where its depth strays from what its corners
// give by more than this (or this share of the depth, which matters less the deeper it is).
constexpr float kDepthStray = 6.0f, kDepthStrayShare = 0.1f;
constexpr float kShoreNear = kShoreFar - 4;  // shore foam reaches no further
constexpr int kNodes = kDepthCells + 1;
constexpr int kBox = 4;              // tiles per side of the boxes visibility is judged by
constexpr float kBoxMargin = 64.0f;  // ...which reach this far over and under the water, for waves

// ---------------------------------------------------------------- polygons

float area(const Poly& p) {
	size_t n = p.size();
	float a = 0, px = p[n - 2], py = p[n - 1];
	for (size_t k = 0; k < n; k += 2) {
		a += px * p[k + 1] - p[k] * py;
		px = p[k];
		py = p[k + 1];
	}
	return a * 0.5f;
}

// Sutherland-Hodgman against a convex counter-clockwise polygon.
Poly clip(const Poly& subject, const Poly& poly) {
	Poly out = subject;
	size_t n = poly.size();
	for (size_t i = 0; i < n && !out.empty(); i += 2) {
		size_t j = (i + 2 >= n) ? 0 : i + 2;
		float ax = poly[i], ay = poly[i + 1];
		float ex = poly[j] - ax, ey = poly[j + 1] - ay;
		Poly in;
		in.swap(out);
		size_t m = in.size();
		float px = in[m - 2], py = in[m - 1];
		float dp = ex * (py - ay) - ey * (px - ax);
		for (size_t k = 0; k < m; k += 2) {
			float qx = in[k], qy = in[k + 1];
			float dq = ex * (qy - ay) - ey * (qx - ax);
			if ((dq >= -1e-6f) != (dp >= -1e-6f)) {
				float t = dp / (dp - dq);
				out.push_back(px + (qx - px) * t);
				out.push_back(py + (qy - py) * t);
			}
			if (dq >= -1e-6f) {
				out.push_back(qx);
				out.push_back(qy);
			}
			px = qx; py = qy; dp = dq;
		}
	}
	return out;
}

bool inside(const Poly& p, float x, float y) {
	size_t n = p.size();
	float px = p[n - 2], py = p[n - 1];
	for (size_t k = 0; k < n; k += 2) {
		float qx = p[k], qy = p[k + 1];
		if ((qx - px) * (y - py) - (qy - py) * (x - px) < -1e-6f) return false;
		px = qx; py = qy;
	}
	return true;
}

// ---------------------------------------------------------------- water layout

struct CellLayout {
	int n = 0;
	std::vector<uint8_t> full;         // n*n, 1 = cell wholly on the water
	int nfull = 0;
	struct Part { int i, j; std::vector<Poly> polys; };
	std::vector<Part> parts;           // cells on the water's edge
	int partVerts = 0, partTris = 0;
};

struct Tile {
	int gx = 0, gy = 0, plane = 0, block = 0;
	float x0 = 0, y0 = 0;
	std::vector<Poly> pieces;
	bool full = false;
	// drawn with waves
	bool active = false;
	int keep = 0, n = 0;
	float dist = 0, score = 0;
	std::unique_ptr<CellLayout> cells[6];  // by log2(n)
	// depth and shore: which cells are on the water, what was measured under them, and what
	// is drawn at the nodes between them
	uint64_t cover = 0;
	std::unique_ptr<std::array<float, kDepthCells * kDepthCells>> measured;
	struct Nodes { float depth[kNodes * kNodes], shore[kNodes * kNodes]; };
	std::unique_ptr<Nodes> nodes;        // only where the tile needs drawing finely...
	float corner[4] = { -1, -1, -1, -1 };  // ...elsewhere the depth at the corners will do
	bool stale = false;                  // waiting in g_stale
};

struct Block {
	int plane = 0;
	float z = 0;
	std::vector<int> tiles;
	std::shared_ptr<const Mesh> full, part, shown;
	int active = 0;
	bool dirty = false;
};

struct Plane {
	float z = 0;
	std::unordered_map<int64_t, int> tileAt;
};

// The water: owned by the worker while it updates, by the main thread (Lua) while it
// reshapes things; g_state guards it all.
std::mutex g_state;
std::vector<Plane> g_planes;
std::vector<Tile> g_tiles;
std::vector<Block> g_blocks;
std::vector<int> g_active;           // tiles drawn with waves
std::vector<int> g_stale;            // tiles whose depth or shore is out of date
wave::Sim g_sim;
// The waves that push floating things, simulated while somebody asks about them.
wave::Sim g_carry;
constexpr double kCarryFor = 10;  // s after the last question
bool g_asked = false, g_carrying = false;
double g_askedAt = 0;
std::shared_ptr<const Mesh> g_rippleMesh;
// What the ripple mesh was made of: (tile, cells a side), by tile. It is made again only
// when the waves have moved on, these have changed or the depths have.
std::vector<std::pair<int, int>> g_built;
bool g_remesh = false;               // the depths have

Stats g_stats;  // under g_state
std::mutex g_pubMutex;
Stats g_published;                      // copies for other threads, under g_pubMutex
std::shared_ptr<const Frame> g_frame;
struct Box {
	float x0, y0, x1, y1, z;
};
std::vector<Box> g_boxes;               // around all the water, under g_pubMutex

// Called with g_state held.
void publish() {
	auto f = std::make_shared<Frame>();
	for (const Block& b : g_blocks)
		if (b.shown) f->meshes.push_back(b.shown);
	if (g_rippleMesh) f->meshes.push_back(g_rippleMesh);
	std::lock_guard lock(g_pubMutex);
	g_frame = std::move(f);
	g_published = g_stats;
}

int64_t key(int gx, int gy) { return (static_cast<int64_t>(gx) << 32) ^ static_cast<uint32_t>(gy); }

int log2i(int n) { int k = 0; while ((1 << k) < n && k < 5) ++k; return k; }

const CellLayout& layout(Tile& t, int n) {
	auto& slot = t.cells[log2i(n)];
	if (slot && slot->n == n) return *slot;
	slot = std::make_unique<CellLayout>();
	CellLayout& c = *slot;
	c.n = n;
	c.full.assign(static_cast<size_t>(n) * n, 0);
	float cs = kTile / n;
	for (int j = 0; j < n; ++j) {
		for (int i = 0; i < n; ++i) {
			float x0 = t.x0 + i * cs, y0 = t.y0 + j * cs;
			bool whole = t.full;
			if (!whole) {
				for (const Poly& p : t.pieces) {
					if (inside(p, x0, y0) && inside(p, x0 + cs, y0) && inside(p, x0 + cs, y0 + cs) && inside(p, x0, y0 + cs)) {
						whole = true;
						break;
					}
				}
			}
			if (whole) {
				c.full[static_cast<size_t>(j) * n + i] = 1;
				++c.nfull;
				continue;
			}
			Poly sq { x0, y0, x0 + cs, y0, x0 + cs, y0 + cs, x0, y0 + cs };
			CellLayout::Part part { i, j, {} };
			for (const Poly& p : t.pieces) {
				Poly q = clip(sq, p);
				if (q.size() >= 6 && area(q) > 0.01f) {
					c.partVerts += static_cast<int>(q.size() / 2);
					c.partTris += static_cast<int>(q.size() / 2 - 2);
					part.polys.push_back(std::move(q));
				}
			}
			if (!part.polys.empty()) c.parts.push_back(std::move(part));
		}
	}
	return c;
}

// ---------------------------------------------------------------- depth and shore

// The depth at a tile's nodes and their distance to land, from the cells of the tile and of
// those around it. Land is where there is no water surface, or next to no water under it.
void computeTile(Tile& t) {
	constexpr int C = kDepthCells, M = 3 * C;
	const Plane& plane = g_planes[t.plane];
	const Tile* around[9];
	for (int dy = -1; dy <= 1; ++dy)
		for (int dx = -1; dx <= 1; ++dx) {
			auto it = plane.tileAt.find(key(t.gx + dx, t.gy + dy));
			around[(dy + 1) * 3 + dx + 1] = it == plane.tileAt.end() ? nullptr : &g_tiles[it->second];
		}
	// cell (x, y) of the 3 x 3 tiles: its depth (-1: unknown), whether it is on the water
	float depth[M * M];
	bool covered[M * M];
	int land[M * M], nland = 0;
	for (int y = 0; y < M; ++y)
		for (int x = 0; x < M; ++x) {
			const Tile* o = around[(y / C) * 3 + x / C];
			int k = (y % C) * C + x % C, q = y * M + x;
			covered[q] = o && ((o->cover >> k) & 1);
			depth[q] = covered[q] && o->measured ? (*o->measured)[k] : -1.0f;
			if (!covered[q] || (depth[q] >= 0 && depth[q] <= kLandDepth)) land[nland++] = q;
		}
	Tile::Nodes n;
	float lo = 1e30f, hi = -1e30f, nearest = kShoreFar;
	for (int j = 0; j < kNodes; ++j)
		for (int i = 0; i < kNodes; ++i) {
			const int k = j * kNodes + i;
			// the node's own position, in cells of the neighbourhood
			const int px = C + i, py = C + j;
			float sum = 0;
			int count = 0;
			for (int y = py - 1; y <= py; ++y)
				for (int x = px - 1; x <= px; ++x)
					if (depth[y * M + x] >= 0) {
						sum += depth[y * M + x];
						++count;
					}
			n.depth[k] = count ? sum / count : -1.0f;
			float best = kShoreFar * kShoreFar / (kDepthCell * kDepthCell);
			for (int l = 0; l < nland; ++l) {
				const int x = land[l] % M, y = land[l] / M;
				// to the nearest point of the land cell
				const float dx = static_cast<float>(std::max({ x - px, 0, px - (x + 1) }));
				const float dy = static_cast<float>(std::max({ y - py, 0, py - (y + 1) }));
				best = std::min(best, dx * dx + dy * dy);
			}
			n.shore[k] = std::min(std::sqrt(best) * kDepthCell, kShoreFar);
			lo = std::min(lo, n.depth[k]);
			hi = std::max(hi, n.depth[k]);
			nearest = std::min(nearest, n.shore[k]);
		}
	const int corners[4] = { 0, kNodes - 1, kNodes * (kNodes - 1), kNodes * kNodes - 1 };
	float stray = 0;
	for (int j = 0; j < kNodes; ++j)
		for (int i = 0; i < kNodes; ++i) {
			const float u = static_cast<float>(i) / kDepthCells, w = static_cast<float>(j) / kDepthCells;
			const float flat = (n.depth[corners[0]] * (1 - u) + n.depth[corners[1]] * u) * (1 - w)
			                   + (n.depth[corners[2]] * (1 - u) + n.depth[corners[3]] * u) * w;
			stray = std::max(stray, std::fabs(n.depth[j * kNodes + i] - flat));
		}
	const bool partlyKnown = lo < 0 && hi >= 0;
	if (nearest < kShoreNear || partlyKnown || stray > std::max(kDepthStray, lo * kDepthStrayShare)) {
		if (!t.nodes) t.nodes = std::make_unique<Tile::Nodes>();
		*t.nodes = n;
	} else {
		t.nodes.reset();
	}
	for (int c = 0; c < 4; ++c) t.corner[c] = n.depth[corners[c]];
}

// A tile's depth and shore distance at (u, v), 0 to 1 across it.
void valueAt(const Tile& t, float u, float v, float& depth, float& shore) {
	u = std::clamp(u, 0.0f, 1.0f);
	v = std::clamp(v, 0.0f, 1.0f);
	if (!t.nodes) {
		depth = (t.corner[0] * (1 - u) + t.corner[1] * u) * (1 - v) + (t.corner[2] * (1 - u) + t.corner[3] * u) * v;
		shore = kShoreFar;
		return;
	}
	const float x = u * kDepthCells, y = v * kDepthCells;
	const int i = std::min(static_cast<int>(x), kDepthCells - 1), j = std::min(static_cast<int>(y), kDepthCells - 1);
	const float fx = x - i, fy = y - j;
	const int a = j * kNodes + i, b = a + 1, c = a + kNodes, d = c + 1;
	auto mix = [&](const float* f) { return (f[a] * (1 - fx) + f[b] * fx) * (1 - fy) + (f[c] * (1 - fx) + f[d] * fx) * fy; };
	depth = mix(t.nodes->depth);
	shore = mix(t.nodes->shore);
}

// ---------------------------------------------------------------- meshes

Vertex vert(float x, float y, float z, float nx, float ny, float nz, const Tile& t, float foam = 0) {
	Vertex v { x, y, z, nx, ny, nz, foam, -1, kShoreFar };
	valueAt(t, (x - t.x0) / kTile, (y - t.y0) / kTile, v.depth, v.shore);
	return v;
}

// A tile as n x n cells from its (n + 1)^2 node vertices: whole cells, and on the water's
// edge clipped polygons with everything interpolated from the cell's nodes.
void emitTile(Mesh& m, Tile& t, int n, const std::vector<Vertex>& nodes) {
	const CellLayout& c = layout(t, n);
	const float cs = kTile / n;
	const int row = n + 1;
	const uint32_t base = static_cast<uint32_t>(m.v.size());
	m.v.insert(m.v.end(), nodes.begin(), nodes.begin() + row * row);
	for (int j = 0; j < n; ++j)
		for (int i = 0; i < n; ++i) {
			if (!c.full[static_cast<size_t>(j) * n + i]) continue;
			uint32_t a = base + j * row + i, b = a + 1, cc = a + row, d = cc + 1;
			// clockwise from above: (a, c, d) and (a, d, b)
			m.idx.push_back(a); m.idx.push_back(cc); m.idx.push_back(d);
			m.idx.push_back(a); m.idx.push_back(d); m.idx.push_back(b);
		}
	for (const auto& part : c.parts) {
		for (const Poly& p : part.polys) {
			uint32_t pb = static_cast<uint32_t>(m.v.size());
			uint32_t count = static_cast<uint32_t>(p.size() / 2);
			for (uint32_t q = 0; q < count; ++q) {
				float x = p[2 * q], y = p[2 * q + 1];
				float fx = std::clamp((x - t.x0) / cs - part.i, 0.0f, 1.0f);
				float fy = std::clamp((y - t.y0) / cs - part.j, 0.0f, 1.0f);
				size_t a = static_cast<size_t>(part.j) * row + part.i, b = a + 1, cc = a + row, d = cc + 1;
				float w00 = (1 - fx) * (1 - fy), w10 = fx * (1 - fy), w01 = (1 - fx) * fy, w11 = fx * fy;
				auto mix = [&](float Vertex::*f) {
					return nodes[a].*f * w00 + nodes[b].*f * w10 + nodes[cc].*f * w01 + nodes[d].*f * w11;
				};
				Vertex out { x, y, mix(&Vertex::z), mix(&Vertex::nx), mix(&Vertex::ny), mix(&Vertex::nz),
				             mix(&Vertex::foam), mix(&Vertex::depth), mix(&Vertex::shore) };
				float l = 1.0f / std::sqrt(out.nx * out.nx + out.ny * out.ny + out.nz * out.nz);
				out.nx *= l; out.ny *= l; out.nz *= l;
				m.v.push_back(out);
			}
			for (uint32_t q = 1; q + 1 < count; ++q) {
				m.idx.push_back(pb);
				m.idx.push_back(pb + q + 1);
				m.idx.push_back(pb + q);
			}
		}
	}
}

std::vector<Vertex> g_nodes;  // scratch for emitTile

std::shared_ptr<const Mesh> flatBlockMesh(const Block& b, bool skipActive) {
	auto m = std::make_shared<Mesh>();
	for (int ti : b.tiles) {
		Tile& t = g_tiles[ti];
		if (skipActive && t.active) continue;
		if (t.nodes) {
			g_nodes.clear();
			for (int j = 0; j < kNodes; ++j)
				for (int i = 0; i < kNodes; ++i)
					g_nodes.push_back(vert(t.x0 + i * kDepthCell, t.y0 + j * kDepthCell, b.z, 0, 0, 1, t));
			emitTile(*m, t, kDepthCells, g_nodes);
			continue;
		}
		for (const Poly& p : t.pieces) {
			uint32_t base = static_cast<uint32_t>(m->v.size());
			uint32_t n = static_cast<uint32_t>(p.size() / 2);
			for (uint32_t k = 0; k < n; ++k) m->v.push_back(vert(p[2 * k], p[2 * k + 1], b.z, 0, 0, 1, t));
			for (uint32_t k = 1; k + 1 < n; ++k) {  // fan, reversed: clockwise from above
				m->idx.push_back(base);
				m->idx.push_back(base + k + 1);
				m->idx.push_back(base + k);
			}
		}
	}
	if (m->idx.empty()) return nullptr;
	m->fit();
	if (!skipActive) m->keep();  // (the whole block: it changes only when the surface does)
	return m;
}

void buildStatic() {
	int n = 0;
	for (Block& b : g_blocks) {
		b.full = flatBlockMesh(b, false);
		b.part = nullptr;
		b.dirty = b.active > 0;
		b.shown = b.active > 0 ? nullptr : b.full;
		if (b.full) ++n;
	}
	g_stats.staticMeshes = n;
}

// Boxes around the water, a few tiles a side, to tell whether any of it is in view.
void buildBoxes() {
	std::vector<Box> boxes;
	std::map<std::tuple<int, int, int>, size_t> at;  // (plane, x, y) of a box
	for (const Tile& t : g_tiles) {
		auto k = std::make_tuple(t.plane, static_cast<int>(std::floor(t.gx / float(kBox))),
		                         static_cast<int>(std::floor(t.gy / float(kBox))));
		auto it = at.find(k);
		if (it == at.end()) {
			it = at.emplace(k, boxes.size()).first;
			boxes.push_back({ t.x0, t.y0, t.x0 + kTile, t.y0 + kTile, g_planes[t.plane].z });
			continue;
		}
		Box& b = boxes[it->second];
		b.x0 = std::min(b.x0, t.x0);
		b.y0 = std::min(b.y0, t.y0);
		b.x1 = std::max(b.x1, t.x0 + kTile);
		b.y1 = std::max(b.y1, t.y0 + kTile);
	}
	std::lock_guard lock(g_pubMutex);
	g_boxes = std::move(boxes);
}

// ---------------------------------------------------------------- threads

// How many cores the processor has (not counting a core's second thread).
int physicalCores() {
	DWORD bytes = 0;
	GetLogicalProcessorInformation(nullptr, &bytes);
	std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> info(bytes / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION));
	int cores = 0;
	if (!info.empty() && GetLogicalProcessorInformation(info.data(), &bytes))
		for (const auto& i : info) cores += i.Relationship == RelationProcessorCore;
	return cores > 0 ? cores : std::max(1, static_cast<int>(std::thread::hardware_concurrency() / 2));
}

// The threads sharing the work of an update with the worker, used under g_state. Never
// destroyed (see g_worker): stopWorker ends its threads.
workpool::Pool& helpers() {
	static workpool::Pool* p = new workpool::Pool;
	return *p;
}

int g_threads = 0;  // asked for; 0: by the processor, which leaves two cores to the game

void applyThreads() {
	helpers().resize(g_threads > 0 ? g_threads : std::clamp(physicalCores() - 2, 1, 6));
	g_sim.settings.pool = g_carry.settings.pool = &helpers();
}

// ---------------------------------------------------------------- waves

int g_stamp = 0;

// Simulated tiles with visible waves or foam, near the camera and roughly in view, most important
// first within the vertex budget; the rest stay in the flat block meshes.
void selectTiles(const View& v, std::vector<int>& out) {
	std::vector<int> sim, keep;
	g_sim.simulatedTiles(sim);
	for (int ti : sim) {
		Tile& t = g_tiles[ti];
		float amp = g_sim.amplitude(ti), foam = g_sim.foam(ti);
		const float keepAt = t.active ? 0.5f : 1.0f;  // hysteresis
		if (amp < kAmpMin * keepAt && foam < kFoamShown * keepAt) continue;
		float dx = t.x0 + kTile * 0.5f - v.ex, dy = t.y0 + kTile * 0.5f - v.ey, dz = g_planes[t.plane].z - v.ez;
		float d = std::sqrt(dx * dx + dy * dy + dz * dz);
		if (v.farD > 0 && d >= v.farD) continue;  // (no distance asked for: what is in view is drawn)
		// not in view: the tile is clear of the view cone by more than its own size
		if (d > kTile * 2 && dx * v.fx + dy * v.fy + dz * v.fz + kTile * 0.75f <= v.cosView * d) continue;
		t.dist = d;
		t.score = std::max(amp, foam * 0.5f) / (d + 150);
		keep.push_back(ti);
	}
	std::sort(keep.begin(), keep.end(), [](int a, int b) { return g_tiles[a].score > g_tiles[b].score; });
	int used = 0;
	out.clear();
	for (int ti : keep) {
		Tile& t = g_tiles[ti];
		int n = t.dist < v.nearD ? v.n : std::max(2, v.n / 2);
		const CellLayout& c = layout(t, n);
		int cost = (n + 1) * (n + 1) + c.partVerts;
		if (used + cost > v.budget) continue;
		t.n = n;
		used += cost;
		out.push_back(ti);
	}
}

void setActive(const std::vector<int>& list) {
	++g_stamp;
	for (int ti : list) g_tiles[ti].keep = g_stamp;
	for (int ti : g_active) {
		Tile& t = g_tiles[ti];
		if (t.keep != g_stamp) {
			t.active = false;
			Block& b = g_blocks[t.block];
			--b.active;
			b.dirty = true;
		}
	}
	for (int ti : list) {
		Tile& t = g_tiles[ti];
		if (!t.active) {
			t.active = true;
			Block& b = g_blocks[t.block];
			++b.active;
			b.dirty = true;
		}
	}
	g_active = list;
}

// Static blocks whose set of rippling tiles changed get a mesh without those tiles.
void refreshBlocks() {
	for (Block& b : g_blocks) {
		if (!b.dirty) continue;
		b.dirty = false;
		b.part = nullptr;
		if (b.active > 0) b.part = flatBlockMesh(b, true);
		b.shown = b.active > 0 ? b.part : b.full;
	}
}

std::vector<float> g_h, g_nx, g_ny, g_nz, g_f;  // the rippling tiles' nodes, tile after tile
std::vector<size_t> g_at;                         // where each of those starts

// Heights, normals and foam of a tile's (n + 1)^2 nodes, from the simulation, put at `at`.
void sampleTile(int ti, int n, size_t at) {
	size_t cnt = static_cast<size_t>(n + 1) * (n + 1);
	g_sim.sampleNodes(ti, n, &g_h[at], &g_nx[at], &g_ny[at], &g_f[at]);
	for (size_t k = at; k < at + cnt; ++k) {
		float sx = g_nx[k], sy = g_ny[k];
		float inv = 1.0f / std::sqrt(sx * sx + sy * sy + 1);
		g_nx[k] = -sx * inv;
		g_ny[k] = -sy * inv;
		g_nz[k] = inv;
	}
}

void buildRipples() {
	auto mesh = std::make_shared<Mesh>();
	// the nodes are worked out on all the threads, the mesh put together from them on this one
	g_at.clear();
	size_t total = 0;
	for (int ti : g_active) {
		g_at.push_back(total);
		total += static_cast<size_t>(g_tiles[ti].n + 1) * (g_tiles[ti].n + 1);
	}
	if (g_h.size() < total) { g_h.resize(total); g_nx.resize(total); g_ny.resize(total); g_nz.resize(total); g_f.resize(total); }
	helpers().run(static_cast<int>(g_active.size()), 4, [](int first, int last, int) {
		for (int i = first; i < last; ++i) sampleTile(g_active[i], g_tiles[g_active[i]].n, g_at[i]);
	});
	for (size_t a = 0; a < g_active.size(); ++a) {
		const int ti = g_active[a];
		Tile& t = g_tiles[ti];
		int n = t.n;
		float cs = kTile / n;
		float z = g_planes[t.plane].z;
		int row = n + 1;
		g_nodes.clear();
		for (int j = 0; j <= n; ++j)
			for (int i = 0; i <= n; ++i) {
				size_t k = g_at[a] + static_cast<size_t>(j) * row + i;
				g_nodes.push_back(vert(t.x0 + i * cs, t.y0 + j * cs, z + g_h[k], g_nx[k], g_ny[k], g_nz[k], t, g_f[k]));
			}
		emitTile(*mesh, t, n, g_nodes);
	}
	g_stats.verts = static_cast<int>(mesh->v.size());
	if (mesh->idx.empty()) {
		g_rippleMesh = nullptr;
	} else {
		mesh->fit();
		g_rippleMesh = std::move(mesh);
	}
}

void clearRipplesLocked() {
	g_sim.clear();
	g_carry.clear();
	g_asked = g_carrying = false;
	setActive({});
	refreshBlocks();
	g_rippleMesh = nullptr;
	g_built.clear();
	g_remesh = false;
	g_stats.verts = g_stats.tiles = g_stats.simTiles = g_stats.bodies = 0;
}

// ---------------------------------------------------------------- worker

struct Request {
	double now;
	View view;
};

// What Lua sent since the last update: body samples (each a snapshot of all bodies),
// impulses and foam patches.
struct Input {
	std::vector<std::pair<double, std::vector<wave::BodyInput>>> bodies;
	struct Impulse { int plane; float x, y, depth, radius; bool carries; };
	std::vector<Impulse> impulses;
	struct Patch { int plane; float x, y, radius, amount; };
	std::vector<Patch> foam;
};

std::mutex g_requestMutex;  // the request and the input gathered since the last update
std::condition_variable g_requestCv;
std::optional<Request> g_request;  // the latest view: an update still running skips the ones in between
Input g_input;
bool g_quit = false;
// never destroyed: a joinable std::thread left at process exit would call std::terminate
std::thread* g_worker = nullptr;

void runUpdate(const Request& req, Input& in) {
	auto t0 = std::chrono::steady_clock::now();
	bool carry = g_carrying;
	if (g_asked) {
		g_asked = false;
		g_askedAt = req.now;
		carry = true;
	} else if (carry && std::fabs(req.now - g_askedAt) > kCarryFor) {
		carry = false;
		g_carry.clear();
	}
	g_carrying = carry;
	for (auto& b : in.bodies) {
		if (carry) {
			std::vector<wave::BodyInput> movers;
			for (const wave::BodyInput& body : b.second)
				if (body.moves) movers.push_back(body);
			g_carry.setBodies(b.first, std::move(movers));
		}
		g_sim.setBodies(b.first, std::move(b.second));
	}
	for (const Input::Impulse& im : in.impulses) {
		g_sim.addImpulse(im.plane, im.x, im.y, im.depth, im.radius);
		if (carry && im.carries) g_carry.addImpulse(im.plane, im.x, im.y, im.depth, im.radius);
	}
	for (const Input::Patch& f : in.foam) g_sim.addFoam(f.plane, f.x, f.y, f.radius, f.amount);
	g_sim.advance(req.now);
	if (carry) g_carry.advance(req.now);
	std::vector<int> list;
	selectTiles(req.view, list);
	setActive(list);
	refreshBlocks();
	const wave::Stats ss = g_sim.stats();
	// frames faster than the simulation's steps find nothing new to draw
	std::vector<std::pair<int, int>> drawn;
	drawn.reserve(g_active.size());
	for (int ti : g_active) drawn.emplace_back(ti, g_tiles[ti].n);
	std::sort(drawn.begin(), drawn.end());
	if (ss.steps > 0 || g_remesh || drawn != g_built) {
		if (!g_active.empty() || g_rippleMesh) buildRipples();
		g_built = std::move(drawn);
		g_remesh = false;
	}
	if (g_active.empty()) g_stats.verts = 0;
	g_stats.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	g_stats.simMs = ss.ms;
	g_stats.bodyMs = ss.bodyMs;
	g_stats.simSleeping = ss.sleeping;
	g_stats.waveMs = ss.waveMs;
	g_stats.foamMs = ss.foamMs;
	g_stats.simTiles = ss.tiles;
	g_stats.simSteps = ss.steps;
	g_stats.threads = helpers().size();
	g_stats.bodies = ss.bodies;
	g_stats.tiles = static_cast<int>(g_active.size());
	publish();
}

void workerMain() {
	for (;;) {
		Request req;
		Input in;
		{
			std::unique_lock lock(g_requestMutex);
			g_requestCv.wait(lock, [] { return g_quit || g_request.has_value(); });
			if (g_quit) return;
			req = *g_request;
			g_request.reset();
			std::swap(in, g_input);
		}
		std::lock_guard state(g_state);
		runUpdate(req, in);
	}
}

void startWorkerImpl() {
	if (g_worker) return;
	{
		std::lock_guard state(g_state);
		applyThreads();
	}
	{
		std::lock_guard lock(g_requestMutex);
		g_quit = false;
	}
	g_worker = new std::thread(workerMain);
}

void stopWorkerImpl() {
	if (g_worker) {
		{
			std::lock_guard lock(g_requestMutex);
			g_quit = true;
		}
		g_requestCv.notify_all();
		g_worker->join();
		delete g_worker;
		g_worker = nullptr;
	}
	// (no thread of the module's may be left running when it is unloaded)
	std::lock_guard state(g_state);
	helpers().resize(1);
}

// Forgets input not yet picked up by the worker.
void dropRequests() {
	std::lock_guard lock(g_requestMutex);
	g_request.reset();
	g_input = Input {};
}

}  // namespace

void startWorker() { startWorkerImpl(); }
void stopWorker() { stopWorkerImpl(); }

int setSurface(const std::vector<float>& planeZ, const std::vector<std::vector<Poly>>& planePolys) {
	dropRequests();
	std::lock_guard state(g_state);
	clearRipplesLocked();
	g_planes.clear();
	g_tiles.clear();
	g_blocks.clear();
	g_active.clear();
	g_stale.clear();
	std::unordered_map<int64_t, int> blockAt;
	for (size_t pi = 0; pi < planeZ.size() && pi < planePolys.size(); ++pi) {
		Plane plane;
		plane.z = planeZ[pi];
		int planeIndex = static_cast<int>(g_planes.size());
		g_planes.push_back(plane);
		blockAt.clear();
		for (const Poly& poly : planePolys[pi]) {
			float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
			for (size_t q = 0; q < poly.size(); q += 2) {
				x0 = std::min(x0, poly[q]); x1 = std::max(x1, poly[q]);
				y0 = std::min(y0, poly[q + 1]); y1 = std::max(y1, poly[q + 1]);
			}
			for (int gx = static_cast<int>(std::floor(x0 / kTile)); gx <= static_cast<int>(std::floor((x1 - 1e-4f) / kTile)); ++gx) {
				for (int gy = static_cast<int>(std::floor(y0 / kTile)); gy <= static_cast<int>(std::floor((y1 - 1e-4f) / kTile)); ++gy) {
					float tx = gx * kTile, ty = gy * kTile;
					Poly piece = clip(Poly { tx, ty, tx + kTile, ty, tx + kTile, ty + kTile, tx, ty + kTile }, poly);
					if (piece.size() < 6 || area(piece) <= 0.05f) continue;
					Plane& pl = g_planes[planeIndex];
					auto it = pl.tileAt.find(key(gx, gy));
					int ti;
					if (it == pl.tileAt.end()) {
						int64_t bk = key(static_cast<int>(std::floor(gx / static_cast<float>(kBlock))), static_cast<int>(std::floor(gy / static_cast<float>(kBlock))));
						auto bit = blockAt.find(bk);
						int bi;
						if (bit == blockAt.end()) {
							bi = static_cast<int>(g_blocks.size());
							Block b;
							b.plane = planeIndex;
							b.z = pl.z;
							g_blocks.push_back(std::move(b));
							blockAt[bk] = bi;
						} else {
							bi = bit->second;
						}
						ti = static_cast<int>(g_tiles.size());
						Tile t;
						t.gx = gx; t.gy = gy; t.x0 = tx; t.y0 = ty; t.plane = planeIndex; t.block = bi;
						g_tiles.push_back(std::move(t));
						pl.tileAt[key(gx, gy)] = ti;
						g_blocks[bi].tiles.push_back(ti);
					} else {
						ti = it->second;
					}
					g_tiles[ti].pieces.push_back(std::move(piece));
				}
			}
		}
	}
	for (Tile& t : g_tiles) t.full = t.pieces.size() == 1 && area(t.pieces[0]) >= kTile * kTile - 0.5f;
	// the simulation's nodes are on the water where any piece of their tile covers them
	std::vector<wave::TileDesc> descs(g_tiles.size());
	for (size_t i = 0; i < g_tiles.size(); ++i) {
		const Tile& t = g_tiles[i];
		wave::TileDesc& d = descs[i];
		d.plane = t.plane;
		d.gx = t.gx;
		d.gy = t.gy;
		d.water.assign(wave::kN * wave::kN, t.full ? 1 : 0);
		if (t.full) continue;
		for (int ly = 0; ly < wave::kN; ++ly)
			for (int lx = 0; lx < wave::kN; ++lx) {
				float x = t.x0 + lx * wave::kCell, y = t.y0 + ly * wave::kCell;
				for (const Poly& p : t.pieces)
					if (inside(p, x, y)) {
						d.water[ly * wave::kN + lx] = 1;
						break;
					}
			}
	}
	g_sim.setSurface(planeZ, descs);
	g_carry.setSurface(planeZ, descs);
	// until depths are given, land is only where the surface ends
	for (Tile& t : g_tiles) {
		t.cover = t.full ? ~0ull : 0ull;
		if (t.full) continue;
		for (int j = 0; j < kDepthCells; ++j)
			for (int i = 0; i < kDepthCells; ++i) {
				float x = t.x0 + (i + 0.5f) * kDepthCell, y = t.y0 + (j + 0.5f) * kDepthCell;
				for (const Poly& p : t.pieces)
					if (inside(p, x, y)) {
						t.cover |= 1ull << (j * kDepthCells + i);
						break;
					}
			}
	}
	for (Tile& t : g_tiles) computeTile(t);
	buildStatic();
	buildBoxes();
	g_stats.tilesTotal = static_cast<int>(g_tiles.size());
	publish();
	return static_cast<int>(g_tiles.size());
}

std::vector<TileRef> tiles() {
	std::lock_guard state(g_state);
	std::vector<TileRef> out;
	out.reserve(g_tiles.size());
	for (const Tile& t : g_tiles) out.push_back({ t.plane, t.gx, t.gy });
	return out;
}

bool setDepth(int plane, int gx, int gy, const float (&depth)[kDepthCells * kDepthCells]) {
	std::lock_guard state(g_state);
	if (plane < 0 || plane >= static_cast<int>(g_planes.size())) return false;
	const auto& tileAt = g_planes[plane].tileAt;
	auto it = tileAt.find(key(gx, gy));
	if (it == tileAt.end()) return false;
	Tile& t = g_tiles[it->second];
	if (!t.measured) t.measured = std::make_unique<std::array<float, kDepthCells * kDepthCells>>();
	for (int k = 0; k < kDepthCells * kDepthCells; ++k)
		(*t.measured)[k] = std::isfinite(depth[k]) ? std::clamp(depth[k], 0.0f, 4096.0f) : -1.0f;
	// the tiles around it look at its cells too
	for (int dy = -1; dy <= 1; ++dy)
		for (int dx = -1; dx <= 1; ++dx) {
			auto o = tileAt.find(key(gx + dx, gy + dy));
			if (o == tileAt.end() || g_tiles[o->second].stale) continue;
			g_tiles[o->second].stale = true;
			g_stale.push_back(o->second);
		}
	return true;
}

void applyDepth() {
	std::lock_guard state(g_state);
	if (g_stale.empty()) return;
	std::vector<uint8_t> changed(g_blocks.size(), 0);
	for (int ti : g_stale) {
		Tile& t = g_tiles[ti];
		t.stale = false;
		computeTile(t);
		changed[t.block] = 1;
	}
	g_stale.clear();
	g_remesh = true;  // the rippling tiles carry depths too
	for (size_t bi = 0; bi < g_blocks.size(); ++bi) {
		if (!changed[bi]) continue;
		Block& b = g_blocks[bi];
		b.full = flatBlockMesh(b, false);
		b.dirty = true;
		if (b.active == 0) b.part = nullptr;
	}
	refreshBlocks();
	publish();
}

void setShape(int key, const std::vector<std::vector<float>>& parts) {
	std::lock_guard state(g_state);
	g_sim.setShape(key, parts);
	g_carry.setShape(key, parts);
}

void queueBodies(double time, std::vector<wave::BodyInput> bodies) {
	std::lock_guard lock(g_requestMutex);
	auto& queue = g_input.bodies;
	if (queue.size() >= 16) queue.erase(queue.begin());  // the worker is behind: keep the latest
	queue.emplace_back(time, std::move(bodies));
}

void queueImpulse(int plane, float x, float y, float depth, float radius, bool carries) {
	std::lock_guard lock(g_requestMutex);
	if (g_input.impulses.size() < kMaxImpulses) g_input.impulses.push_back({ plane, x, y, depth, radius, carries });
}

void queueFoam(int plane, float x, float y, float radius, float amount) {
	std::lock_guard lock(g_requestMutex);
	if (g_input.foam.size() < kMaxImpulses) g_input.foam.push_back({ plane, x, y, radius, amount });
}

void setWaves(const WaveSettings& s) {
	std::lock_guard state(g_state);
	wave::Settings& w = g_sim.settings;
	if (std::isfinite(s.damping)) w.damping = static_cast<float>(s.damping);
	if (std::isfinite(s.strength)) w.strength = static_cast<float>(s.strength);
	if (std::isfinite(s.headMax)) w.headMax = static_cast<float>(s.headMax);
	if (std::isfinite(s.tau)) w.tau = static_cast<float>(s.tau);
	// (0: no limit)
	if (std::isfinite(s.maxTiles))
		w.maxTiles = s.maxTiles <= 0 ? 1 << 28 : static_cast<int>(std::clamp(s.maxTiles, 16.0, 1.0e6));
	if (std::isfinite(s.foam)) w.foam = static_cast<float>(std::clamp(s.foam, 0.0, 4.0));
	if (std::isfinite(s.foamLife)) w.foamLife = static_cast<float>(std::clamp(s.foamLife, 0.5, 60.0));
	if (std::isfinite(s.maxBody))
		w.maxBodyCells = s.maxBody <= 0 ? 0 : static_cast<int>(std::clamp(std::ceil(s.maxBody / wave::kCell), 8.0, 2048.0));
	if (std::isfinite(s.threads)) {
		g_threads = static_cast<int>(std::clamp(s.threads, 0.0, double(workpool::Pool::kMax)));
		applyThreads();
	}
	g_carry.settings = w;
	g_carry.settings.foam = 0;  // nobody sees them
}

void requestUpdate(double now, const View& view) {
	{
		std::lock_guard lock(g_requestMutex);
		g_request = Request { now, view };
	}
	g_requestCv.notify_one();
}

void updateNow(double now, const View& view) {
	Input in;
	{
		std::lock_guard lock(g_requestMutex);
		std::swap(in, g_input);
	}
	std::lock_guard state(g_state);
	runUpdate({ now, view }, in);
}

void clearRipples() {
	dropRequests();
	std::lock_guard state(g_state);
	clearRipplesLocked();
	publish();
}

void destroyAll() {
	dropRequests();
	std::lock_guard state(g_state);
	clearRipplesLocked();
	g_planes.clear();
	g_tiles.clear();
	g_blocks.clear();
	g_stale.clear();
	g_sim.setSurface({}, {});
	g_carry.setSurface({}, {});
	g_stats = Stats {};
	buildBoxes();
	publish();
}

bool pushes(const std::vector<Floater>& in, std::vector<Push>& out) {
	constexpr float kPad = 10;        // how far outside the thing the water is looked at
	constexpr float kLift = 60;       // up, per unit of height
	constexpr float kLiftMax = 300;
	constexpr float kCarry = 25;      // along with the waves: per unit of rise rate x slope
	constexpr float kSlide = 0.5f;    // down their slopes: share of gravity x slope
	constexpr float kAcrossMax = 150;
	std::unique_lock state(g_state, std::try_to_lock);
	if (!state) return false;
	g_asked = true;
	out.assign(in.size(), Push {});
	for (size_t i = 0; i < in.size(); ++i) {
		const Floater& f = in[i];
		if (f.plane < 0 || f.plane >= static_cast<int>(g_planes.size())) continue;
		const float at[4][2] = { { f.x + f.rx + kPad, f.y }, { f.x - f.rx - kPad, f.y },
		                         { f.x, f.y + f.ry + kPad }, { f.x, f.y - f.ry - kPad } };
		bool wet[4] = {};
		float carryX = 0, carryY = 0, slopeX = 0, slopeY = 0, mean = 0;
		int n = 0;
		for (int s = 0; s < 4; ++s) {
			const float x = at[s][0], y = at[s][1];
			const auto& tileAt = g_planes[f.plane].tileAt;
			auto it = tileAt.find(key(static_cast<int>(std::floor(x / kTile)), static_cast<int>(std::floor(y / kTile))));
			if (it == tileAt.end()) continue;
			const Tile& t = g_tiles[it->second];
			if (!t.full && std::none_of(t.pieces.begin(), t.pieces.end(), [&](const Poly& p) { return inside(p, x, y); }))
				continue;
			float h, rate, sx, sy;
			g_carry.probe(it->second, x - t.x0, y - t.y0, h, rate, sx, sy);
			wet[s] = true;
			++n;
			mean += h;
			out[i].lift[s] = std::clamp(h * kLift, -kLiftMax, kLiftMax);
			// a wave going by moves its way what it passes
			carryX -= rate * sx;
			carryY -= rate * sy;
			slopeX += sx;
			slopeY += sy;
		}
		if (n == 0) continue;
		// a side against land rises like the others, rather than tipping the thing
		for (int s = 0; s < 4; ++s)
			if (!wet[s]) out[i].lift[s] = std::clamp(mean / n * kLift, -kLiftMax, kLiftMax);
		float ax = (kCarry * carryX - kSlide * wave::kGravity * slopeX) / n;
		float ay = (kCarry * carryY - kSlide * wave::kGravity * slopeY) / n;
		const float a = std::sqrt(ax * ax + ay * ay);
		if (a > kAcrossMax) {
			ax *= kAcrossMax / a;
			ay *= kAcrossMax / a;
		}
		out[i].ax = ax;
		out[i].ay = ay;
	}
	return true;
}

bool visible(const Frustum& v) {
	std::lock_guard lock(g_pubMutex);
	for (const Box& b : g_boxes) {
		// out of view if all eight corners are beyond one and the same side of it
		unsigned beyond = 31;
		for (int k = 0; k < 8 && beyond; ++k) {
			const float d[3] = { ((k & 1) ? b.x1 : b.x0) - v.eye[0], ((k & 2) ? b.y1 : b.y0) - v.eye[1],
			                     b.z + ((k & 4) ? kBoxMargin : -kBoxMargin) - v.eye[2] };
			const float f = d[0] * v.fwd[0] + d[1] * v.fwd[1] + d[2] * v.fwd[2];
			const float r = d[0] * v.right[0] + d[1] * v.right[1] + d[2] * v.right[2];
			const float u = d[0] * v.up[0] + d[1] * v.up[1] + d[2] * v.up[2];
			beyond &= unsigned(f < 0) | unsigned(r > f * v.tanH) << 1 | unsigned(r < -f * v.tanH) << 2 |
			          unsigned(u > f * v.tanV) << 3 | unsigned(u < -f * v.tanV) << 4;
		}
		if (!beyond) return true;
	}
	return false;
}

std::shared_ptr<const Frame> frame() {
	std::lock_guard lock(g_pubMutex);
	return g_frame;
}

Stats stats() {
	std::lock_guard lock(g_pubMutex);
	return g_published;
}

}  // namespace water
