// RTX Water wave simulation (see wavesim.h).

#include "wavesim.h"
#include "pool.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <immintrin.h>
#ifdef _MSC_VER
#include <intrin.h>
#define VW_AVX2
#else
#define VW_AVX2 __attribute__((target("avx2,fma")))
#endif

#include <algorithm>
#include <cstdint>
#include <cmath>
#include <cstring>
#include <deque>
#include <unordered_map>

namespace wave {
namespace {

// Radial taps of the vertical-derivative kernel, per unit, for kCell = 4, kR = 6 and
// kSpring = 10 (tools/fit_wave_kernel.py). Tap (a, b) applies to the offsets (+-a, +-b) and
// (+-b, +-a). As stepped, against deep water, phase speeds are within 1.2 % from 12 to 64
// units of wavelength and 4 % from 96 to 192 (13 % fast at 256); the shortest waves (two
// cells) are damped by the grid. g R + kSpring is never below 9 / s^2, so the steps are
// stable, and Kelvin wakes keep close to their 19.5 degrees.
struct KernelTap {
	int a, b;
	float w;
};
constexpr KernelTap kKernel[] = {
	{ 0, 0, +3.371498938e-01f },
	{ 1, 0, +2.463361640e-02f },
	{ 1, 1, -6.355932578e-02f },
	{ 2, 0, -4.459326454e-02f },
	{ 2, 1, -8.016419700e-03f },
	{ 2, 2, +1.840441140e-02f },
	{ 3, 0, +1.887157855e-02f },
	{ 3, 1, +1.007970414e-02f },
	{ 3, 2, -9.222485794e-03f },
	{ 3, 3, -3.565634468e-03f },
	{ 4, 0, -1.184604843e-02f },
	{ 4, 1, -8.543691906e-03f },
	{ 4, 2, +6.841157714e-04f },
	{ 4, 3, +3.398630006e-03f },
	{ 4, 4, -1.014706925e-03f },
	{ 5, 0, +5.429091629e-03f },
	{ 5, 1, +4.107296524e-03f },
	{ 5, 2, +6.387001358e-04f },
	{ 5, 3, -1.682754653e-03f },
	{ 5, 4, -7.988129631e-04f },
	{ 6, 0, -2.425486382e-03f },
	{ 6, 1, -1.902414310e-03f },
	{ 6, 2, -1.052706438e-03f },
};

struct Offset {
	int dx, dy;
	float w;
};

std::vector<Offset> expandKernel() {
	std::vector<Offset> out;
	for (const KernelTap& t : kKernel) {
		const int pts[8][2] = { { t.a, t.b }, { -t.a, t.b }, { t.a, -t.b }, { -t.a, -t.b },
		                        { t.b, t.a }, { -t.b, t.a }, { t.b, -t.a }, { -t.b, -t.a } };
		for (int i = 0; i < 8; ++i) {
			bool seen = false;
			for (int j = 0; j < i; ++j) seen |= pts[j][0] == pts[i][0] && pts[j][1] == pts[i][1];
			if (!seen) out.push_back({ pts[i][0], pts[i][1], t.w });
		}
	}
	return out;
}

constexpr int kPad = kN + 2 * kR;      // a tile and the margin its kernel reads
constexpr float kSpring = 10.0f;       // 1/s^2: pulls the free surface back to rest (see the step)
constexpr float kFadeTau = 0.3f;       // s: the push of a body that has gone (removed, out of reach) fades
constexpr float kQuietAmp = 0.01f;     // units: a tile lower than this (half the least drawn)...
constexpr float kQuietRate = 0.004f;   // ...changing less than this a step...
constexpr int kQuietSteps = 90;        // ...for this many steps stops being simulated
constexpr float kSpread = 0.008f;      // waves this high near a side wake the tile beyond it
constexpr float kSub = kCell * 0.5f;   // bodies are rasterised at 2 x 2 samples a cell
constexpr float kDeepFade = 16.0f;     // a part wholly under water pushes less: exp(-depth / this)
constexpr int kStampMinCells = 16384;  // footprints of at least this many cells keep their raster between steps
constexpr float kStampZ = 0.25f;       // units: a kept raster is used while the body's height stays this close
constexpr float kStampSlip = 0.4f;     // units: ...and its turning moves no point of it more than this
constexpr int kHardBodyCells = 2048;   // ...whatever the setting: a footprint this wide (8192 units) takes 270 MB to work on
constexpr int kHistory = 8;            // body samples kept for interpolation
constexpr int kMaxSteps = 6;           // steps an advance takes at most (keeps real time down to 10 fps)
constexpr float kBreakSlope = 0.45f;   // free-surface slope above which waves break
constexpr float kViscosity = 0.04f;    // damping of the surface velocity's curvature (short waves die first)
constexpr float kBreakRate = 0.5f;     // how much of the excess a step takes out
constexpr float kImpulseHead = 30.0f;  // head of an impulse for its one step, per unit of depth
constexpr float kFoamSpeed = 40.0f;    // units/s: bodies moving slower than this leave no foam...
constexpr float kFoamSpeedFull = 200.0f; // ...and this fast, as much as any
constexpr float kFoamBreakMin = 0.35f; // share of the full breaking rate below which no foam forms
constexpr float kFoamBreak = 5.0f;     // foam a second where waves break at the full rate
// Foam floats as flecks: shed at the waterline of moving bodies (and by splashes and
// breaking waves), carried on, slowed by the water, spread apart and each gone in its own time.
constexpr float kFoamShed = 5.5f;      // flecks a second from each cell of a fast body's waterline
constexpr float kFoamChurn = 6.0f;     // and extra ones from each cell of its stern
constexpr float kFoamOut = 0.22f;      // share of the body's speed that throws them aside
constexpr float kFoamTop = 400.0f;     // units/s: faster bodies throw no harder
constexpr float kFoamJump = 4000.0f;   // units/s: faster than this is a teleport
constexpr float kFoamDrag = 0.8f;      // s: how soon the water stops them
constexpr float kFoamDrift = 3.5f;     // units/s: the slow wandering that pulls patches apart
constexpr float kFoamGrow = 4.2f;      // units of radius gained in the first second
constexpr float kFoamEddy = 6.0f;      // units/s: small swirls that smear it into streaks...
constexpr float kFoamGather = 3.0f;    // ...and currents that herd it into clumps, leaving gaps
constexpr float kFoamShove = 220.0f;   // push away from hulls, per unit of head slope
constexpr float kFoamSlide = 70.0f;    // slide down waves, per unit of surface slope
// Bodies moving together this close make one wake: gaps of up to twice this many cells
// between them push the water, and part the foam, as if filled.
constexpr int kMergeCells = 2;
constexpr float kMergeSlow = 10.0f;    // units/s along the water: slower bodies are left apart...
constexpr float kMergeFull = 30.0f;    // ...and from this speed they are joined in full
constexpr float kMergeSeen = 120.0f;   // from this one a gap shows the water's dip under that push
constexpr int kMaxGroupCells = 200000; // a bigger cluster's grid than this: each on its own
constexpr float kFoamQuantum = 0.3f;   // foam of a breaking cell that makes one fleck
constexpr int kFoamEvery = 2;          // steps between moving the flecks and drawing them anew
constexpr size_t kMaxFlecks = 6000;
constexpr float kFoamWidest = 14.0f;   // units of radius a fleck spreads to at most
constexpr float kFoamMin = 0.02f;      // thinner foam than this lets a quiet tile go

int64_t key3(int a, int b, int c) {
	return (static_cast<int64_t>(a) << 48) ^ (static_cast<int64_t>(static_cast<uint32_t>(b) & 0xFFFFFFu) << 24) ^
	       static_cast<int64_t>(static_cast<uint32_t>(c) & 0xFFFFFFu);
}

int floorDiv(int a, int b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }

// AVX2 and FMA, and an OS that saves the YMM registers.
bool hasAvx2() {
#ifndef _MSC_VER
	__builtin_cpu_init();
	return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma");
#else
	int r[4];
	__cpuid(r, 0);
	if (r[0] < 7) return false;
	__cpuid(r, 1);
	const bool fma = (r[2] >> 12) & 1, osxsave = (r[2] >> 27) & 1, avx = (r[2] >> 28) & 1;
	if (!fma || !osxsave || !avx || (_xgetbv(0) & 6) != 6) return false;
	__cpuidex(r, 7, 0);
	return (r[1] >> 5) & 1;
#endif
}
const bool kAvx2 = hasAvx2();

// The kernel over one tile: vd = K * pad, eight cells a lane, four rows at a time so
// enough multiply-adds are in flight.
VW_AVX2 void convolveAvx2(const float* pad, const Offset* k, size_t nk, float* vd) {
	for (int y = 0; y < kN; y += 4) {
		__m256 a[8];
		for (__m256& v : a) v = _mm256_setzero_ps();
		for (size_t i = 0; i < nk; ++i) {
			const float* s = pad + (y + kR + k[i].dy) * kPad + kR + k[i].dx;
			const __m256 w = _mm256_set1_ps(k[i].w);
			for (int r = 0; r < 4; ++r) {
				a[2 * r] = _mm256_fmadd_ps(w, _mm256_loadu_ps(s + r * kPad), a[2 * r]);
				a[2 * r + 1] = _mm256_fmadd_ps(w, _mm256_loadu_ps(s + r * kPad + 8), a[2 * r + 1]);
			}
		}
		for (int r = 0; r < 4; ++r) {
			_mm256_storeu_ps(vd + (y + r) * kN, a[2 * r]);
			_mm256_storeu_ps(vd + (y + r) * kN + 8, a[2 * r + 1]);
		}
	}
	_mm256_zeroupper();
}

}  // namespace

struct Sim::Impl {
	explicit Impl(Settings& s) : settings(s) {}

	Settings& settings;
	std::vector<float> planeZ;

	struct Tile {
		int plane = 0, gx = 0, gy = 0;
		int nb[9];                       // the 3 x 3 tiles around it, (dy + 1) * 3 + dx + 1; -1: none
		float water[kN * kN];
		int slot = -1;                   // its simulation state, or -1
		// Walls: each dry position of the kernel's pad (land, or no tile at all) that the
		// kernel reads takes the height of its mirror image in the water, so the edge
		// reflects waves the way a vertical wall does (no flow through it, the surface free
		// to rise and fall against it). ghostOf: pad position -> mirror pad position, or -1;
		// empty for tiles with water all around.
		std::vector<int16_t> ghostOf;
		std::vector<std::pair<int16_t, int16_t>> ghosts;
	};
	std::vector<Tile> tiles;
	std::unordered_map<int64_t, int> tileAt;

	struct Slot {
		int tile = -1;
		alignas(16) float h[kN * kN];    // the simulated surface
		alignas(16) float hp[kN * kN];   // ...a step ago
		alignas(16) float vd[kN * kN];
		alignas(16) float brk[kN * kN];
		alignas(16) float visc[kN * kN];
		alignas(16) float head[kN * kN]; // what bodies push with this step
		alignas(16) float dip[kN * kN];  // drawn = h - dip: bodies' dips pulled inside their waterlines
		bool hasHead = false;
		float amp = 0;                   // largest drawn |h - dip|
		float foam[kN * kN];             // what is drawn, 0 to 1: the flecks over each cell
		float froth[kN * kN];            // what breaking waves have gathered towards a fleck
		float foamTop = 0;               // the largest drawn
		uint16_t caps[kN];               // cells (a row each) shedding foam this step
		float edge[9] = {};              // largest |h| within kR of each neighbour, by neighbour index
		int quiet = 0;
	};
	std::vector<std::unique_ptr<Slot>> slots;
	std::vector<int> freeSlots;
	std::vector<int> active;            // simulated tiles
	std::vector<int> wake;              // tiles to simulate from the next step on

