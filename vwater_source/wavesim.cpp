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
#include <chrono>
#include <cmath>
#include <cstdio>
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
constexpr long long kParCells = 20000;  // a body footprint of this many cells is made and pushed on the pool's threads
constexpr int kSleepSteps = 30;        // a tile under a body, changing less than kQuietRate a step, with that body's push the same, for this many steps...
constexpr float kSleepRate = 0.05f;   // (a tile changing less than this a step, with its push as steady, is at rest, to what can be seen)
constexpr float kSleepStep = 0.004f;   // (the same: no more than this from one step's push to the next)
constexpr float kSleepDrift = 0.05f;   // ...sleeps, until the push is this far from what it was when it fell asleep
constexpr float kSpread = 0.008f;      // waves this high near a side wake the tile beyond it
constexpr float kSub = kCell * 0.5f;   // bodies are rasterised at 2 x 2 samples a cell
constexpr float kDeepFade = 16.0f;     // a part wholly under water pushes less: exp(-depth / this)
constexpr int kStampMinCells = 16384;  // footprints of at least this many cells keep their raster between steps
constexpr float kStampZ = 0.25f;       // units: a kept raster is used while the body's height stays this close
constexpr float kStampSlip = 0.4f;     // units: ...and its turning moves no point of it more than this
constexpr int kReplayMinCells = 30000;  // a footprint of this many cells (4 units) or more is put down again, when it hardly moves
constexpr int kReplayMax = 5;           // ...for this many steps at most, after the one it was made in
constexpr float kReplayMove = 0.3f;     // ...while it has moved less than this (units), and turned less than this over its radius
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
constexpr size_t kMaxFlecks = 60000;   // shed between two foam updates, at most
constexpr float kFoamWidest = 14.0f;   // units of radius a fleck spreads to at most (a ship's wash: more)
constexpr float kWashSize = 160.0f;    // units: bodies this long or less leave no wash...
constexpr float kWashMax = 3.5f;       // ...it grows with their size to this many times
constexpr float kWashRate = 3.0f;      // flecks a second from each cell of the stern, per size above one
constexpr float kWashSpread = 10.0f;   // units/s a wash fleck wanders off by, and a bit more at speed
constexpr float kWashArms = 0.12f;     // share of the throw sideways that a big body's arms go on with
constexpr float kWashWidest = 36.0f;   // units of radius a wash fleck spreads to at most
constexpr float kFoamCap = 2.5f;       // thickness: past 1 it is all white, but what it spreads thin from stays foam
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
		// Under a body that holds still the surface is at rest too: asleep, such a tile is not
		// stepped, until its push moves or waves come at it from a side.
		float stir = 0;  // how far its surface moved last step, at most
		bool sleep = false, hadHead = false, headMoved = false;
		int still = 0;
		alignas(16) float headPrev[kN * kN];  // the push (head, dip) it had the step before, or as it fell asleep
		alignas(16) float dipPrev[kN * kN];
		float amp = 0;                   // largest drawn |h - dip|
		float foam[kN * kN];             // what is drawn, 0 to 1: the foam over each cell
		float fu[kN * kN], fv[kN * kN];  // the foam's velocity, units/s
		float fdx[kN * kN], fdy[kN * kN];  // ...the drift it settles to
		float frate[kN * kN];            // how fast it thins, per second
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
		// ...and one that hardly moves puts the same push down a few steps over: what it added
		// to each tile (head, dip), as it was made for the poses below.
		struct Replay {
			bool valid = false;
			int age = 0;                 // steps it has been put down again
			float sig = 0;               // the settings it was made under
			float radius = 1;
			std::vector<Mat34> mats;
			std::vector<int> tile;       // the tiles, and per tile 2 kN kN numbers: head, then dip
			std::vector<float> data;
		};
		Replay replay;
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
		float widest;                    // the radius it spreads to at most
	};
	std::vector<Fleck> flecks;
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
		std::memset(S.headPrev, 0, sizeof S.headPrev);
		std::memset(S.dipPrev, 0, sizeof S.dipPrev);
		S.sleep = S.hadHead = S.headMoved = false;
		S.still = 0;
		std::memset(S.foam, 0, sizeof S.foam);
		std::memset(S.fu, 0, sizeof S.fu);
		std::memset(S.fv, 0, sizeof S.fv);
		std::memset(S.fdx, 0, sizeof S.fdx);
		std::memset(S.fdy, 0, sizeof S.fdy);
		std::memset(S.frate, 0, sizeof S.frate);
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
	void shed(int plane, float x, float y, float u, float v, float amount, float radius, float life, float spread = kFoamDrift,
	          float widest = kFoamWidest, float dirx = 0.0f, float diry = 0.0f) {
		const float gx = x / kCell, gy = y / kCell;
		int lx, ly;
		int t = tileOf(plane, static_cast<int>(std::floor(gx + 0.5f)), static_cast<int>(std::floor(gy + 0.5f)), lx, ly);
		if (t < 0 || !tiles[t].water[ly * kN + lx]) return;
		// (given a way to go: that way, give or take; else none, for wandering cancels out in a field)
		float a = 0, d = 0;
		if (dirx != 0.0f || diry != 0.0f) {
			a = std::atan2(diry, dirx) + rnd(-0.35f, 0.35f);
			d = rnd(0.6f, 1.0f) * spread;
		}
		const Fleck f = { gx, gy, u, v, std::cos(a) * d, std::sin(a) * d, std::min(amount, 1.0f), radius, 0.0f, 0.0f,
		                  1.0f / std::max(life, 0.05f), t, widest };
		if (flecks.size() < kMaxFlecks) flecks.push_back(f);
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

	// Foam is a field: a thickness in every cell (foam), carried by its own velocity (fu, fv),
	// which settles to a drift (fdx, fdy), and fading at a rate (frate). It is moved on by
	// dt: each cell's foam goes where it is carried, split between the four cells it lands
	// among, and what the water's swirls and slopes do to it is what shapes the wake into
	// streaks and curls. Flecks shed since last time are then put down. Foam is slow, so
	// this is not done every step.
	static constexpr int kCh = 6;        // foam, then velocity (2), drift (2) and fade rate, each times the foam
	std::vector<float> foamAcc;          // per slot, kCh * kN * kN: foam arriving
	std::vector<int> hotSlots;
	std::vector<char> hotFlag;

	void floatFoam(float dt) {
		if (settings.foam <= 0) {
			flecks.clear();
			for (int tile : active) {
				Slot& S = *slots[tiles[tile].slot];
				std::memset(S.foam, 0, sizeof S.foam);
				S.foamTop = 0;
			}
			return;
		}
		constexpr int kCells = kN * kN;
		// which tiles have foam, and which neighbours of theirs it reaches
		std::vector<int> src;
		for (int tile : active)
			if (slots[tiles[tile].slot]->foamTop >= kFoamMin * 0.5f) src.push_back(tile);
		for (int tile : src) {
			const Slot* S = slots[tiles[tile].slot].get();
			for (int n = 0; n < 9; ++n) {
				const int t = tiles[tile].nb[n];
				if (n == 4 || t < 0 || tiles[t].slot >= 0) continue;
				const int dx = n % 3 - 1, dy = n / 3 - 1;
				float edge = 0;  // (the foam on the side facing it)
				for (int i = 0; i < kN; ++i) {
					const int x = dx < 0 ? 0 : (dx > 0 ? kN - 1 : i), y = dy < 0 ? 0 : (dy > 0 ? kN - 1 : i);
					edge = std::max(edge, S->foam[y * kN + x]);
					if (dx != 0 && dy != 0) break;
				}
				if (edge >= kFoamMin) activate(t);
			}
		}
		hotSlots.clear();
		hotFlag.assign(slots.size(), 0);
		for (int tile : src) {
			hotSlots.push_back(tiles[tile].slot);
			hotFlag[tiles[tile].slot] = 1;
		}
		for (int tile : active) {
			const int s = tiles[tile].slot;
			if (hotFlag[s]) continue;
			// (only those foam can arrive on)
			bool closeBy = false;
			for (int n = 0; n < 9 && !closeBy; ++n) {
				const int t = tiles[tile].nb[n];
				closeBy = n != 4 && t >= 0 && tiles[t].slot >= 0 && slots[tiles[t].slot]->foamTop >= kFoamMin * 0.5f;
			}
			if (closeBy) {
				hotSlots.push_back(s);
				hotFlag[s] = 1;
			}
		}
		if (foamAcc.size() < slots.size() * kCh * kCells) foamAcc.resize(slots.size() * kCh * kCells);
		for (int s : hotSlots) std::fill_n(foamAcc.data() + static_cast<size_t>(s) * kCh * kCells, kCh * kCells, 0.0f);

		const float keepV = std::exp(-dt / kFoamDrag);
		const float per = dt / (2.0f * kCell);
		churn = std::fmod(churn + dt, 1000.0f);
		struct Swirl { float a, b, pa, pb, amp; };
		const Swirl swirls[3] = { { 0.047f, 0.053f, churn * 0.11f, -churn * 0.13f, 5.0f * kFoamEddy / 6.0f },
		                          { 0.11f, 0.097f, 1.7f + churn * 0.35f, 0.4f - churn * 0.29f, kFoamEddy },
		                          { 0.19f, 0.17f, 2.3f - churn * 0.21f, 1.1f + churn * 0.27f, kFoamGather } };
		auto accAt = [&](int slot, int ch, int k) -> float& { return foamAcc[(static_cast<size_t>(slot) * kCh + ch) * kCells + k]; };
		auto give = [&](int slot, int k, float m, float u, float v, float dx, float dy, float r) {
			accAt(slot, 0, k) += m;
			accAt(slot, 1, k) += m * u;
			accAt(slot, 2, k) += m * v;
			accAt(slot, 3, k) += m * dx;
			accAt(slot, 4, k) += m * dy;
			accAt(slot, 5, k) += m * r;
		};
		// A tile's foam goes to its own cells and its neighbours': tiles three apart (in x and y)
		// share none of them, so each ninth of the tiles can go on its own threads, in a fixed
		// order, and the water is the same on any number of threads.
		auto scatter = [&](int tile) {
			const Tile& T = tiles[tile];
			const Slot& S = *slots[T.slot];
			// (the swirls are products of a function of x and one of y: those once a column or a row)
			float sinX[3][kN], cosX[3][kN], sinY[3][kN], cosY[3][kN];
			for (int m = 0; m < 3; ++m)
				for (int i = 0; i < kN; ++i) {
					const float a = swirls[m].a * (T.gx * kN + i) * kCell + swirls[m].pa, b = swirls[m].b * (T.gy * kN + i) * kCell + swirls[m].pb;
					sinX[m][i] = std::sin(a); cosX[m][i] = std::cos(a);
					sinY[m][i] = std::sin(b); cosY[m][i] = std::cos(b);
				}
			for (int y = 0; y < kN; ++y)
				for (int x = 0; x < kN; ++x) {
					const int k = y * kN + x;
					const float d = S.foam[k];
					if (d < kFoamMin * 0.5f) continue;
					// pushed by the surface: off hulls and down the sides of waves
					auto surface = [&](int cx, int cy, float& head) {
						int kk = 0;
						const Slot* N = (cx >= 0 && cy >= 0 && cx < kN && cy < kN) ? &S : nodeAt(tile, cx, cy, kk);
						if (N == &S) kk = cy * kN + cx;
						head = N ? N->head[kk] : 0.0f;
						return N ? N->h[kk] + head : 0.0f;
					};
					float h0, h1, h2, h3;
					const float s0 = surface(x - 1, y, h0), s1 = surface(x + 1, y, h1);
					const float s2 = surface(x, y - 1, h2), s3 = surface(x, y + 1, h3);
					const float du = S.fdx[k], dv = S.fdy[k];
					float u = du + (S.fu[k] - du) * keepV - (kFoamSlide * (s1 - s0) + kFoamShove * (h1 - h0)) * per;
					float v = dv + (S.fv[k] - dv) * keepV - (kFoamSlide * (s3 - s2) + kFoamShove * (h3 - h2)) * per;
					u = std::clamp(u, -150.0f, 150.0f);
					v = std::clamp(v, -150.0f, 150.0f);
					// the water's swirls: a stream function's, so they stir the foam and never bunch it
					float flowX = 0, flowY = 0;
					for (int m = 0; m < 3; ++m) {
						flowX += swirls[m].amp * sinX[m][x] * cosY[m][y];
						flowY -= swirls[m].amp * (swirls[m].a / swirls[m].b) * cosX[m][x] * sinY[m][y];
					}
					// where it goes, a cell at most
					const float mx = std::clamp((u + flowX) * dt / kCell, -0.95f, 0.95f);
					const float my = std::clamp((v + flowY) * dt / kCell, -0.95f, 0.95f);
					const int ox = mx < 0 ? -1 : 0, oy = my < 0 ? -1 : 0;
					const float fx = mx - ox, fy = my - oy;
					const float w4[4] = { (1 - fx) * (1 - fy), fx * (1 - fy), (1 - fx) * fy, fx * fy };
					const float rate = S.frate[k];
					float stay = 0;
					for (int q = 0; q < 4; ++q) {
						const float m = d * w4[q];
						if (m <= 0) continue;
						const int cx = x + ox + (q & 1), cy = y + oy + (q >> 1);
						int dk = 0, dslot = T.slot;
						if (cx >= 0 && cy >= 0 && cx < kN && cy < kN) {
							dk = cy * kN + cx;
							if (!T.water[dk]) { stay += m; continue; }
						} else {
							const int t = wetAt(tile, cx, cy, dk);
							if (t < 0 || tiles[t].slot < 0) { stay += m; continue; }
							dslot = tiles[t].slot;
							if (!hotFlag[dslot]) { stay += m; continue; }
						}
						give(dslot, dk, m, u, v, du, dv, rate);
					}
					if (stay > 0) give(T.slot, k, stay, u * 0.5f, v * 0.5f, du, dv, rate);
				}
		};
#ifdef FOAMSERIAL
		if (true) {
#else
		if (src.size() < 48) {
#endif
			for (int tile : src) scatter(tile);
		} else {
			std::vector<int> ninth[9];
			for (int tile : src) ninth[((tiles[tile].gx % 3 + 3) % 3) * 3 + (tiles[tile].gy % 3 + 3) % 3].push_back(tile);
			for (const auto& group : ninth)
				share(static_cast<int>(group.size()), 4, [&](int first, int last, int) {
					for (int i = first; i < last; ++i) scatter(group[i]);
				});
		}
		// what arrived is now what is there; it fades
		share(static_cast<int>(hotSlots.size()), 16, [&](int first, int last, int) {
		for (int hi = first; hi < last; ++hi) {
			const int s = hotSlots[hi];
			Slot& S = *slots[s];
			const Tile& T = tiles[S.tile];
			for (int k = 0; k < kCells; ++k) {
				const float D = accAt(s, 0, k);
				float d = D - accAt(s, 5, k) / std::max(D, 1e-6f) * dt;
				d = std::min(d, kFoamCap);
				if (d < kFoamMin * 0.5f || !T.water[k]) {
					S.foam[k] = S.fu[k] = S.fv[k] = S.fdx[k] = S.fdy[k] = S.frate[k] = 0.0f;
					continue;
				}
				const float inv = 1.0f / D;
				S.foam[k] = d;
				S.fu[k] = accAt(s, 1, k) * inv;
				S.fv[k] = accAt(s, 2, k) * inv;
				S.fdx[k] = accAt(s, 3, k) * inv;
				S.fdy[k] = accAt(s, 4, k) * inv;
				S.frate[k] = accAt(s, 5, k) * inv;
			}
		}
		});

		// the flecks shed since: put down where they are
		const float life = std::max(settings.foamLife, 0.1f);
		for (const Fleck& f : flecks) {
			const float radius = std::min(f.widest, f.radius * (f.widest > kFoamWidest ? 1.5f : 1.25f));
			const float amount = f.amount;
			const float rate = amount / (std::max(1.0f / f.pace, 0.05f) * life);
			const Tile* T = &tiles[f.tile];
			const float px = f.x - T->gx * kN, py = f.y - T->gy * kN, rc = radius / kCell, inv = 1.0f / (rc * rc);
			const int x0 = static_cast<int>(std::ceil(px - rc)), x1 = static_cast<int>(std::floor(px + rc));
			const int y0 = static_cast<int>(std::ceil(py - rc)), y1 = static_cast<int>(std::floor(py + rc));
			for (int y = y0; y <= y1; ++y)
				for (int x = x0; x <= x1; ++x) {
					const float w = 1.0f - ((x - px) * (x - px) + (y - py) * (y - py)) * inv;
					const float c = amount * std::min(1.0f, w * 1.5f);
					if (c < kFoamMin * 0.5f) continue;
					int k = 0;
					const int t = wetAt(f.tile, x, y, k);
					if (t < 0) continue;
					Slot* S = activate(t);
					if (!S) continue;
					const float d0 = S->foam[k], m = c * (1.0f - d0 / kFoamCap);
					if (m <= 0.0f) continue;
					const float d1 = d0 + m;
					S->fu[k] = (S->fu[k] * d0 + f.u * m) / d1;
					S->fv[k] = (S->fv[k] * d0 + f.v * m) / d1;
					S->fdx[k] = (S->fdx[k] * d0 + f.du * m) / d1;
					S->fdy[k] = (S->fdy[k] * d0 + f.dv * m) / d1;
					S->frate[k] = (S->frate[k] * d0 + rate * m) / d1;
					S->foam[k] = d1;
				}
		}
		flecks.clear();
		share(static_cast<int>(active.size()), 64, [&](int first, int last, int) {
			for (int i = first; i < last; ++i) {
				Slot& S = *slots[tiles[active[i]].slot];
				S.foamTop = *std::max_element(S.foam, S.foam + kN * kN);
			}
		});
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
		return S ? std::min(S->foam[k], 1.0f) : 0.0f;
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
				// a big body's wake is wider and lasts longer (a ship's: many lengths)
				const float size = std::clamp(std::max(w, hgt) * kCell / kWashSize, 1.0f, kWashMax);
				// (whole flecks, and the fraction left over by chance)
				int count = static_cast<int>(often * cover * kFoamShed * (0.6f + std::max(facing, 0.0f)) + rnd());
				for (int q = 0; q < count; ++q) {
					// (most go out together, as the two arms of the wake; some lag behind them)
					const bool arm = rnd() < 0.6f;
					const float out = mo.speed * kFoamOut * (arm ? rnd(0.95f, 1.2f) : rnd(0.2f, 0.9f));
					const float on = 0.12f * std::max(facing, 0.0f), off = rnd(1.0f, 5.0f);
					// (a big body's arms go on spreading, as the two lines of a V, and last longer)
					const float keep = arm && size > 1.0f ? kWashArms * out : kFoamDrift * 1.6f;
					shed(plane, x + nx * off + rnd(-2.0f, 2.0f), y + ny * off + rnd(-2.0f, 2.0f), nx * out + mo.vx * on,
					     ny * out + mo.vy * on, thick * rnd(0.45f, 0.95f), rnd(3.5f, 7.0f),
					     (arm ? rnd(0.6f, 1.5f) : rnd(0.3f, 1.1f)) * (arm ? 1.0f + 0.5f * (size - 1.0f) : 1.0f), keep,
					     arm && size > 1.0f ? kWashWidest * 0.6f : kFoamWidest, nx, ny);
				}
				if (facing > -0.35f) continue;
				count = static_cast<int>(often * cover * kFoamChurn * -facing + rnd());
				for (int q = 0; q < count; ++q) {
					const float drag = rnd(0.1f, 0.5f), stir = mo.speed * 0.16f, off = rnd(1.0f, 10.0f);
					shed(plane, x + nx * off + rnd(-4.0f, 4.0f), y + ny * off + rnd(-4.0f, 4.0f),
					     mo.vx * drag + rnd(-stir, stir), mo.vy * drag + rnd(-stir, stir), thick * rnd(0.5f, 1.0f), rnd(4.0f, 8.0f),
					     rnd(0.2f, 0.75f));
				}
				if (size <= 1.0f) continue;
				// the wash: big, slow, long-lived flecks that spread out behind the stern
				count = static_cast<int>(often * cover * kWashRate * -facing * (size - 1.0f) + rnd());
				for (int q = 0; q < count; ++q) {
					const float drag = rnd(0.25f, 0.7f), off = rnd(2.0f, 14.0f);
					const float spread = (kWashSpread + 0.04f * mo.speed) * rnd(0.5f, 1.0f);
					// (each side of the stern spreads its own way: the wake widens)
					const float px = -mo.vy / std::max(along, 1.0f), py = mo.vx / std::max(along, 1.0f);
					const float side = (i - 0.5f * w) * px + (j - 0.5f * hgt) * py < 0.0f ? -1.0f : 1.0f;
					shed(plane, x + nx * off + rnd(-4.0f, 4.0f), y + ny * off + rnd(-4.0f, 4.0f), mo.vx * drag, mo.vy * drag,
					     thick * rnd(0.6f, 1.0f), rnd(13.0f, 20.0f), rnd(1.7f, 3.0f) * size, spread * 0.35f, kWashWidest, px * side,
					     py * side);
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
	float replaySig() const { return settings.strength + 3.1f * settings.headMax + 7.3f * settings.depthMax + 11.0f * settings.tau + 13.0f * settings.maxBodyCells; }

	bool replayFits(const Body::Replay& r, const std::vector<Mat34>& m) const {
		if (!r.valid || r.age >= kReplayMax || r.sig != replaySig() || r.mats.size() != m.size()) return false;
		const float turn = kReplayMove / r.radius;
		for (size_t i = 0; i < m.size(); ++i)
			for (int a = 0; a < 3; ++a) {
				for (int c = 0; c < 3; ++c)
					if (!(std::fabs(m[i].m[a][c] - r.mats[i].m[a][c]) <= turn)) return false;
				if (!(std::fabs(m[i].m[a][3] - r.mats[i].m[a][3]) <= kReplayMove)) return false;
			}
		return true;
	}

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
			if (settings.replayBodies && replayFits(b.replay, mats)) {
				// the same as the last time, to what can be seen: put that down again
				++b.replay.age;
				const size_t per = 2 * kN * kN;
				for (size_t i = 0; i < b.replay.tile.size(); ++i) {
					Slot* S = activate(b.replay.tile[i]);
					if (!S) continue;
					const float* head = b.replay.data.data() + i * per;
					const float* dip = head + kN * kN;
					for (int k = 0; k < kN * kN; ++k) {
						S->head[k] += head[k];
						S->dip[k] += dip[k];
					}
					S->hasHead = true;
				}
				return;
			}
			b.replay.valid = false;
			b.replay.tile.clear();
			b.replay.data.clear();
			bool replayOk = settings.replayBodies;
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
					if (settings.sealWalls) marks.assign(static_cast<size_t>(w) * hgt, 0);
					else marks.clear();
					zlo.resize(subP.size());
					zhi.resize(subP.size());
					size_t vbase = 0;
					for (size_t pi = 0; pi < parts.size(); ++pi) {
						size_t nv = parts[pi].v.size() / 3;
						rasterisePart(world.data() + vbase * 3, nv, zs, cx0, cy0, sw, shh);
						vbase += nv;
					}
				}
				if (!kept && settings.sealWalls) sealWalls(subP, sw, shh);
				// cells: the mean of their samples (partly covered edge cells press less)
				cellP.resize(static_cast<size_t>(w) * hgt);  // (every cell is written below)
				cellS.resize(cellP.size());
				{
					const std::vector<float>& sp = *srcP;
					const std::vector<float>& ss = *srcS;
					auto at = [&](const std::vector<float>& a, int i, int j) {
						return i < 0 || j < 0 || i >= sw || j >= shh ? 0.0f : a[static_cast<size_t>(j) * sw + i];
					};
					// the cells whose four samples all lie in the grid
					const int iLo = std::max(0, (ix + 1) / 2), iHi = sw - 2 + ix < 0 ? -1 : std::min(w - 1, (sw - 2 + ix) / 2);
					shareRows(w, hgt, [&](int jFirst, int jLast) {
					for (int j = jFirst; j < jLast; ++j) {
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
					});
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
				if (joins) replayOk = false;
				recording = replayOk && w * hgt >= kReplayMinCells ? &b.replay : nullptr;
				pushCells(b, plane, cx0, cy0, w, hgt, followS);
				recording = nullptr;
			}
			if (replayOk && !b.replay.tile.empty() && !b.stamps.empty()) {
				b.replay.valid = true;
				b.replay.age = 0;
				b.replay.sig = replaySig();
				b.replay.mats = mats;
				b.replay.radius = b.stamps.begin()->second.radius;
			} else {
				b.replay.tile.clear();
				b.replay.data.clear();
			}
		}
		if (!b.present) {
			b.stamps.clear();
			b.replay = Body::Replay {};
		}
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
		if (settings.pool && static_cast<long long>(w) * hgt >= kParCells) {
			pushCellsShared(b, plane, cx0, cy0, w, hgt, followS);
			return;
		}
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
				float* recHead = nullptr;
				float* recDip = nullptr;
				if (recording) {
					recording->tile.push_back(water->second);
					recording->data.resize(recording->data.size() + 2 * kN * kN, 0.0f);
					recHead = recording->data.data() + recording->data.size() - 2 * kN * kN;
					recDip = recHead + kN * kN;
				}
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
						if (recHead && tiles[block->tile].water[y * kN + x]) {
							recHead[y * kN + x] += p + (d - s.s);
							recDip[y * kN + x] += e - p;
						}
					}
			}
	}
	// The same, a tile to a thread. What is shared (the body's blocks, the tiles in use, the
	// replay) is set up first on this one, so that the threads only write their own tile.
	struct PushJob {
		int tile, gx, gy, x0, x1, y0, y1;
		int64_t key;
		Block* block;
		Slot* slot;
		size_t rec;
	};
	std::vector<PushJob> pushJobs;

	void pushCellsShared(Body& b, int plane, int cx0, int cy0, int w, int hgt, float followS) {
		const float k = settings.strength;
		pushJobs.clear();
		for (int gy = floorDiv(cy0, kN); gy <= floorDiv(cy0 + hgt - 1, kN); ++gy)
			for (int gx = floorDiv(cx0, kN); gx <= floorDiv(cx0 + w - 1, kN); ++gx) {
				const int64_t key = key3(plane, gx, gy);
				auto water = tileAt.find(key);
				if (water == tileAt.end()) continue;
				auto found = b.slow.find(key);
				PushJob j;
				j.tile = water->second; j.gx = gx; j.gy = gy; j.key = key;
				j.x0 = std::max(0, cx0 - gx * kN); j.x1 = std::min(kN, cx0 + w - gx * kN);
				j.y0 = std::max(0, cy0 - gy * kN); j.y1 = std::min(kN, cy0 + hgt - gy * kN);
				j.block = found == b.slow.end() ? nullptr : &found->second;
				j.slot = nullptr;
				j.rec = 0;
				pushJobs.push_back(j);
			}
		// which of those without a block have anything to push
		std::vector<char> pushes(pushJobs.size(), 0);
		share(static_cast<int>(pushJobs.size()), 4, [&](int first, int last, int) {
			for (int n = first; n < last; ++n) {
				const PushJob& j = pushJobs[n];
				if (j.block) continue;
				for (int y = j.y0; y < j.y1 && !pushes[n]; ++y)
					for (int x = j.x0; x < j.x1; ++x) {
						const size_t c = static_cast<size_t>(j.gy * kN + y - cy0) * w + (j.gx * kN + x - cx0);
						if (cellP[c] > 0.0f || cellS[c] > 0.0f) {
							pushes[n] = 1;
							break;
						}
					}
			}
		});
		// blocks, tiles and the replay's room, in order
		size_t keep = 0;
		for (size_t n = 0; n < pushJobs.size(); ++n) {
			PushJob j = pushJobs[n];
			if (recording) {
				recording->tile.push_back(j.tile);
				recording->data.resize(recording->data.size() + 2 * kN * kN, 0.0f);
				j.rec = recording->tile.size() - 1;
			}
			if (!j.block) {
				if (!pushes[n]) continue;
				j.block = &b.slow[j.key];
				j.block->tile = j.tile;
			}
			j.slot = activate(j.tile);
			pushJobs[keep++] = j;
		}
		pushJobs.resize(keep);
		float* rec = recording ? recording->data.data() : nullptr;
		share(static_cast<int>(pushJobs.size()), 2, [&](int first, int last, int) {
			for (int n = first; n < last; ++n) {
				const PushJob& j = pushJobs[n];
				Block* block = j.block;
				Slot* S = j.slot;
				const Tile& T = tiles[block->tile];
				float* recHead = rec ? rec + j.rec * 2 * kN * kN : nullptr;
				float* recDip = recHead ? recHead + kN * kN : nullptr;
				for (int y = j.y0; y < j.y1; ++y)
					for (int x = j.x0; x < j.x1; ++x) {
						const size_t c = static_cast<size_t>(j.gy * kN + y - cy0) * w + (j.gx * kN + x - cx0);
						const float p = cellP[c] * k, d = cellS[c] * k, e = cellE[c] * k;
						const bool pushes = p > 0.0f || d > 0.0f;
						Slow& s = block->cell[y * kN + x];
						if (s.stamp == 0) {
							if (!pushes) continue;
							++block->live;
						}
						s.s += (d - s.s) * followS;
						s.p = p;
						s.e = e;
						s.stamp = stamp;
						if (!T.water[y * kN + x]) continue;
						if (S) {
							S->head[y * kN + x] += p + (d - s.s);
							S->dip[y * kN + x] += e - p;
							S->hasHead = true;
						}
						if (recHead) {
							recHead[y * kN + x] += p + (d - s.s);
							recDip[y * kN + x] += e - p;
						}
					}
			}
		});
	}

	Body::Replay* recording = nullptr;  // (what pushCells is writing down, if anything)

	// Walls that close round some water keep it out, if there is a floor under it: a hull's
	// inside, or a tank, is dry as a solid body's would be, and takes the push of the walls
	// round it. Water comes in through any gap in the walls, and through a gap in the floor (a
	// ring of walls with no floor under it keeps nothing out). Cell by cell: a wall is a cell
	// with a pressed sample, a floor a cell with some of the body under the surface at any
	// depth (rasterisePart sets those), and a gap in a floor counts when it is a good part of
	// the area (seams are not).
	static constexpr uint8_t kWall = 1, kFloor = 2, kOut = 4, kIn = 8, kDry = 16;
	static constexpr int kGapPercent = 8;
	std::vector<uint8_t> marks;
	std::vector<int> seeds;

	void sealWalls(std::vector<float>& P, int sw, int shh) {
		const int W = sw / 2, H = shh / 2;
		if (W < 4 || H < 4 || marks.size() != static_cast<size_t>(W) * H) return;
		uint8_t* m = marks.data();
		bool any = false;
		for (int j = 0; j < H; ++j) {
			const float* r0 = P.data() + static_cast<size_t>(2 * j) * sw;
			const float* r1 = r0 + sw;
			for (int i = 0; i < W; ++i)
				if (r0[2 * i] > 0.0f || r0[2 * i + 1] > 0.0f || r1[2 * i] > 0.0f || r1[2 * i + 1] > 0.0f) {
					m[j * W + i] |= kWall;
					any = true;
				}
		}
		if (!any) return;
		// spans a row at a time
		auto flood = [&](int x0, int y0, auto&& accept, uint8_t mark, auto&& onRun) {
			seeds.clear();
			seeds.push_back(x0);
			seeds.push_back(y0);
			while (!seeds.empty()) {
				const int y = seeds.back();
				seeds.pop_back();
				const int x = seeds.back();
				seeds.pop_back();
				if (!accept(m[y * W + x])) continue;
				int xl = x, xr = x;
				while (xl > 0 && accept(m[y * W + xl - 1])) --xl;
				while (xr + 1 < W && accept(m[y * W + xr + 1])) ++xr;
				for (int i = xl; i <= xr; ++i) m[y * W + i] |= mark;
				onRun(y, xl, xr);
				for (int yy = y - 1; yy <= y + 1; yy += 2) {
					if (yy < 0 || yy >= H) continue;
					bool run = false;
					for (int i = xl; i <= xr; ++i) {
						if (accept(m[yy * W + i])) {
							if (!run) {
								seeds.push_back(i);
								seeds.push_back(yy);
							}
							run = true;
						} else {
							run = false;
						}
					}
				}
			}
		};
		auto none = [](int, int, int) {};
		auto freeOutside = [](uint8_t v) { return (v & (kWall | kOut)) == 0; };
		for (int i = 0; i < W; ++i) {
			flood(i, 0, freeOutside, kOut, none);
			flood(i, H - 1, freeOutside, kOut, none);
		}
		for (int j = 1; j + 1 < H; ++j) {
			flood(0, j, freeOutside, kOut, none);
			flood(W - 1, j, freeOutside, kOut, none);
		}
		auto wallPress = [&](int q) {
			const float* r0 = P.data() + static_cast<size_t>(2 * (q / W)) * sw + 2 * (q % W);
			return std::max(std::max(r0[0], r0[1]), std::max(r0[sw], r0[sw + 1]));
		};
		auto freeInside = [](uint8_t v) { return (v & (kWall | kOut | kIn)) == 0; };
		auto inside = [](uint8_t v) { return (v & kIn) != 0 && (v & kDry) == 0; };
		for (int j = 1; j + 1 < H; ++j)
			for (int i = 1; i + 1 < W; ++i) {
				if (m[j * W + i] & (kWall | kOut | kIn | kDry)) continue;
				// water behind walls: how big, how much of it has no floor, what the walls press with
				long long n = 0, gaps = 0, touching = 0;
				double sum = 0;
				flood(i, j, freeInside, kIn, [&](int y, int xl, int xr) {
					for (int x = xl; x <= xr; ++x) {
						const int q = y * W + x;
						++n;
						if (!(m[q] & kFloor)) ++gaps;
						const int around[4] = { q - 1, q + 1, q - W, q + W };
						for (int a : around)
							if (m[a] & kWall) {
								sum += wallPress(a);
								++touching;
							}
					}
				});
				if (touching == 0 || gaps * 100 > n * kGapPercent) continue;
				const float press = static_cast<float>(sum / touching);
				flood(i, j, inside, kDry, [&](int y, int xl, int xr) {
					float* r0 = P.data() + static_cast<size_t>(2 * y) * sw;
					float* r1 = r0 + sw;
					for (int x = xl; x <= xr; ++x) r0[2 * x] = r0[2 * x + 1] = r1[2 * x] = r1[2 * x + 1] = press;
				});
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
				if (zlo[k] < zs && !marks.empty()) marks[static_cast<size_t>(j >> 1) * (sw >> 1) + (i >> 1)] |= kFloor;  // (the body is under here, however deep)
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

	// f(first row, last row) over [0, hgt), on the pool's threads when the grid is big.
	template <class F>
	void shareRows(int w, int hgt, F&& f) {
		if (settings.pool && static_cast<long long>(w) * hgt >= kParCells) share(hgt, 16, [&](int a, int b, int) { f(a, b); });
		else f(0, hgt);
	}

	void blur(std::vector<float>& cell, int w, int hgt) {
		tmp.resize(cell.size());  // (both passes write every cell)
		shareRows(w, hgt, [&](int jFirst, int jLast) {
			for (int j = jFirst; j < jLast; ++j)
				for (int i = 0; i < w; ++i) {
					float c = cell[j * w + i] * 2.0f;
					if (i > 0) c += cell[j * w + i - 1];
					if (i + 1 < w) c += cell[j * w + i + 1];
					tmp[j * w + i] = c * 0.25f;
				}
		});
		shareRows(w, hgt, [&](int jFirst, int jLast) {
			for (int j = jFirst; j < jLast; ++j)
				for (int i = 0; i < w; ++i) {
					float c = tmp[j * w + i] * 2.0f;
					if (j > 0) c += tmp[(j - 1) * w + i];
					if (j + 1 < hgt) c += tmp[(j + 1) * w + i];
					cell[j * w + i] = c * 0.25f;
				}
		});
	}

	// Smallest value of each cell's 3 x 3 neighbourhood (the grid's border is outside).
	void erode(const std::vector<float>& in, std::vector<float>& out, int w, int hgt) {
		out.resize(in.size());
		if (w < 3 || hgt < 3) {
			std::fill(out.begin(), out.end(), 0.0f);
			return;
		}
		std::fill_n(out.begin(), w, 0.0f);
		std::fill_n(out.end() - w, w, 0.0f);
		shareRows(w, hgt, [&](int jFirst, int jLast) {
			for (int j = std::max(jFirst, 1); j < std::min(jLast, hgt - 1); ++j) {
				out[j * w] = out[j * w + w - 1] = 0.0f;
				for (int i = 1; i + 1 < w; ++i) {
					float m = in[j * w + i];
					for (int dj = -1; dj <= 1; ++dj)
						for (int di = -1; di <= 1; ++di) m = std::min(m, in[(j + dj) * w + i + di]);
					out[j * w + i] = m;
				}
			}
		});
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
				const float out = radius * (0.4f + d) * rnd(0.6f, 2.0f);
				// (thrown outwards, and drifting on that way after)
				shed(f.plane, f.x + cx * d * radius * 0.7f, f.y + cy * d * radius * 0.7f, cx * out, cy * out,
				     amount * rnd(0.55f, 1.05f), rnd(3.5f, 6.0f), rnd(0.35f, 1.5f), out * 0.25f, kFoamWidest, cx, cy);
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

	static double clockMs() {
		LARGE_INTEGER f, c;
		QueryPerformanceFrequency(&f);
		QueryPerformanceCounter(&c);
		return c.QuadPart * 1000.0 / f.QuadPart;
	}

	void step(double t) {
		const float dt = static_cast<float>(kStep);
		const double c0 = clockMs();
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
		// which tiles' push moved, and which sleeping ones it wakes
		for (int tile : active) {
			Slot& S = *slots[tiles[tile].slot];
			S.headMoved = false;
			if (!S.hasHead && !S.hadHead) continue;
			float diff = 0;
			for (int k = 0; k < kN * kN; ++k) diff = std::max(diff, std::max(std::fabs(S.head[k] - S.headPrev[k]), std::fabs(S.dip[k] - S.dipPrev[k])));
			S.headMoved = diff > (S.sleep ? kSleepDrift : kSleepStep);
			if (!S.sleep || S.headMoved) {
				std::memcpy(S.headPrev, S.head, sizeof S.head);
				std::memcpy(S.dipPrev, S.dip, sizeof S.dip);
			}
			if (S.sleep && S.headMoved) {
				S.sleep = false;
				S.still = 0;
			}
			S.hadHead = S.hasHead;
		}
		const double c1 = clockMs();
		stats.bodyMs += c1 - c0;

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
				if (slots[T.slot]->sleep) continue;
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
			if (S.sleep) continue;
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
			S.stir = rate;
			S.still = (settings.sleepTiles && S.hasHead && !S.headMoved && rate < kSleepRate && S.foamTop < kFoamMin) ? S.still + 1 : 0;
			if (S.still > kSleepSteps) S.sleep = true;
		}
		});
		// what touches other tiles, in their order on one thread
		whitecaps.clear();
		size_t keep = 0;
		for (size_t ai = 0; ai < active.size(); ++ai) {
			const int tile = active[ai];
			const Tile& T = tiles[tile];
			const Slot& S = *slots[T.slot];
			for (int y = 0; y < kN && !S.sleep; ++y)
				if (S.caps[y])
					for (int x = 0; x < kN; ++x)
						if (S.caps[y] >> x & 1) whitecaps.push_back({ tile, y * kN + x });
			if (!S.sleep)
				for (int n = 0; n < 9; ++n) {
					if (n == 4 || S.edge[n] <= kSpread || T.nb[n] < 0) continue;
					if (tiles[T.nb[n]].slot < 0) {
						wake.push_back(T.nb[n]);
					} else if (S.stir >= kSleepRate) {
						Slot& N = *slots[tiles[T.nb[n]].slot];  // (waves still moving at the side of a sleeping tile)
						N.sleep = false;
						N.still = 0;
					}
				}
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
		const double c2t = clockMs();
		stats.waveMs += c2t - c1;
		if (++foamWait >= kFoamEvery) {
			floatFoam(dt * foamWait);
			foamWait = 0;
		}
		stats.foamMs += clockMs() - c2t;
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
	I.stats.bodyMs = I.stats.waveMs = I.stats.foamMs = 0;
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
	I.stats.sleeping = 0;
	for (int tile : I.active) I.stats.sleeping += I.slots[I.tiles[tile].slot]->sleep ? 1 : 0;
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
	return S ? std::min(S->foamTop, 1.0f) : 0.0f;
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