	struct Part {
		std::vector<float> v;           // triangle soup
	};
	std::unordered_map<int, std::vector<Part>> shapes;
	unsigned shapeVer = 0;               // changes whenever a shape does
	struct Sample {
		double t = 0;
		std::vector<Mat34> m;
	};
	// A body's push on one cell: the slow (resting) part of what is under water, what
	// pierces the surface, and the dip drawn there.
	struct Slow {
		float s = 0, p = 0, e = 0;
		int stamp = 0;                   // the last step the body was over it; 0: no push here
	};
	// ...kept a tile's worth together, so that a large body does not look up every cell.
	struct Block {
		int tile = -1;                   // the tile of the water these cells are
		int live = 0;                    // how many have a push
		Slow cell[kN * kN];
	};
	struct Body {
		int shape = 0;
		std::deque<Sample> samples;
		bool present = false;
		float at[3] = {};                // where it was a step ago (the mean of its parts)
		bool placed = false;
		std::unordered_map<int64_t, Block> slow;  // by the tile's key (see tileAt)
		// A big body is rasterised once and the result kept, for as long as it only moves
		// along the water: a ship's footprint is the most that is done in a step. (By plane.)
		struct Stamp {
			unsigned shapeVer = 0;
			float zs = 0, headMax = 0, depthMax = 0, radius = 1;
			std::vector<Mat34> mats;     // the poses it was made for
			float x0 = 0, y0 = 0, x1 = 0, y1 = 0, z0 = 0, z1 = 0;  // its bounds, then
			int cx0 = 0, cy0 = 0, sw = 0, shh = 0;                 // its grid, then
			std::vector<float> subP, subS;
		};
		std::unordered_map<int, Stamp> stamps;
	};
	std::unordered_map<int, Body> bodies;
	struct Impulse {
		int plane;
		float x, y, depth, radius;
	};
	std::vector<Impulse> impulses;
	struct Patch {
		int plane;
		float x, y, radius, amount;
	};
	std::vector<Patch> patches;          // foam to put down
	struct Fleck {
		float x, y;                      // in cells, from the world's origin
		float u, v;                      // units/s
		float du, dv;                    // the drift it settles to
		float amount, radius;            // as shed
		float age, spent;                // seconds, and the share of its life gone
		float pace;                      // how fast it goes, over settings.foamLife
		int tile;
	};
	std::vector<Fleck> flecks;
	size_t oldest = 0;                   // the next to give way when there are too many
	float churn = 0;                     // s: turns the swirls over
	int foamWait = 0;                    // steps since the foam was last drawn
	uint32_t seed = 0x2545F491u;
	float rnd() {                        // 0 to 1
		seed ^= seed << 13;
		seed ^= seed >> 17;
		seed ^= seed << 5;
		return (seed >> 8) * (1.0f / 16777216.0f);
	}
	float rnd(float lo, float hi) { return lo + (hi - lo) * rnd(); }

	std::vector<Offset> kernel = expandKernel();
	double simTime = -1;
	int stamp = 0;
	Stats stats;

	// scratch
	std::vector<Mat34> mats;
	std::vector<std::pair<int, int>> whitecaps;  // (tile, cell) shedding foam this step
	std::vector<float> world, zlo, zhi, subP, subS, cellP, cellS, cellE, cellR, tmp;
	// A moving body's cut through a water plane, this step: how much of each cell it covers.
	struct Hull {
		int plane, cx0, cy0, w, hgt;
		float vx, vy, speed, share;
		bool froths;                     // fast enough to count for foam
		std::vector<float> cover;
	};
	std::vector<Hull> hulls;             // the first hullCount are this step's
	size_t hullCount = 0;
	std::vector<uint8_t> shut, grown, outside, byteTmp;
	std::vector<float> joined, most, widest, filled, ready;  // shedding and pushing clusters
	std::vector<int> lowest, highest, intTmp;       // ...the first and last body near
	std::vector<float> floatTmp;
	// What a thread works a tile's neighbourhood out in.
	struct Scratch {
		alignas(16) float pad[kPad * kPad];   // h + head of a tile and its kernel margin
		alignas(16) float vpad[kPad * kPad];  // h - h_prev (the surface velocity) of the same
	};
	Scratch scratch[workpool::Pool::kMax];

	// f(first, last, worker) over [0, n), shared with the pool's threads if there are any.
	template <class F>
	void share(int n, int grain, F&& f) {
		if (settings.pool) settings.pool->run(n, grain, f);
		else if (n > 0) f(0, n, 0);
	}

	// ------------------------------------------------------------ tiles

	Slot* slotOf(int tile) { return tiles[tile].slot >= 0 ? slots[tiles[tile].slot].get() : nullptr; }
	const Slot* slotOf(int tile) const { return tiles[tile].slot >= 0 ? slots[tiles[tile].slot].get() : nullptr; }

	Slot* activate(int tile) {
		Tile& t = tiles[tile];
		if (t.slot >= 0) return slots[t.slot].get();
		if (static_cast<int>(active.size()) >= settings.maxTiles) return nullptr;
		int s;
		if (!freeSlots.empty()) {
			s = freeSlots.back();
			freeSlots.pop_back();
		} else {
			s = static_cast<int>(slots.size());
			slots.push_back(std::make_unique<Slot>());
		}
		Slot& S = *slots[s];
		std::memset(S.h, 0, sizeof S.h);
		std::memset(S.hp, 0, sizeof S.hp);
		std::memset(S.head, 0, sizeof S.head);
		std::memset(S.dip, 0, sizeof S.dip);
		std::memset(S.foam, 0, sizeof S.foam);
		std::memset(S.froth, 0, sizeof S.froth);
		S.foamTop = 0;
		S.tile = tile;
		S.hasHead = false;
		S.amp = 0;
		S.quiet = 0;
		std::fill(std::begin(S.edge), std::end(S.edge), 0.0f);
		t.slot = s;
		active.push_back(tile);
		return &S;
	}

	void release(int tile) {
		Tile& t = tiles[tile];
		if (t.slot < 0) return;
		freeSlots.push_back(t.slot);
		t.slot = -1;
	}

	int tileOf(int plane, int cx, int cy, int& lx, int& ly) const {
		int gx = floorDiv(cx, kN), gy = floorDiv(cy, kN);
		auto it = tileAt.find(key3(plane, gx, gy));
		if (it == tileAt.end()) return -1;
		lx = cx - gx * kN;
		ly = cy - gy * kN;
		return it->second;
	}

	void addHead(int plane, int cx, int cy, float v, float dip) {
		int lx, ly;
		int t = tileOf(plane, cx, cy, lx, ly);
		if (t >= 0) addHeadAt(t, ly * kN + lx, v, dip);
	}

	// ...to cell k of tile t.
	void addHeadAt(int t, int k, float v, float dip) {
		if (!tiles[t].water[k]) return;
		Slot* S = activate(t);
		if (!S) return;
		S->head[k] += v;
		S->dip[k] += dip;
		S->hasHead = true;
	}

	// A new fleck of foam at (x, y), if that is water. life: its own, over settings.foamLife.
	void shed(int plane, float x, float y, float u, float v, float amount, float radius, float life) {
		const float gx = x / kCell, gy = y / kCell;
		int lx, ly;
		int t = tileOf(plane, static_cast<int>(std::floor(gx + 0.5f)), static_cast<int>(std::floor(gy + 0.5f)), lx, ly);
		if (t < 0 || !tiles[t].water[ly * kN + lx]) return;
		const float a = rnd(0.0f, 6.2831853f), d = rnd(0.2f, 1.0f) * kFoamDrift;
		const Fleck f = { gx, gy, u, v, std::cos(a) * d, std::sin(a) * d, std::min(amount, 1.0f), radius, 0.0f, 0.0f,
		                  1.0f / std::max(life, 0.05f), t };
		if (flecks.size() < kMaxFlecks) flecks.push_back(f);
		else flecks[oldest++ % kMaxFlecks] = f;
	}

	// The tile (cx, cy), cells from the low corner of `tile` and less than a tile outside
	// it, is on, and the cell's index there; -1 where there is no water.
	int wetAt(int tile, int cx, int cy, int& k) const {
		int dx = cx < 0 ? -1 : (cx >= kN ? 1 : 0), dy = cy < 0 ? -1 : (cy >= kN ? 1 : 0);
		const int t = tiles[tile].nb[(dy + 1) * 3 + dx + 1];
		if (t < 0) return -1;
		k = (cy - dy * kN) * kN + (cx - dx * kN);
		return tiles[t].water[k] ? t : -1;
	}

	// Moves the flecks on by dt and draws the tiles' foam anew from them. Foam is slow, so
	// this is not done every step: in between, the tiles keep what was drawn.
	void floatFoam(float dt) {
		if (settings.foam <= 0) flecks.clear();
		for (int tile : active) std::memset(slots[tiles[tile].slot]->foam, 0, sizeof Slot::foam);
		const float life = std::max(settings.foamLife, 0.1f);
		const float keepV = std::exp(-dt / kFoamDrag);
		churn = std::fmod(churn + dt, 1000.0f);
		size_t keep = 0;
		for (size_t n = 0; n < flecks.size(); ++n) {
			Fleck f = flecks[n];
			f.age += dt;
			f.spent += dt * f.pace / life;
			if (f.spent >= 1.0f) continue;
			const float radius = std::min(f.radius + kFoamGrow * std::sqrt(f.age), kFoamWidest);
			const float left = 1.0f - f.spent;
			// (thinning as it spreads and ages)
			const float thin = f.radius / radius;
			const float amount = f.amount * left * std::sqrt(left * thin * std::sqrt(thin));
			if (amount < kFoamMin) continue;

			const Tile* T = &tiles[f.tile];
			int cx = static_cast<int>(std::floor(f.x + 0.5f)) - T->gx * kN, cy = static_cast<int>(std::floor(f.y + 0.5f)) - T->gy * kN;
			// pushed by the surface: off hulls and down the sides of waves
			auto surface = [&](int x, int y, float& head) {
				int k = 0;
				const Slot* S = nodeAt(f.tile, x, y, k);
				head = S ? S->head[k] : 0.0f;
				return S ? S->h[k] + head : 0.0f;
			};
			float h0, h1, h2, h3;
			const float s0 = surface(cx - 1, cy, h0), s1 = surface(cx + 1, cy, h1);
			const float s2 = surface(cx, cy - 1, h2), s3 = surface(cx, cy + 1, h3);
			const float per = dt / (2.0f * kCell);
			f.u = f.du + (f.u - f.du) * keepV - (kFoamSlide * (s1 - s0) + kFoamShove * (h1 - h0)) * per;
			f.v = f.dv + (f.v - f.dv) * keepV - (kFoamSlide * (s3 - s2) + kFoamShove * (h3 - h2)) * per;
			f.u = std::clamp(f.u, -150.0f, 150.0f);
			f.v = std::clamp(f.v, -150.0f, 150.0f);
			// along x, then y, so that it slides along walls
			int k = 0;
			const float wx = f.x * kCell, wy = f.y * kCell;
			const float flowX = kFoamEddy * std::sin(wy * 0.11f + 1.7f * std::sin(wx * 0.047f) + churn * 0.35f) +
			                    kFoamGather * std::sin(wx * 0.19f + 2.3f * std::sin(wy * 0.083f + churn * 0.11f));
			const float flowY = kFoamEddy * std::sin(wx * 0.097f + 1.9f * std::sin(wy * 0.053f) - churn * 0.29f) +
			                    kFoamGather * std::sin(wy * 0.17f + 2.1f * std::sin(wx * 0.071f - churn * 0.13f));
			float to = f.x + (f.u + flowX) * dt / kCell;
			int tx = static_cast<int>(std::floor(to + 0.5f)) - T->gx * kN;
			if (tx == cx || wetAt(f.tile, tx, cy, k) >= 0) { f.x = to; cx = tx; }
			else f.u = f.du = 0;
			to = f.y + (f.v + flowY) * dt / kCell;
			int ty = static_cast<int>(std::floor(to + 0.5f)) - T->gy * kN;
			if (ty == cy || wetAt(f.tile, cx, ty, k) >= 0) { f.y = to; cy = ty; }
			else f.v = f.dv = 0;
			if (cx < 0 || cy < 0 || cx >= kN || cy >= kN) {
				const int t = wetAt(f.tile, cx, cy, k);
				if (t < 0) continue;
				f.tile = t;
				T = &tiles[t];
			}
			flecks[keep++] = f;

			const float px = f.x - T->gx * kN, py = f.y - T->gy * kN, rc = radius / kCell, inv = 1.0f / (rc * rc);
			const int x0 = static_cast<int>(std::ceil(px - rc)), x1 = static_cast<int>(std::floor(px + rc));
			const int y0 = static_cast<int>(std::ceil(py - rc)), y1 = static_cast<int>(std::floor(py + rc));
			if (x0 >= 0 && y0 >= 0 && x1 < kN && y1 < kN) {  // (all on its own tile: most are)
				Slot* S = activate(f.tile);
				if (!S) continue;
				for (int y = y0; y <= y1; ++y)
					for (int x = x0; x <= x1; ++x) {
						const float w = 1.0f - ((x - px) * (x - px) + (y - py) * (y - py)) * inv;
						const float c = std::max(0.0f, amount * std::min(1.0f, w * 1.5f)) * T->water[y * kN + x];
						S->foam[y * kN + x] += c * (1.0f - S->foam[y * kN + x]);
					}
				continue;
			}
			for (int y = y0; y <= y1; ++y)
				for (int x = x0; x <= x1; ++x) {
					const float w = 1.0f - ((x - px) * (x - px) + (y - py) * (y - py)) * inv;
					const float c = amount * std::min(1.0f, w * 1.5f);
					if (c < kFoamMin * 0.5f) continue;
					const int t = wetAt(f.tile, x, y, k);
					if (t < 0) continue;
					Slot* S = activate(t);
					if (!S) continue;
					S->foam[k] += c * (1.0f - S->foam[k]);
				}
		}
		flecks.resize(keep);
		for (int tile : active) {
			Slot& S = *slots[tiles[tile].slot];
			S.foamTop = *std::max_element(S.foam, S.foam + kN * kN);
		}
	}

	// Where cell (cx, cy) of `tile`'s neighbourhood (cx, cy in [-kR, kN + kR)) is kept: its
	// state and index k, or null where nothing is simulated. Dry cells show their mirror image.
	const Slot* nodeAt(int tile, int cx, int cy, int& k) const {
		const Tile& T = tiles[tile];
		if (!T.ghostOf.empty()) {
			int q = T.ghostOf[(cy + kR) * kPad + cx + kR];
			if (q >= 0) {
				cx = q % kPad - kR;
				cy = q / kPad - kR;
			}
		}
		int dx = cx < 0 ? -1 : (cx >= kN ? 1 : 0), dy = cy < 0 ? -1 : (cy >= kN ? 1 : 0);
		int t = T.nb[(dy + 1) * 3 + dx + 1];
		if (t < 0) return nullptr;
		k = (cy - dy * kN) * kN + (cx - dx * kN);
		return slotOf(t);
	}

	// The drawn height of a cell: the simulated surface less the dip under bodies.
	float displayAt(int tile, int cx, int cy) const {
		int k = 0;
		const Slot* S = nodeAt(tile, cx, cy, k);
		return S ? S->h[k] - S->dip[k] : 0.0f;
	}

	float foamAt(int tile, int cx, int cy) const {
		int k = 0;
		const Slot* S = nodeAt(tile, cx, cy, k);
		return S ? S->foam[k] : 0.0f;
	}

	// Mirror positions for the dry pad cells of every tile next to land.
	void buildGhosts() {
		const int search = kR + 2;
		uint8_t wet[kPad * kPad];
		for (Tile& t : tiles) {
			t.ghostOf.clear();
			t.ghosts.clear();
			bool dry = false;
			for (int py = 0; py < kPad; ++py)
				for (int px = 0; px < kPad; ++px) {
					int cx = px - kR, cy = py - kR;
					int dx = cx < 0 ? -1 : (cx >= kN ? 1 : 0), dy = cy < 0 ? -1 : (cy >= kN ? 1 : 0);
					int nt = t.nb[(dy + 1) * 3 + dx + 1];
					bool w = nt >= 0 && tiles[nt].water[(cy - dy * kN) * kN + (cx - dx * kN)] > 0;
					wet[py * kPad + px] = w;
					dry |= !w;
				}
			if (!dry) continue;
			t.ghostOf.assign(kPad * kPad, -1);
			for (int py = 0; py < kPad; ++py)
				for (int px = 0; px < kPad; ++px) {
					if (wet[py * kPad + px]) continue;
					// only what the kernel (radius kR + 0.5) of one of the tile's own cells reads
					int ox = std::max({ kR - px, 0, px - (kR + kN - 1) }), oy = std::max({ kR - py, 0, py - (kR + kN - 1) });
					if (ox * ox + oy * oy > (kR + 1) * (kR + 1)) continue;
					int best = -1, bestD = 1 << 30;
					for (int sy = -search; sy <= search; ++sy)
						for (int sx = -search; sx <= search; ++sx) {
							int qx = px + sx, qy = py + sy;
							if (qx < 0 || qy < 0 || qx >= kPad || qy >= kPad || !wet[qy * kPad + qx]) continue;
							int d = sx * sx + sy * sy;
							if (d < bestD) {
								bestD = d;
								best = qy * kPad + qx;
							}
						}
					if (best < 0) continue;
					// reflect through the wall, which runs half a cell beyond the nearest water
					int wx = best % kPad, wy = best / kPad;
					int mx = 2 * wx + (px > wx) - (px < wx) - px, my = 2 * wy + (py > wy) - (py < wy) - py;
					int q = (mx >= 0 && my >= 0 && mx < kPad && my < kPad && wet[my * kPad + mx]) ? my * kPad + mx : best;
					t.ghostOf[py * kPad + px] = static_cast<int16_t>(q);
					t.ghosts.push_back({ static_cast<int16_t>(py * kPad + px), static_cast<int16_t>(q) });
				}
		}
	}

	// ------------------------------------------------------------ bodies

	bool interpolate(const Body& b, double t, std::vector<Mat34>& out) const {
		if (b.samples.empty()) return false;
		const Sample* a = &b.samples.front();
		const Sample* c = a;
		for (const Sample& s : b.samples) {
			if (s.t <= t) a = &s;
			c = &s;
			if (s.t >= t) break;
		}
		if (c->t < a->t || c->m.size() != a->m.size() || c->t - a->t < 1e-6) {
			out = (t >= c->t) ? c->m : a->m;
			return true;
		}
		float u = static_cast<float>(std::clamp((t - a->t) / (c->t - a->t), 0.0, 1.0));
		out.resize(a->m.size());
		for (size_t i = 0; i < out.size(); ++i)
			for (int r = 0; r < 3; ++r)
				for (int k = 0; k < 4; ++k) out[i].m[r][k] = a->m[i].m[r][k] + (c->m[i].m[r][k] - a->m[i].m[r][k]) * u;
		return true;
	}

	// How a body moved in the last step, and how much it froths the water doing so.
	struct Motion {
		float vx = 0, vy = 0;            // along the surface, units/s (capped)
		float speed = 0;                 // including up and down (capped)
		float share = 0;                 // 0: too slow to leave foam; 1: fast
	};
	Motion motionOf(Body& b, const std::vector<Mat34>& m, float dt) const {
		Motion out;
		if (m.empty()) return out;
		float at[3] = {}, moved[3] = {};
		for (const Mat34& M : m)
			for (int r = 0; r < 3; ++r) at[r] += M.m[r][3] / m.size();
		for (int r = 0; r < 3; ++r) {
			moved[r] = (at[r] - b.at[r]) / dt;
			b.at[r] = at[r];
		}
		if (!b.placed) {
			b.placed = true;
			return out;
		}
		const float speed = std::sqrt(moved[0] * moved[0] + moved[1] * moved[1] + moved[2] * moved[2]);
		if (speed > kFoamJump) return out;
		const float cap = std::min(1.0f, kFoamTop / std::max(speed, 1.0f));
		out.vx = moved[0] * cap;
		out.vy = moved[1] * cap;
		out.speed = speed * cap;
		out.share = settings.foam > 0 ? std::clamp((speed - kFoamSpeed) / (kFoamSpeedFull - kFoamSpeed), 0.0f, 1.0f) : 0.0f;
		return out;
	}

	// Foam off the waterline cells of what moves: thrown aside all round, hardest at the
	// bow; churned up and dragged along behind the stern. cellR: how much of each cell is
	// covered; cellE: zero on the rim; cellP: smooth, falling off outwards. motionAt(i, j):
	// how the rim there moves.
	template <class MotionAt>
	void shedFoam(const MotionAt& motionAt, int plane, int cx0, int cy0, int w, int hgt, float dt) {
		for (int j = 1; j + 1 < hgt; ++j)
			for (int i = 1; i + 1 < w; ++i) {
				const int c = j * w + i;
				if (cellR[c] <= 0.0f || cellE[c] > 0.0f) continue;
				float nx = cellP[c - 1] - cellP[c + 1], ny = cellP[c - w] - cellP[c + w];
				const float len = std::sqrt(nx * nx + ny * ny);
				if (len < 1e-4f) continue;
				nx /= len;
				ny /= len;
				const Motion mo = motionAt(i, j);
				if (mo.share <= 0.0f) continue;
				const float along = std::sqrt(mo.vx * mo.vx + mo.vy * mo.vy);
				const float often = mo.share * std::clamp(mo.speed / 200.0f, 0.5f, 2.0f) * settings.foam * dt;
				const float thick = 0.5f + 0.5f * mo.share;
				const float facing = along > 1.0f ? (nx * mo.vx + ny * mo.vy) / along : 0.0f;
				const float cover = std::min(1.0f, cellR[c] / 3.0f);
				const float x = (cx0 + i) * kCell, y = (cy0 + j) * kCell;
				// (whole flecks, and the fraction left over by chance)
				int count = static_cast<int>(often * cover * kFoamShed * (0.6f + std::max(facing, 0.0f)) + rnd());
				for (int q = 0; q < count; ++q) {
					// (most go out together, as the two arms of the wake; some lag behind them)
					const bool arm = rnd() < 0.6f;
					const float out = mo.speed * kFoamOut * (arm ? rnd(0.95f, 1.2f) : rnd(0.2f, 0.9f));
					const float on = 0.12f * std::max(facing, 0.0f), off = rnd(1.0f, 5.0f);
					shed(plane, x + nx * off + rnd(-2.0f, 2.0f), y + ny * off + rnd(-2.0f, 2.0f), nx * out + mo.vx * on,
					     ny * out + mo.vy * on, thick * rnd(0.45f, 0.95f), rnd(3.5f, 7.0f), arm ? rnd(0.6f, 1.5f) : rnd(0.3f, 1.1f));
				}
				if (facing > -0.35f) continue;
				count = static_cast<int>(often * cover * kFoamChurn * -facing + rnd());
				for (int q = 0; q < count; ++q) {
					const float drag = rnd(0.1f, 0.5f), stir = mo.speed * 0.16f, off = rnd(1.0f, 10.0f);
					shed(plane, x + nx * off + rnd(-4.0f, 4.0f), y + ny * off + rnd(-4.0f, 4.0f),
					     mo.vx * drag + rnd(-stir, stir), mo.vy * drag + rnd(-stir, stir), thick * rnd(0.5f, 1.0f), rnd(4.0f, 8.0f),
					     rnd(0.2f, 0.75f));
				}
			}
	}

	// Keeps the cut of a moving body (cellR, as bodyHeads has it) for joinHulls.
	void addHull(const Motion& mo, bool froths, int plane, int cx0, int cy0, int w, int hgt) {
		if (std::none_of(cellR.begin(), cellR.end(), [](float c) { return c > 0.0f; })) return;
		if (hullCount == hulls.size()) hulls.emplace_back();
		Hull& u = hulls[hullCount++];
		u.plane = plane;
		u.cx0 = cx0;
		u.cy0 = cy0;
		u.w = w;
		u.hgt = hgt;
		u.vx = mo.vx;
		u.vy = mo.vy;
		u.speed = mo.speed;
		u.share = mo.share;
		u.froths = froths;
		u.cover = cellR;
	}

	// This step's moving bodies, those close together taken as one shape: for their push on
	// the water and for their foam.
	void joinHulls() {
		std::vector<int> group(hullCount);
		for (size_t i = 0; i < hullCount; ++i) group[i] = static_cast<int>(i);
		auto root = [&](int i) {
			while (group[i] != i) i = group[i] = group[group[i]];
			return i;
		};
		// (their grids, margins and all, overlap if they may be that close)
		for (size_t i = 0; i < hullCount; ++i)
			for (size_t j = i + 1; j < hullCount; ++j) {
				const Hull &a = hulls[i], &b = hulls[j];
				const int g = 2 * kMergeCells - 1;
				if (a.plane != b.plane || a.cx0 > b.cx0 + b.w + g || b.cx0 > a.cx0 + a.w + g || a.cy0 > b.cy0 + b.hgt + g ||
				    b.cy0 > a.cy0 + a.hgt + g)
					continue;
				group[root(static_cast<int>(i))] = root(static_cast<int>(j));
			}
		std::vector<std::vector<const Hull*>> members(hullCount);
		for (size_t i = 0; i < hullCount; ++i) members[root(static_cast<int>(i))].push_back(&hulls[i]);
		const float dt = static_cast<float>(kStep);
		std::vector<const Hull*> foaming;
		for (const auto& m : members) {
			if (m.size() > 1) pushGaps(m);
			foaming.clear();
			for (const Hull* u : m)
				if (u->froths) foaming.push_back(u);
			if (std::none_of(foaming.begin(), foaming.end(), [](const Hull* u) { return u->share > 0.0f; })) continue;
			if (foaming.size() > 1 && shedCluster(foaming, dt)) continue;
			for (const Hull* u : foaming) shedHull(*u, dt);
		}
		hullCount = 0;
	}

	// The grid around a cluster, with a margin. False if it is too big to be worked on.
	static bool clusterGrid(const std::vector<const Hull*>& m, int& x0, int& y0, int& w, int& hgt) {
		const int pad = kMergeCells + 2;
		int x1 = INT32_MIN, y1 = INT32_MIN;
		x0 = y0 = INT32_MAX;
		for (const Hull* u : m) {
			x0 = std::min(x0, u->cx0 - pad);
			y0 = std::min(y0, u->cy0 - pad);
			x1 = std::max(x1, u->cx0 + u->w + pad);
			y1 = std::max(y1, u->cy0 + u->hgt + pad);
		}
		w = x1 - x0;
		hgt = y1 - y0;
		return static_cast<int64_t>(w) * hgt <= kMaxGroupCells;
	}

	// Gives each cell of a w x hgt grid op() of the cells within r of it, both ways (those
	// off the grid left out). A direction at a time, so a large grid costs little more than
	// its cells.
	template <class T, class Op>
	static void spread(std::vector<T>& v, std::vector<T>& rows, int w, int hgt, int r, Op op) {
		rows = v;
		for (int j = 0; j < hgt; ++j) {
			const T* in = v.data() + static_cast<size_t>(j) * w;
			T* out = rows.data() + static_cast<size_t>(j) * w;
			for (int d = 1; d <= r; ++d) {
				for (int i = 0; i < w - d; ++i) out[i] = op(out[i], in[i + d]);
				for (int i = d; i < w; ++i) out[i] = op(out[i], in[i - d]);
			}
		}
		v = rows;
		for (int j = 0; j < hgt; ++j) {
			T* out = v.data() + static_cast<size_t>(j) * w;
			for (int other = std::max(j - r, 0); other <= std::min(j + r, hgt - 1); ++other) {
				const T* in = rows.data() + static_cast<size_t>(other) * w;
				for (int i = 0; i < w; ++i) out[i] = op(out[i], in[i]);
			}
		}
	}

	// The narrow gaps between bodies that move together push the water as the bodies beside
	// them do, so that the cluster makes one wake rather than each body its own. (A grey
	// closing of their depths: what it adds between two or more of them.) While they are
	// slow the push is taken out of what is drawn again, so the water between them does not
	// sink out of sight; at speed that would stand up as bars across the gaps, and is not.
	void pushGaps(const std::vector<const Hull*>& m) {
		int x0, y0, w, hgt;
		if (!clusterGrid(m, x0, y0, w, hgt)) return;
		const size_t cells = static_cast<size_t>(w) * hgt;
		joined.assign(cells, 0.0f);      // the deepest cut in each cell
		ready.assign(cells, 1.0f);       // how joined the slowest of those near is
		lowest.assign(cells, INT32_MAX); // which bodies are near (twice as far): the first
		highest.assign(cells, -1);       // ...and the last of them, apart if more than one is
		float pace = 0.0f, bulk = 0.0f;  // the cluster's speed along the water, by what it cuts
		for (size_t n = 0; n < m.size(); ++n) {
			const Hull& u = *m[n];
			const float along = std::sqrt(u.vx * u.vx + u.vy * u.vy);
			const float moving = std::clamp((along - kMergeSlow) / (kMergeFull - kMergeSlow), 0.0f, 1.0f);
			for (int j = 0; j < u.hgt; ++j)
				for (int i = 0; i < u.w; ++i) {
					const float c = u.cover[static_cast<size_t>(j) * u.w + i];
					if (c <= 0.0f) continue;
					pace += along * c;
					bulk += c;
					const size_t q = static_cast<size_t>(u.cy0 - y0 + j) * w + u.cx0 - x0 + i;
					joined[q] = std::max(joined[q], c);
					ready[q] = std::min(ready[q], moving);
					lowest[q] = std::min(lowest[q], static_cast<int>(n));
					highest[q] = std::max(highest[q], static_cast<int>(n));
				}
		}
		const auto smaller = [](auto a, auto b) { return b < a ? b : a; };
		const auto larger = [](auto a, auto b) { return a < b ? b : a; };
		widest = joined;                 // the deepest within kMergeCells
		spread(widest, floatTmp, w, hgt, kMergeCells, larger);
		// (a cell of a gap may be right by one side of it and far from the other)
		spread(ready, floatTmp, w, hgt, 2 * kMergeCells, smaller);
		spread(lowest, intTmp, w, hgt, 2 * kMergeCells, smaller);
		spread(highest, intTmp, w, hgt, 2 * kMergeCells, larger);
		filled.assign(cells, 0.0f);
		bool any = false;
		for (int j = kMergeCells; j + kMergeCells < hgt; ++j)
			for (int i = kMergeCells; i + kMergeCells < w; ++i) {
				const size_t c = static_cast<size_t>(j) * w + i;
				if (lowest[c] >= highest[c] || ready[c] <= 0.0f) continue;
				float low = 1e30f;
				for (int y = j - kMergeCells; y <= j + kMergeCells; ++y)
					for (int x = i - kMergeCells; x <= i + kMergeCells; ++x) low = std::min(low, widest[static_cast<size_t>(y) * w + x]);
				const float add = (low - joined[c]) * ready[c];
				if (add <= 0.0f) continue;
				filled[c] = add;
				any = true;
			}
		if (!any) return;
		blur(filled, w, hgt);  // as the bodies' own push is
		const float level = std::clamp((kMergeSeen - pace / bulk) / (kMergeSeen - kMergeFull), 0.0f, 1.0f);
		for (int j = 0; j < hgt; ++j)
			for (int i = 0; i < w; ++i) {
				const float v = filled[static_cast<size_t>(j) * w + i] * settings.strength;
				if (v > 0.0f) addHead(m[0]->plane, x0 + i, y0 + j, v, -v * level);
			}
	}

	void shedHull(const Hull& u, float dt) {
		if (u.share <= 0.0f) return;
		cellR = u.cover;
		erode(cellR, cellE, u.w, u.hgt);
		cellP = cellR;
		blur(cellP, u.w, u.hgt);
		Motion mo;
		mo.vx = u.vx;
		mo.vy = u.vy;
		mo.speed = u.speed;
		mo.share = u.share;
		shedFoam([&](int, int) { return mo; }, u.plane, u.cx0, u.cy0, u.w, u.hgt, dt);
	}

	// Several bodies as one shape: the narrow gaps between them and what they enclose are
	// filled in, and foam comes off the outline of it all. False if it is too big for that.
	bool shedCluster(const std::vector<const Hull*>& m, float dt) {
		int x0, y0, w, hgt;
		if (!clusterGrid(m, x0, y0, w, hgt)) return false;
		const size_t cells = static_cast<size_t>(w) * hgt;
		cellR.assign(cells, 0.0f);
		for (const Hull* u : m)
			for (int j = 0; j < u->hgt; ++j)
				for (int i = 0; i < u->w; ++i) {
					float& c = cellR[static_cast<size_t>(u->cy0 - y0 + j) * w + u->cx0 - x0 + i];
					c = std::max(c, u->cover[static_cast<size_t>(j) * u->w + i]);
				}
		// close the gaps: grow the shape by kMergeCells, then shrink it back
		grown.assign(cells, 0);
		for (size_t c = 0; c < cells; ++c) grown[c] = cellR[c] > 0.0f;
		spread(grown, byteTmp, w, hgt, kMergeCells, [](uint8_t a, uint8_t b) { return static_cast<uint8_t>(a | b); });
		shut = grown;
		spread(shut, byteTmp, w, hgt, kMergeCells, [](uint8_t a, uint8_t b) { return static_cast<uint8_t>(a & b); });
		for (int j = 0; j < hgt; ++j)
			for (int i = 0; i < w; ++i)
				if (i < kMergeCells || j < kMergeCells || i + kMergeCells >= w || j + kMergeCells >= hgt)
					shut[static_cast<size_t>(j) * w + i] = 0;
		// what cannot be reached from the grid's border without crossing it is inside
		outside.assign(cells, 0);
		std::vector<int> todo { 0 };
		outside[0] = 1;
		while (!todo.empty()) {
			const int c = todo.back();
			todo.pop_back();
			const int i = c % w, j = c / w;
			const int next[4] = { i > 0 ? c - 1 : -1, i + 1 < w ? c + 1 : -1, j > 0 ? c - w : -1, j + 1 < hgt ? c + w : -1 };
			for (int q : next) {
				if (q < 0 || outside[q] || shut[q] || cellR[q] > 0.0f) continue;
				outside[q] = 1;
				todo.push_back(q);
			}
		}
		for (size_t c = 0; c < cells; ++c)
			if (!outside[c] && cellR[c] <= 0.0f) cellR[c] = 3.0f;  // (filled in: covered in full)
		erode(cellR, cellE, w, hgt);
		cellP = cellR;
		blur(cellP, w, hgt);
		blur(cellP, w, hgt);
		// the rim moves as the bodies near it do
		auto motionAt = [&](int i, int j) {
			Motion mo;
			float sum = 0;
			const int cx = x0 + i, cy = y0 + j, reach = kMergeCells + 1;
			for (const Hull* u : m) {
				float weight = 0;
				for (int y = std::max(cy - reach, u->cy0); y <= std::min(cy + reach, u->cy0 + u->hgt - 1); ++y)
					for (int x = std::max(cx - reach, u->cx0); x <= std::min(cx + reach, u->cx0 + u->w - 1); ++x)
						weight += u->cover[static_cast<size_t>(y - u->cy0) * u->w + x - u->cx0];
				mo.vx += weight * u->vx;
				mo.vy += weight * u->vy;
				mo.speed += weight * u->speed;
				mo.share += weight * u->share;
				sum += weight;
			}
			if (sum <= 0) return Motion {};
			mo.vx /= sum;
			mo.vy /= sum;
			mo.speed /= sum;
			mo.share /= sum;
			return mo;
		};
		shedFoam(motionAt, m[0]->plane, x0, y0, w, hgt, dt);
		return true;
	}

	// Whether the raster kept in st fits the body as it is now: the same turn (to within what
	// moves no point of it by kStampSlip), the same height, and the parts keeping their
	// places to one another. (nx, ny): by how many samples it has moved along.
	bool stampFits(const Body::Stamp& st, const std::vector<Mat34>& m, float zs, int& nx, int& ny) const {
		if (st.sw == 0 || st.shapeVer != shapeVer || st.zs != zs || st.headMax != settings.headMax ||
		    st.depthMax != settings.depthMax || st.mats.size() != m.size())
			return false;
		const float slip = kStampSlip / st.radius;
		float dx = 0, dy = 0;
		for (size_t i = 0; i < m.size(); ++i) {
			const Mat34& a = m[i];
			const Mat34& c = st.mats[i];
			for (int r = 0; r < 3; ++r)
				for (int k = 0; k < 3; ++k)
					if (!(std::fabs(a.m[r][k] - c.m[r][k]) <= slip)) return false;
			if (!(std::fabs(a.m[2][3] - c.m[2][3]) <= kStampZ)) return false;
			const float ex = a.m[0][3] - c.m[0][3], ey = a.m[1][3] - c.m[1][3];
			if (i == 0) {
				dx = ex;
				dy = ey;
			} else if (!(std::fabs(ex - dx) <= 1.0f && std::fabs(ey - dy) <= 1.0f)) {
				return false;
			}
		}
		if (!(std::fabs(dx) < 1e6f && std::fabs(dy) < 1e6f)) return false;
		nx = static_cast<int>(std::lround(dx / kSub));
		ny = static_cast<int>(std::lround(dy / kSub));
		return true;
	}

	// The push of body b this step, added to the tiles. Each column where the body pierces
	// the surface presses with the depth it reaches below it there (capped), as a pressure
	// patch does in linear ship-wave theory: moving, that makes the bow wave, the trough
	// behind and the wake; at rest, the surface settles into the body's dip and lies flat
	// around it. Parts wholly under water push only with what changed lately (high-passed
	// with settings.tau), and less the deeper they are: a body resting on the bottom leaves
	// the surface alone, one moving under it does not. The surface is simulated with the
	// push blurred over a cell, which keeps grid noise down; what is drawn has the dip
	// pulled back a cell inside the waterline, so it stays hidden in the body (hollow hulls
	// stay dry inside) and the water around a floating body shows no moat.
	void bodyHeads(Body& b, double t, float dt) {
		const float followS = std::min(1.0f, dt / std::max(settings.tau, 0.01f));
		const float fade = b.present ? 1.0f : std::min(1.0f, dt / kFadeTau);
		auto sh = shapes.find(b.shape);
		if (b.present && sh != shapes.end() && interpolate(b, t, mats)) {
			const Motion motion = motionOf(b, mats, dt);
			const std::vector<Part>& parts = sh->second;
			// parts in world space, and their bounds (only made when a plane needs them)
			float x0 = 1e30f, y0 = 1e30f, z0 = 1e30f, x1 = -1e30f, y1 = -1e30f, z1 = -1e30f;
			bool haveWorld = false;
			auto buildWorld = [&]() {
				if (haveWorld) return;
				haveWorld = true;
				world.clear();
				for (size_t pi = 0; pi < parts.size(); ++pi) {
				const Mat34& M = mats.size() == 1 ? mats[0] : mats[std::min(pi, mats.size() - 1)];
				const std::vector<float>& v = parts[pi].v;
				for (size_t k = 0; k + 2 < v.size(); k += 3) {
					float x = M.m[0][0] * v[k] + M.m[0][1] * v[k + 1] + M.m[0][2] * v[k + 2] + M.m[0][3];
					float y = M.m[1][0] * v[k] + M.m[1][1] * v[k + 1] + M.m[1][2] * v[k + 2] + M.m[1][3];
					float z = M.m[2][0] * v[k] + M.m[2][1] * v[k + 1] + M.m[2][2] * v[k + 2] + M.m[2][3];
					world.push_back(x);
					world.push_back(y);
					world.push_back(z);
					x0 = std::min(x0, x); x1 = std::max(x1, x);
					y0 = std::min(y0, y); y1 = std::max(y1, y);
					z0 = std::min(z0, z); z1 = std::max(z1, z);
				}
			}
			};
			for (int plane = 0; plane < static_cast<int>(planeZ.size()); ++plane) {
				const float zs = planeZ[plane];
				// a raster kept from before, if it fits (moved along by (nx, ny) samples)
				const Body::Stamp* kept = nullptr;
				int nx = 0, ny = 0;
				{
					auto it = b.stamps.find(plane);
					if (it != b.stamps.end()) {
						if (stampFits(it->second, mats, zs, nx, ny)) kept = &it->second;
						else b.stamps.erase(it);
					}
				}
				float bx0, by0, bx1, by1, bz0, bz1;
				if (kept) {
					bx0 = kept->x0 + nx * kSub; bx1 = kept->x1 + nx * kSub;
					by0 = kept->y0 + ny * kSub; by1 = kept->y1 + ny * kSub;
					bz0 = kept->z0; bz1 = kept->z1;
				} else {
					buildWorld();
					bx0 = x0; bx1 = x1; by0 = y0; by1 = y1; bz0 = z0; bz1 = z1;
				}
				if (bz0 > zs + 1.0f || bz1 < zs - settings.depthMax) continue;
				// cell grid around the footprint, one cell of margin for the blur
				int cx0 = static_cast<int>(std::floor(bx0 / kCell + 0.5f)) - 1, cx1 = static_cast<int>(std::floor(bx1 / kCell + 0.5f)) + 1;
				int cy0 = static_cast<int>(std::floor(by0 / kCell + 0.5f)) - 1, cy1 = static_cast<int>(std::floor(by1 / kCell + 0.5f)) + 1;
				int w = cx1 - cx0 + 1, hgt = cy1 - cy0 + 1;
				const int maxCells = settings.maxBodyCells > 0 ? std::min(settings.maxBodyCells, kHardBodyCells) : kHardBodyCells;
				if (w > maxCells || hgt > maxCells) continue;
				// the samples the cells are made of: their grid (sw x shh), where cell (i, j)'s
				// first one is at (2i - ix, 2j - iy) in it
				const std::vector<float>* srcP = &subP;
				const std::vector<float>* srcS = &subS;
				int sw = 2 * w, shh = 2 * hgt, ix = 0, iy = 0;
				if (kept) {
					srcP = &kept->subP;
					srcS = &kept->subS;
					sw = kept->sw;
					shh = kept->shh;
					ix = nx + 2 * (kept->cx0 - cx0);
					iy = ny + 2 * (kept->cy0 - cy0);
				} else {
					subP.assign(static_cast<size_t>(sw) * shh, 0.0f);
					subS.assign(subP.size(), 0.0f);
					zlo.resize(subP.size());
					zhi.resize(subP.size());
					size_t vbase = 0;
					for (size_t pi = 0; pi < parts.size(); ++pi) {
						size_t nv = parts[pi].v.size() / 3;
						rasterisePart(world.data() + vbase * 3, nv, zs, cx0, cy0, sw, shh);
						vbase += nv;
					}
				}
				// cells: the mean of their samples (partly covered edge cells press less)
				cellP.assign(static_cast<size_t>(w) * hgt, 0.0f);
				cellS.assign(cellP.size(), 0.0f);
				{
					const std::vector<float>& sp = *srcP;
					const std::vector<float>& ss = *srcS;
					auto at = [&](const std::vector<float>& a, int i, int j) {
						return i < 0 || j < 0 || i >= sw || j >= shh ? 0.0f : a[static_cast<size_t>(j) * sw + i];
					};
					// the cells whose four samples all lie in the grid
					const int iLo = std::max(0, (ix + 1) / 2), iHi = sw - 2 + ix < 0 ? -1 : std::min(w - 1, (sw - 2 + ix) / 2);
					for (int j = 0; j < hgt; ++j) {
						const int sj = 2 * j - iy;
						const bool rows = sj >= 0 && sj + 1 < shh;
						int i = 0;
						auto slow = [&](int upTo) {
							for (; i < upTo; ++i) {
								const int si = 2 * i - ix;
								cellP[j * w + i] = 0.25f * (at(sp, si, sj) + at(sp, si + 1, sj) + at(sp, si, sj + 1) + at(sp, si + 1, sj + 1));
								cellS[j * w + i] = 0.25f * (at(ss, si, sj) + at(ss, si + 1, sj) + at(ss, si, sj + 1) + at(ss, si + 1, sj + 1));
							}
						};
						if (!rows || iLo > iHi) {
							slow(w);
							continue;
						}
						slow(iLo);
						for (; i <= iHi; ++i) {
							const size_t s0 = static_cast<size_t>(sj) * sw + (2 * i - ix), s1 = s0 + sw;
							cellP[j * w + i] = 0.25f * (sp[s0] + sp[s0 + 1] + sp[s1] + sp[s1 + 1]);
							cellS[j * w + i] = 0.25f * (ss[s0] + ss[s0 + 1] + ss[s1] + ss[s1 + 1]);
						}
						slow(w);
					}
				}
				// a big body keeps its raster for the next step
				if (!kept && settings.keepRasters && w * hgt >= kStampMinCells) {
					Body::Stamp& st = b.stamps[plane];
					st.shapeVer = shapeVer;
					st.zs = zs;
					st.headMax = settings.headMax;
					st.depthMax = settings.depthMax;
					st.radius = std::max(16.0f, 0.5f * std::max({ x1 - x0, y1 - y0, z1 - z0 }));
					st.mats = mats;
					st.x0 = x0; st.y0 = y0; st.x1 = x1; st.y1 = y1; st.z0 = z0; st.z1 = z1;
					st.cx0 = cx0; st.cy0 = cy0; st.sw = sw; st.shh = shh;
					st.subP.swap(subP);
					st.subS.swap(subS);
				}
				// the drawn dip stays a cell inside the waterline, where the body hides it
				erode(cellP, cellE, w, hgt);
				// (slowish ones count too, towards the shape of a cluster they move with)
				const bool froths = settings.foam > 0 && motion.speed > kFoamSpeed * 0.5f;
				const bool joins = froths || motion.vx * motion.vx + motion.vy * motion.vy > kMergeSlow * kMergeSlow;
				if (joins) cellR = cellP;
				blur(cellS, w, hgt);
				blur(cellP, w, hgt);
				if (joins) addHull(motion, froths, plane, cx0, cy0, w, hgt);
				pushCells(b, plane, cx0, cy0, w, hgt, followS);
			}
		}
		if (!b.present) b.stamps.clear();
		// cells the body has left: what pierced them is gone at once (the water rushes in),
		// what was under water fades with its high-pass. A body that is gone altogether
		// (removed, out of reach) lets go over kFadeTau rather than leaving a hole at once.
		for (auto it = b.slow.begin(); it != b.slow.end();) {
			Block& block = it->second;
			for (int k = 0; k < kN * kN; ++k) {
				Slow& s = block.cell[k];
				if (s.stamp == 0 || s.stamp == stamp) continue;
				s.s -= s.s * followS;
				s.p -= s.p * fade;
				s.e -= s.e * fade;
				addHeadAt(block.tile, k, s.p - s.s, s.e - s.p);
				if (std::fabs(s.s) < 1e-4f && std::fabs(s.p) < 1e-4f && std::fabs(s.e) < 1e-4f) {
					s = Slow {};
					--block.live;
				}
			}
			it = block.live == 0 ? b.slow.erase(it) : std::next(it);
		}
	}

	// The push of the cells a body is over, from cellP, cellS and cellE (w x hgt of them
	// from (cx0, cy0)).
	void pushCells(Body& b, int plane, int cx0, int cy0, int w, int hgt, float followS) {
		const float k = settings.strength;
		for (int gy = floorDiv(cy0, kN); gy <= floorDiv(cy0 + hgt - 1, kN); ++gy)
			for (int gx = floorDiv(cx0, kN); gx <= floorDiv(cx0 + w - 1, kN); ++gx) {
				const int64_t key = key3(plane, gx, gy);
				auto water = tileAt.find(key);
				if (water == tileAt.end()) continue;
				auto found = b.slow.find(key);
				Block* block = found == b.slow.end() ? nullptr : &found->second;
				// this tile's part of the grid
				const int x0 = std::max(0, cx0 - gx * kN), x1 = std::min(kN, cx0 + w - gx * kN);
				const int y0 = std::max(0, cy0 - gy * kN), y1 = std::min(kN, cy0 + hgt - gy * kN);
				for (int y = y0; y < y1; ++y)
					for (int x = x0; x < x1; ++x) {
						const size_t c = static_cast<size_t>(gy * kN + y - cy0) * w + (gx * kN + x - cx0);
						const float p = cellP[c] * k, d = cellS[c] * k, e = cellE[c] * k;
						const bool pushes = p > 0.0f || d > 0.0f;
						if (!block) {
							if (!pushes) continue;
							block = &b.slow[key];
							block->tile = water->second;
						}
						Slow& s = block->cell[y * kN + x];
						if (s.stamp == 0) {
							if (!pushes) continue;
							++block->live;
						}
						s.s += (d - s.s) * followS;
						s.p = p;
						s.e = e;
						s.stamp = stamp;
						addHeadAt(block->tile, y * kN + x, p + (d - s.s), e - p);
					}
			}
	}

	// Per sample: the vertical extent of one convex part, then its submerged head. Each
	// triangle is filled a row at a time, from the run of samples its three edges leave of it,
	// and only the part's own box is gone over: a large body costs what it covers.
	void rasterisePart(const float* v, size_t nv, float zs, int cx0, int cy0, int sw, int shh) {
		// sample (i, j) sits at ((cx0 + 0.5 i - 0.25) kCell, (cy0 + 0.5 j - 0.25) kCell)
		const float ox = (cx0 - 0.25f) * kCell, oy = (cy0 - 0.25f) * kCell;
		float x0 = 1e30f, y0 = 1e30f, z0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
		for (size_t k = 0; k < nv; ++k) {
			x0 = std::min(x0, v[3 * k]); x1 = std::max(x1, v[3 * k]);
			y0 = std::min(y0, v[3 * k + 1]); y1 = std::max(y1, v[3 * k + 1]);
			z0 = std::min(z0, v[3 * k + 2]);
		}
		if (z0 >= zs) return;  // all of it out of the water
		const int iLo = std::max(0, static_cast<int>(std::ceil((x0 - ox) / kSub)));
		const int iHi = std::min(sw - 1, static_cast<int>(std::floor((x1 - ox) / kSub)));
		const int jLo = std::max(0, static_cast<int>(std::ceil((y0 - oy) / kSub)));
		const int jHi = std::min(shh - 1, static_cast<int>(std::floor((y1 - oy) / kSub)));
		if (iLo > iHi || jLo > jHi) return;
		for (int j = jLo; j <= jHi; ++j) {
			const size_t row = static_cast<size_t>(j) * sw;
			std::fill(zlo.begin() + row + iLo, zlo.begin() + row + iHi + 1, 1e30f);
			std::fill(zhi.begin() + row + iLo, zhi.begin() + row + iHi + 1, -1e30f);
		}
		for (size_t t = 0; t + 2 < nv; t += 3) {
			const float* a = v + t * 3;
			const float* b = a + 3;
			const float* c = b + 3;
			float area = (b[0] - a[0]) * (c[1] - a[1]) - (c[0] - a[0]) * (b[1] - a[1]);
			if (std::fabs(area) < 1e-4f) continue;  // edge-on from above
			float inv = 1.0f / area;
			int i0 = std::max(0, static_cast<int>(std::ceil((std::min({ a[0], b[0], c[0] }) - ox) / kSub)));
			int i1 = std::min(sw - 1, static_cast<int>(std::floor((std::max({ a[0], b[0], c[0] }) - ox) / kSub)));
			int j0 = std::max(0, static_cast<int>(std::ceil((std::min({ a[1], b[1], c[1] }) - oy) / kSub)));
			int j1 = std::min(shh - 1, static_cast<int>(std::floor((std::max({ a[1], b[1], c[1] }) - oy) / kSub)));
			if (i0 > i1) continue;
			// how the corners' weights change from a sample to the next
			const float da = (b[1] - c[1]) * inv * kSub, db = (c[1] - a[1]) * inv * kSub, dc = -da - db;
			const float left = ox + i0 * kSub;
			for (int j = j0; j <= j1; ++j) {
				const float py = oy + j * kSub;
				const float ra = ((b[0] - left) * (c[1] - py) - (c[0] - left) * (b[1] - py)) * inv;
				const float rb = ((c[0] - left) * (a[1] - py) - (a[0] - left) * (c[1] - py)) * inv;
				// the samples from i0 on, first to last, that may be inside (with room for
				// rounding: each is still tested itself)
				float first = 0.0f, last = static_cast<float>(i1 - i0);
				auto clip = [&](float w, float d) {
					if (d > 1e-9f) first = std::max(first, (-1e-3f - w) / d);
					else if (d < -1e-9f) last = std::min(last, (-1e-3f - w) / d);
					else if (w < -1e-3f) last = -2.0f;
				};
				clip(ra, da);
				clip(rb, db);
				clip(1.0f - ra - rb, dc);
				if (!(first <= last + 2.0f)) continue;
				const int from = i0 + std::max(0, static_cast<int>(std::min(first, 1e6f)) - 1);
				const int to = std::min(i1, i0 + static_cast<int>(std::max(last, -2.0f)) + 2);
				for (int i = from; i <= to; ++i) {
					float px = ox + i * kSub;
					float wa = ((b[0] - px) * (c[1] - py) - (c[0] - px) * (b[1] - py)) * inv;
					float wb = ((c[0] - px) * (a[1] - py) - (a[0] - px) * (c[1] - py)) * inv;
					float wc = 1.0f - wa - wb;
					if (wa < -1e-5f || wb < -1e-5f || wc < -1e-5f) continue;
					float z = wa * a[2] + wb * b[2] + wc * c[2];
					size_t k = static_cast<size_t>(j) * sw + i;
					zlo[k] = std::min(zlo[k], z);
					zhi[k] = std::max(zhi[k], z);
				}
			}
		}
		const float lo = zs - settings.depthMax;
		for (int j = jLo; j <= jHi; ++j)
			for (int i = iLo; i <= iHi; ++i) {
				size_t k = static_cast<size_t>(j) * sw + i;
				if (zhi[k] < zlo[k]) continue;
				float s = std::min(zhi[k], zs) - std::max(zlo[k], lo);
				if (s <= 0.0f) continue;
				float hd = std::min(s, settings.headMax);
				if (zhi[k] >= zs) {
					subP[k] = std::max(subP[k], hd);
				} else {
					subS[k] = std::max(subS[k], hd * std::exp(-(zs - zhi[k]) / kDeepFade));
				}
			}
	}

	void blur(std::vector<float>& cell, int w, int hgt) {
		tmp.assign(cell.size(), 0.0f);
		for (int j = 0; j < hgt; ++j)
			for (int i = 0; i < w; ++i) {
				float c = cell[j * w + i] * 2.0f;
				if (i > 0) c += cell[j * w + i - 1];
				if (i + 1 < w) c += cell[j * w + i + 1];
				tmp[j * w + i] = c * 0.25f;
			}
		for (int j = 0; j < hgt; ++j)
			for (int i = 0; i < w; ++i) {
				float c = tmp[j * w + i] * 2.0f;
				if (j > 0) c += tmp[(j - 1) * w + i];
				if (j + 1 < hgt) c += tmp[(j + 1) * w + i];
				cell[j * w + i] = c * 0.25f;
			}
	}

	// Smallest value of each cell's 3 x 3 neighbourhood (the grid's border is outside).
	static void erode(const std::vector<float>& in, std::vector<float>& out, int w, int hgt) {
		out.assign(in.size(), 0.0f);
		for (int j = 1; j + 1 < hgt; ++j)
			for (int i = 1; i + 1 < w; ++i) {
				float m = in[j * w + i];
				for (int dj = -1; dj <= 1; ++dj)
					for (int di = -1; di <= 1; ++di) m = std::min(m, in[(j + dj) * w + i + di]);
				out[j * w + i] = m;
			}
	}

	// ------------------------------------------------------------ the step

	// An impulse is a pressure on the surface for one step (a head of kImpulseHead per unit
	// of depth): the kernel turns it into a push down in the middle and up around it, with no
	// net flow, so the crater refills from its rim instead of leaving the area sunk.
	void applyImpulses() {
		for (const Impulse& im : impulses) {
			if (im.plane < 0 || im.plane >= static_cast<int>(planeZ.size())) continue;
			float sigma = std::max(im.radius, kCell * 0.5f);
			float reach = 2.5f * sigma;
			int cx0 = static_cast<int>(std::ceil((im.x - reach) / kCell)), cx1 = static_cast<int>(std::floor((im.x + reach) / kCell));
			int cy0 = static_cast<int>(std::ceil((im.y - reach) / kCell)), cy1 = static_cast<int>(std::floor((im.y + reach) / kCell));
			for (int cy = cy0; cy <= cy1; ++cy)
				for (int cx = cx0; cx <= cx1; ++cx) {
					float dx = cx * kCell - im.x, dy = cy * kCell - im.y;
					float d2 = dx * dx + dy * dy;
					if (d2 > reach * reach) continue;
					int lx, ly;
					int t = tileOf(im.plane, cx, cy, lx, ly);
					if (t < 0 || !tiles[t].water[ly * kN + lx]) continue;
					Slot* S = activate(t);
					if (!S) continue;
					S->head[ly * kN + lx] += im.depth * kImpulseHead * std::exp(-d2 / (2.0f * sigma * sigma));
					S->hasHead = true;
				}
		}
		impulses.clear();
	}

	// A patch breaks up into flecks that are thrown outwards.
	void applyPatches() {
		for (const Patch& f : patches) {
			if (settings.foam <= 0 || f.plane < 0 || f.plane >= static_cast<int>(planeZ.size())) continue;
			const float radius = std::max(f.radius, 3.0f);
			const float amount = f.amount * settings.foam;
			if (amount < kFoamMin) continue;
			const int count = std::clamp(static_cast<int>(radius * radius / 15.0f * std::min(settings.foam, 2.0f)), 3, 90);
			for (int q = 0; q < count; ++q) {
				const float a = rnd(0.0f, 6.2831853f), d = std::sqrt(rnd()), cx = std::cos(a), cy = std::sin(a);
				const float out = radius * d * rnd(0.4f, 1.8f);
				shed(f.plane, f.x + cx * d * radius * 0.7f, f.y + cy * d * radius * 0.7f, cx * out, cy * out,
				     amount * rnd(0.55f, 1.05f), rnd(3.5f, 6.0f), rnd(0.35f, 1.5f));
			}
		}
		patches.clear();
	}

	void gather(const Tile& T, Scratch& w) const {
		float* const pad = w.pad;
		float* const vpad = w.vpad;
		std::memset(pad, 0, sizeof w.pad);
		std::memset(vpad, 0, sizeof w.vpad);
		for (int dy = -1; dy <= 1; ++dy)
			for (int dx = -1; dx <= 1; ++dx) {
				int nt = T.nb[(dy + 1) * 3 + dx + 1];
				if (nt < 0) continue;
				const Slot* S = slotOf(nt);
				if (!S) continue;
				int x0 = std::max(0, kR + dx * kN), x1 = std::min(kPad, kR + dx * kN + kN);
				int y0 = std::max(0, kR + dy * kN), y1 = std::min(kPad, kR + dy * kN + kN);
				const int shift = kR + dx * kN;  // pad column = tile column + shift
				for (int yp = y0; yp < y1; ++yp) {
					int yt = yp - kR - dy * kN;
					const float* hr = S->h + yt * kN;
					const float* qr = S->hp + yt * kN;
					const float* dr = S->head + yt * kN;
					float* pr = pad + yp * kPad;
					float* vr = vpad + yp * kPad;
					if (S->hasHead)
						for (int xp = x0; xp < x1; ++xp) pr[xp] = hr[xp - shift] + dr[xp - shift];
					else
						for (int xp = x0; xp < x1; ++xp) pr[xp] = hr[xp - shift];
					for (int xp = x0; xp < x1; ++xp) vr[xp] = hr[xp - shift] - qr[xp - shift];
				}
			}
		for (const auto& g : T.ghosts) {
			pad[g.first] = pad[g.second];
			vpad[g.first] = vpad[g.second];
		}
	}

	void convolve(const Scratch& w, float* vd) const {
		const float* const pad = w.pad;
		if (kAvx2) {
			convolveAvx2(pad, kernel.data(), kernel.size(), vd);
			return;
		}
		for (int y = 0; y < kN; ++y) {
			__m128 a0 = _mm_setzero_ps(), a1 = _mm_setzero_ps(), a2 = _mm_setzero_ps(), a3 = _mm_setzero_ps();
			for (const Offset& o : kernel) {
				const float* s = pad + (y + kR + o.dy) * kPad + kR + o.dx;
				__m128 q = _mm_set1_ps(o.w);
				a0 = _mm_add_ps(a0, _mm_mul_ps(q, _mm_loadu_ps(s)));
				a1 = _mm_add_ps(a1, _mm_mul_ps(q, _mm_loadu_ps(s + 4)));
				a2 = _mm_add_ps(a2, _mm_mul_ps(q, _mm_loadu_ps(s + 8)));
				a3 = _mm_add_ps(a3, _mm_mul_ps(q, _mm_loadu_ps(s + 12)));
			}
			_mm_store_ps(vd + y * kN, a0);
			_mm_store_ps(vd + y * kN + 4, a1);
			_mm_store_ps(vd + y * kN + 8, a2);
			_mm_store_ps(vd + y * kN + 12, a3);
		}
	}

	// Linear waves can grow steeper than real water allows (a blunt body at the wrong speed
	// keeps feeding its own wake). Where the free surface (h + head) is steeper than
	// kBreakSlope, the Stokes limit, its vertical motion is damped: the energy a breaking
	// crest loses (white-capping). Damping only takes energy out, so it stays stable. The
	// slope comes from a 3 x 3 (Sobel) stencil and the damping is blurred over 3 x 3: a
	// damping that switches on and off from one cell to the next, measured with central
	// differences (blind to them), feeds waves two cells long that line a wake like stitches.
	static void breaking(const Scratch& w, float* brk) {
		const float* const pad = w.pad;
		constexpr int M = kN + 2;
		// a Sobel slope is at most 0.354 times the largest |value| it reads: tiles whose
		// waves are lower than that cannot break
		float top = 0;
		for (int y = -2; y < kN + 2; ++y) {
			const float* c = pad + (y + kR) * kPad + kR - 2;
			for (int x = 0; x < kN + 4; ++x) top = std::max(top, std::fabs(c[x]));
		}
		if (top * 0.354f <= kBreakSlope) {
			std::memset(brk, 0, sizeof(float) * kN * kN);
			return;
		}
		float raw[M * M];
		for (int y = -1; y <= kN; ++y)
			for (int x = -1; x <= kN; ++x) {
				const float* c = pad + (y + kR) * kPad + x + kR;
				float gx = (2.0f * (c[1] - c[-1]) + (c[1 + kPad] - c[-1 + kPad]) + (c[1 - kPad] - c[-1 - kPad])) * (0.125f / kCell);
				float gy = (2.0f * (c[kPad] - c[-kPad]) + (c[kPad + 1] - c[-kPad + 1]) + (c[kPad - 1] - c[-kPad - 1])) * (0.125f / kCell);
				float s2 = gx * gx + gy * gy;
				raw[(y + 1) * M + x + 1] = s2 > kBreakSlope * kBreakSlope
				                               ? std::min(1.0f, (std::sqrt(s2) - kBreakSlope) / kBreakSlope) * kBreakRate
				                               : 0.0f;
			}
		for (int y = 0; y < kN; ++y)
			for (int x = 0; x < kN; ++x) {
				const float* r = raw + (y + 1) * M + x + 1;
				brk[y * kN + x] = (4.0f * r[0] + 2.0f * (r[1] + r[-1] + r[M] + r[-M]) + r[M + 1] + r[M - 1] + r[-M + 1] + r[-M - 1]) *
				                  (1.0f / 16.0f);
			}
	}

	// Viscosity on the surface velocity: its discrete Laplacian, so the damping rate grows with
	// k^2 and the grid's shortest waves (noise from sharp shapes) die within a few steps while
	// long waves keep travelling.
	static void viscosity(const Scratch& w, float* visc) {
		const float* const vpad = w.vpad;
		for (int y = 0; y < kN; ++y)
			for (int x = 0; x < kN; ++x) {
				const float* c = vpad + (y + kR) * kPad + x + kR;
				visc[y * kN + x] = 0.25f * (c[1] + c[-1] + c[kPad] + c[-kPad]) - c[0];
			}
	}

	void step(double t) {
		const float dt = static_cast<float>(kStep);
		++stamp;
		for (int tile : active) {
			Slot& S = *slots[tiles[tile].slot];
			if (S.hasHead) {
				std::memset(S.head, 0, sizeof S.head);
				std::memset(S.dip, 0, sizeof S.dip);
				S.hasHead = false;
			}
		}
		for (int tile : wake) activate(tile);
		wake.clear();
		for (auto it = bodies.begin(); it != bodies.end();) {
			bodyHeads(it->second, t, dt);
			it = (!it->second.present && it->second.slow.empty()) ? bodies.erase(it) : std::next(it);
		}
		joinHulls();
		applyImpulses();
		applyPatches();

		// iWave, d2h/dt2 + a dh/dt = -(g K + kSpring) (h + head), with the damping on the
		// velocity only: h' = h + (h - h_prev - dt^2 (g K + kSpring) (h + head)) / (1 + a dt),
		// plus viscosity and breaking, which damp the velocity too. (Tessendorf's paper has
		// (2 - a dt) / (1 + a dt) for the factor of h, which also pulls the height itself back to
		// rest: a stiff spring, waves up to 70 % too fast, and bodies that never settle.)
		// g K + kSpring together are fitted to g |k|: the kernel, a few cells wide, cannot
		// carry the longest waves alone, and the spring gives them what it lacks. Acting on
		// the free surface h + head, the spring also keeps the rest state exact (h = -head
		// under a floating body) and lets the water a body displaces go, as into the whole
		// pool, instead of spreading it as a swell over every tile.
		// (each tile reads its neighbours' surface and writes only its own results, and no
		// surface changes until all have: so any thread may take any tile)
		share(static_cast<int>(active.size()), 8, [this](int first, int last, int worker) {
			Scratch& w = scratch[worker];
			for (int i = first; i < last; ++i) {
				const Tile& T = tiles[active[i]];
				gather(T, w);
				Slot& S = *slots[T.slot];
				convolve(w, S.vd);
				breaking(w, S.brk);
				viscosity(w, S.visc);
			}
		});
		const float c2 = 1.0f / (1.0f + settings.damping * dt);
		const float cg = kGravity * dt * dt * c2, cs = kSpring * dt * dt * c2;
		const float frothKeep = std::exp(-dt);
		const float foamBreak = kFoamBreak * dt * std::max(settings.foam, 0.0f);
		// each tile's surface moves on, from its own numbers
		share(static_cast<int>(active.size()), 32, [&](int first, int last, int) {
		for (int ai = first; ai < last; ++ai) {
			const Tile& T = tiles[active[ai]];
			Slot& S = *slots[T.slot];
			float amp = 0, shown = 0, rate = 0;
			float edge[9] = {};
			for (int y = 0; y < kN; ++y) {
				S.caps[y] = 0;
				int ey = y < kR ? 0 : (y >= kN - kR ? 2 : 1);
				for (int x = 0; x < kN; ++x) {
					int k = y * kN + x;
					float v = S.h[k] - S.hp[k];
					float hn = (S.h[k] + c2 * (v * (1.0f - S.brk[k]) + kViscosity * S.visc[k]) - cg * S.vd[k] - cs * (S.h[k] + S.head[k])) * T.water[k];
					float a = std::fabs(hn);
					rate = std::max(rate, std::fabs(hn - S.h[k]));
					S.hp[k] = S.h[k];
					S.h[k] = hn;
					amp = std::max(amp, a);
					shown = std::max(shown, std::fabs(hn - S.dip[k]));
					const float breaks = std::max(0.0f, S.brk[k] * (1.0f / kBreakRate) - kFoamBreakMin);
					const float froth = (S.froth[k] * frothKeep + breaks * foamBreak) * T.water[k];
					S.froth[k] = froth;
					if (froth >= kFoamQuantum) {
						S.froth[k] = froth - kFoamQuantum;
						S.caps[y] |= static_cast<uint16_t>(1u << x);
					}
					int ex = x < kR ? 0 : (x >= kN - kR ? 2 : 1);
					if (ex != 1) edge[3 + ex] = std::max(edge[3 + ex], a);
					if (ey != 1) edge[ey * 3 + 1] = std::max(edge[ey * 3 + 1], a);
					if (ex != 1 && ey != 1) edge[ey * 3 + ex] = std::max(edge[ey * 3 + ex], a);
				}
			}
			S.amp = shown;
			std::copy(std::begin(edge), std::end(edge), S.edge);
			S.quiet = (amp < kQuietAmp && rate < kQuietRate && S.foamTop < kFoamMin && !S.hasHead) ? S.quiet + 1 : 0;
		}
		});
		// what touches other tiles, in their order on one thread
		whitecaps.clear();
		size_t keep = 0;
		for (size_t ai = 0; ai < active.size(); ++ai) {
			const int tile = active[ai];
			const Tile& T = tiles[tile];
			const Slot& S = *slots[T.slot];
			for (int y = 0; y < kN; ++y)
				if (S.caps[y])
					for (int x = 0; x < kN; ++x)
						if (S.caps[y] >> x & 1) whitecaps.push_back({ tile, y * kN + x });
			for (int n = 0; n < 9; ++n)
				if (n != 4 && S.edge[n] > kSpread && T.nb[n] >= 0 && tiles[T.nb[n]].slot < 0) wake.push_back(T.nb[n]);
			if (S.quiet > kQuietSteps) {
				release(tile);
				continue;
			}
			active[keep++] = tile;
		}
		active.resize(keep);
		for (const auto& at : whitecaps) {
			const Tile& T = tiles[at.first];
			const float x = (T.gx * kN + at.second % kN) * kCell, y = (T.gy * kN + at.second / kN) * kCell;
			shed(T.plane, x + rnd(-2.0f, 2.0f), y + rnd(-2.0f, 2.0f), rnd(-8.0f, 8.0f), rnd(-8.0f, 8.0f), rnd(0.45f, 0.85f),
			     rnd(3.5f, 5.5f), rnd(0.3f, 1.1f));
		}
		if (++foamWait >= kFoamEvery) {
			floatFoam(dt * foamWait);
			foamWait = 0;
		}
	}
};

Sim::Sim() : p_(std::make_unique<Impl>(settings)) {}
Sim::~Sim() = default;

void Sim::setSurface(const std::vector<float>& planeZ, const std::vector<TileDesc>& tiles) {
	Impl& I = *p_;
	clear();
	I.planeZ = planeZ;
	I.tiles.assign(tiles.size(), Impl::Tile {});
	I.tileAt.clear();
	for (size_t i = 0; i < tiles.size(); ++i) I.tileAt[key3(tiles[i].plane, tiles[i].gx, tiles[i].gy)] = static_cast<int>(i);
	for (size_t i = 0; i < tiles.size(); ++i) {
		Impl::Tile& t = I.tiles[i];
		t.plane = tiles[i].plane;
		t.gx = tiles[i].gx;
		t.gy = tiles[i].gy;
		for (int k = 0; k < kN * kN; ++k) t.water[k] = (k < static_cast<int>(tiles[i].water.size()) && tiles[i].water[k]) ? 1.0f : 0.0f;
		for (int dy = -1; dy <= 1; ++dy)
			for (int dx = -1; dx <= 1; ++dx) {
				auto it = I.tileAt.find(key3(t.plane, t.gx + dx, t.gy + dy));
				t.nb[(dy + 1) * 3 + dx + 1] = it == I.tileAt.end() ? -1 : it->second;
			}
	}
	I.buildGhosts();
}

void Sim::setShape(int key, const std::vector<std::vector<float>>& parts) {
	++p_->shapeVer;
	std::vector<Impl::Part>& dst = p_->shapes[key];
	dst.clear();
	for (const std::vector<float>& v : parts) dst.push_back({ v });
}

void Sim::setBodies(double time, std::vector<BodyInput> bodies) {
	Impl& I = *p_;
	for (auto& kv : I.bodies) kv.second.present = false;
	for (BodyInput& in : bodies) {
		Impl::Body& b = I.bodies[in.id];
		if (b.shape != in.shape) {
			b.shape = in.shape;
			b.samples.clear();
		}
		if (!b.samples.empty() && time <= b.samples.back().t) b.samples.back() = { time, std::move(in.parts) };
		else b.samples.push_back({ time, std::move(in.parts) });
		while (b.samples.size() > static_cast<size_t>(kHistory)) b.samples.pop_front();
		b.present = true;
	}
}

void Sim::addImpulse(int plane, float x, float y, float depth, float radius) {
	p_->impulses.push_back({ plane, x, y, depth, radius });
}

void Sim::addFoam(int plane, float x, float y, float radius, float amount) {
	p_->patches.push_back({ plane, x, y, radius, amount });
}

void Sim::clear() {
	Impl& I = *p_;
	for (int tile : I.active) I.release(tile);
	I.active.clear();
	I.wake.clear();
	I.bodies.clear();
	I.impulses.clear();
	I.patches.clear();
	I.flecks.clear();
	I.hullCount = 0;
	I.foamWait = 0;
	I.simTime = -1;
}

void Sim::advance(double now) {
	Impl& I = *p_;
	I.stats.steps = 0;
	if (I.tiles.empty()) return;
	LARGE_INTEGER f, t0, t1;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&t0);
	double target = now - kStep;  // a step behind: body samples are interpolated, not extrapolated
	if (I.simTime < 0 || target - I.simTime > 0.5 || target < I.simTime - 1.0) I.simTime = target - kStep;
	int n = 0;
	while (I.simTime + kStep <= target && n < kMaxSteps) {
		I.simTime += kStep;
		I.step(I.simTime);
		++n;
	}
	if (I.simTime + kStep <= target) I.simTime = target;  // fell behind: skip ahead
	QueryPerformanceCounter(&t1);
	I.stats.steps = n;
	I.stats.ms = (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart;
	I.stats.tiles = static_cast<int>(I.active.size());
	int b = 0;
	for (const auto& kv : I.bodies) b += kv.second.present ? 1 : 0;
	I.stats.bodies = b;
}

bool Sim::simulated(int tile) const { return tile >= 0 && tile < static_cast<int>(p_->tiles.size()) && p_->tiles[tile].slot >= 0; }

float Sim::amplitude(int tile) const {
	const Impl::Slot* S = simulated(tile) ? p_->slotOf(tile) : nullptr;
	return S ? S->amp : 0.0f;
}

float Sim::foam(int tile) const {
	const Impl::Slot* S = simulated(tile) ? p_->slotOf(tile) : nullptr;
	return S ? S->foamTop : 0.0f;
}

void Sim::simulatedTiles(std::vector<int>& out) const { out = p_->active; }

void Sim::sampleNodes(int tile, int n, float* h, float* sx, float* sy, float* foam) const {
	const Impl& I = *p_;
	int st = kN / n;
	const float inv = 1.0f / (2.0f * kCell);
	size_t k = 0;
	for (int j = 0; j <= n; ++j)
		for (int i = 0; i <= n; ++i, ++k) {
			int cx = i * st, cy = j * st;
			h[k] = I.displayAt(tile, cx, cy);
			sx[k] = (I.displayAt(tile, cx + 1, cy) - I.displayAt(tile, cx - 1, cy)) * inv;
			sy[k] = (I.displayAt(tile, cx, cy + 1) - I.displayAt(tile, cx, cy - 1)) * inv;
			// (lightly blurred: single cells would show as the grid's squares)
			foam[k] = 0.125f * (4.0f * I.foamAt(tile, cx, cy) + I.foamAt(tile, cx + 1, cy) + I.foamAt(tile, cx - 1, cy) +
			                    I.foamAt(tile, cx, cy + 1) + I.foamAt(tile, cx, cy - 1));
		}
}

void Sim::probe(int tile, float x, float y, float& h, float& rate, float& sx, float& sy) const {
	const Impl& I = *p_;
	const float fx = std::clamp(x / kCell, 0.0f, float(kN)), fy = std::clamp(y / kCell, 0.0f, float(kN));
	const int cx = std::min(static_cast<int>(fx), kN - 1), cy = std::min(static_cast<int>(fy), kN - 1);
	const float u = fx - cx, v = fy - cy;
	h = rate = sx = sy = 0;
	for (int j = 0; j < 2; ++j)
		for (int i = 0; i < 2; ++i) {
			const float w = (i ? u : 1 - u) * (j ? v : 1 - v);
			const int X = cx + i, Y = cy + j;
			int k = 0;
			if (const auto* S = I.nodeAt(tile, X, Y, k)) {
				h += w * (S->h[k] - S->dip[k]);
				rate += w * (S->h[k] - S->hp[k]) / static_cast<float>(kStep);
			}
			sx += w * (I.displayAt(tile, X + 1, Y) - I.displayAt(tile, X - 1, Y)) / (2 * kCell);
			sy += w * (I.displayAt(tile, X, Y + 1) - I.displayAt(tile, X, Y - 1)) / (2 * kCell);
		}
}

Stats Sim::stats() const { return p_->stats; }

}  // namespace wave
