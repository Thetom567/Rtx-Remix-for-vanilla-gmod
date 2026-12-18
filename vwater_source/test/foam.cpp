// What makes foam, how much, how it moves, and that it goes away; and bodies close
// together making one wake. (No graphics.)
#include "../wavesim.h"
#include "../pool.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {

int fails = 0;
void check(bool ok, const char* what, float got) {
	std::printf("%s %-52s %.3f\n", ok ? "ok  " : "FAIL", what, got);
	if (!ok) ++fails;
}

constexpr int kSide = 12;  // tiles

void pool(wave::Sim& s) {
	std::vector<wave::TileDesc> tiles;
	for (int y = 0; y < kSide; ++y)
		for (int x = 0; x < kSide; ++x) {
			wave::TileDesc d;
			d.gx = x; d.gy = y;
			d.water.assign(wave::kN * wave::kN, 1);
			tiles.push_back(d);
		}
	s.setSurface({ 0.0f }, tiles);
}

// A box, w x w in plan, from z0 to z1.
std::vector<float> box(float w, float z0, float z1) {
	float h = w / 2;
	const float c[8][3] = { { -h, -h, z0 }, { h, -h, z0 }, { h, h, z0 }, { -h, h, z0 }, { -h, -h, z1 }, { h, -h, z1 }, { h, h, z1 }, { -h, h, z1 } };
	const int f[12][3] = { { 0, 1, 2 }, { 0, 2, 3 }, { 4, 5, 6 }, { 4, 6, 7 }, { 0, 1, 5 }, { 0, 5, 4 }, { 1, 2, 6 }, { 1, 6, 5 }, { 2, 3, 7 }, { 2, 7, 6 }, { 3, 0, 4 }, { 3, 4, 7 } };
	std::vector<float> v;
	for (auto& t : f)
		for (int i : t) v.insert(v.end(), c[i], c[i] + 3);
	return v;
}

float thickest(const wave::Sim& s) {
	float top = 0;
	for (int t = 0; t < kSide * kSide; ++t) top = std::max(top, s.foam(t));
	return top;
}

// How much foam shows: summed over the nodes, thick foam counting most (as it is drawn).
float total(const wave::Sim& s) {
	float sum = 0, h[289], sx[289], sy[289], f[289];
	for (int t = 0; t < kSide * kSide; ++t) {
		if (!s.simulated(t)) continue;
		s.sampleNodes(t, 16, h, sx, sy, f);
		for (int j = 0; j < 16; ++j)
			for (int i = 0; i < 16; ++i) sum += f[j * 17 + i] * f[j * 17 + i];
	}
	return sum;
}

// A box moving along x at `speed` for `seconds`, sampled at 60 Hz; returns the thickest foam.
float run(wave::Sim& s, double& t, float speed, float seconds, float depth) {
	float x = 100, top = 0;
	for (int i = 0; i < int(seconds * 60); ++i) {
		t += 1.0 / 60;
		x += speed / 60;
		wave::BodyInput b;
		b.id = 1; b.shape = 1;
		wave::Mat34 m = { { { 1, 0, 0, x }, { 0, 1, 0, 384 }, { 0, 0, 1, 0 } } };
		b.parts = { m };
		s.setShape(1, { box(32, -depth, 12) });
		s.setBodies(t, { b });
		s.advance(t);
		if (i > 6) top = std::max(top, thickest(s));
	}
	return top;
}

void idle(wave::Sim& s, double& t, float seconds) {
	for (int i = 0; i < int(seconds * 60); ++i) {
		t += 1.0 / 60;
		s.setBodies(t, {});
		s.advance(t);
	}
}

// Where the foam is: nodes with some, how far they lie from y = 384 (rms, units), and
// the middle of them along x.
struct Spread { int nodes = 0; float across = 0, along = 0; };
Spread spread(const wave::Sim& s) {
	Spread out;
	float h[289], sx[289], sy[289], f[289], sum = 0;
	for (int t = 0; t < kSide * kSide; ++t) {
		if (!s.simulated(t)) continue;
		s.sampleNodes(t, 16, h, sx, sy, f);
		for (int j = 0; j < 16; ++j)
			for (int i = 0; i < 16; ++i) {
				const float v = f[j * 17 + i];
				if (v < 0.05f) continue;
				const float x = (t % kSide * 16 + i) * 4.0f, y = (t / kSide * 16 + j) * 4.0f - 384;
				++out.nodes;
				sum += v;
				out.across += v * y * y;
				out.along += v * x;
			}
	}
	if (sum > 0) { out.across = std::sqrt(out.across / sum); out.along /= sum; }
	return out;
}

// Boxes 32 long side by side, driven along x at `speed` for 2 s (each: how far to one side
// it is, how wide, its own speed); the water's height afterwards, node by node.
struct Side { float y, w, speed; };
std::vector<float> heights(const std::vector<Side>& boxes) {
	wave::Sim s;
	pool(s);
	for (size_t k = 0; k < boxes.size(); ++k) {
		std::vector<float> v = box(32, -10, 12);
		for (size_t i = 1; i < v.size(); i += 3) v[i] *= boxes[k].w / 32;
		s.setShape(int(k) + 1, { v });
	}
	double t = 1;
	for (int n = 0; n < 120; ++n) {
		t += 1.0 / 60;
		std::vector<wave::BodyInput> in;
		for (size_t k = 0; k < boxes.size(); ++k) {
			wave::BodyInput b;
			b.id = int(k) + 1; b.shape = int(k) + 1;
			wave::Mat34 m = { { { 1, 0, 0, 150 + boxes[k].speed * n / 60 }, { 0, 1, 0, 384 + boxes[k].y }, { 0, 0, 1, 0 } } };
			b.parts = { m };
			in.push_back(b);
		}
		s.setBodies(t, in);
		s.advance(t);
	}
	std::vector<float> out(size_t(kSide * kSide) * 256, 0.0f);
	float h[289], sx[289], sy[289], f[289];
	for (int tile = 0; tile < kSide * kSide; ++tile) {
		if (!s.simulated(tile)) continue;
		s.sampleNodes(tile, 16, h, sx, sy, f);
		for (int j = 0; j < 16; ++j)
			for (int i = 0; i < 16; ++i) out[size_t(tile) * 256 + j * 16 + i] = h[j * 17 + i];
	}
	return out;
}

// How far two boxes' water is from what each alone would have made, added up (0: not at all).
float together(Side a, Side b) {
	const std::vector<float> both = heights({ a, b }), one = heights({ a }), other = heights({ b });
	double off = 0, all = 0;
	for (size_t i = 0; i < both.size(); ++i) {
		const double sum = one[i] + other[i];
		off += (both[i] - sum) * (both[i] - sum);
		all += sum * sum;
	}
	return all > 0 ? float(std::sqrt(off / all)) : 0;
}

float likeness(const std::vector<float>& a, const std::vector<float>& b) {
	double ab = 0, aa = 0, bb = 0;
	for (size_t i = 0; i < a.size(); ++i) { ab += a[i] * b[i]; aa += a[i] * a[i]; bb += b[i] * b[i]; }
	return aa > 0 && bb > 0 ? float(ab / std::sqrt(aa * bb)) : 0;
}

void wakes() {
	const float near12 = together({ -22, 32, 190 }, { 22, 32, 190 });
	check(near12 > 0.2f, "two moving side by side push as one", near12);
	const float far = together({ -60, 32, 190 }, { 60, 32, 190 });
	check(far < 0.05f, "...far apart, each on its own", far);
	const float still = together({ -22, 32, 0 }, { 22, 32, 0 });
	check(still < 0.05f, "...and at rest, close or not", still);
	const float passing = together({ -22, 32, 0 }, { 22, 32, 190 });
	check(passing < 0.05f, "one passing a resting one is not joined to it", passing);
	const std::vector<float> whole = heights({ { 0, 76, 190 } }), pair = heights({ { -22, 32, 190 }, { 22, 32, 190 } });
	std::vector<float> apart = heights({ { -22, 32, 190 } });
	const std::vector<float> second = heights({ { 22, 32, 190 } });
	for (size_t i = 0; i < apart.size(); ++i) apart[i] += second[i];
	const float now = likeness(pair, whole), split = likeness(apart, whole);
	std::printf("info likeness to one wide box: %.3f together, %.3f as two wakes\n", now, split);
	check(now > split + 0.05f, "their wake is nearer one wide box's", now - split);
}

// The foam is drawn anew every second step: it must hold still in between, not blink.
void rate() {
	wave::Sim s;
	pool(s);
	double t = 1;
	s.advance(t);
	s.addFoam(0, 384, 384, 24, 0.9f);
	idle(s, t, 0.1f);
	float last = total(s), least = last;
	int redrawn = 0, kept = 0;
	for (int i = 0; i < 40; ++i) {
		idle(s, t, 1.0f / 60 + 1e-4f);
		const float now = total(s);
		if (now == last) ++kept;
		else ++redrawn;
		least = std::min(least, now);
		last = now;
	}
	check(redrawn >= 17 && kept >= 17, "foam is drawn anew every second step", float(redrawn));
	check(least > 1.0f, "...and holds still in between", least);
}

// How deep the water is drawn in the middle of a still square body `size` units across,
// turned by `yaw`, and how many tiles are still going once it has been taken away.
float dipUnder(float size, float yaw, int& left, int maxCells = 288) {
	wave::Sim s;
	s.settings.maxBodyCells = maxCells;
	std::vector<wave::TileDesc> tiles;
	for (int y = 0; y < 24; ++y)
		for (int x = 0; x < 24; ++x) {
			wave::TileDesc d;
			d.gx = x; d.gy = y; d.water.assign(256, 1);
			tiles.push_back(d);
		}
	s.setSurface({ 0.0f }, tiles);
	s.setShape(1, { box(size, -10, 12) });
	double t = 1;
	s.advance(t);
	const float c = std::cos(yaw), sn = std::sin(yaw);
	for (int n = 0; n < 60; ++n) {
		wave::BodyInput b;
		b.id = 1; b.shape = 1;
		b.parts = { { { { c, -sn, 0, 768 }, { sn, c, 0, 768 }, { 0, 0, 1, 0 } } } };
		t += 1.0 / 60;
		s.setBodies(t, { b });
		s.advance(t);
	}
	float h = 0, rate, sx, sy;
	if (s.simulated(12 * 24 + 12)) s.probe(12 * 24 + 12, 2, 2, h, rate, sx, sy);
	for (int n = 0; n < 60 * 90; ++n) {
		t += 1.0 / 60;
		s.setBodies(t, {});
		s.advance(t);
	}
	left = s.stats().tiles;
	return -h;
}

void large() {
	int left = 0;
	float dip = dipUnder(480, 0, left);
	check(dip > 5, "a large body pushes the water down", dip);
	check(left == 0, "...which settles again once it is gone", float(left));
	dip = dipUnder(1000, 0, left);
	check(dip > 5 && left == 0, "...also one 1000 units across", dip);
	dip = dipUnder(760, 0.785f, left);
	check(dip > 5 && left == 0, "...and a 760 one turned crosswise", dip);
	dip = dipUnder(1300, 0, left);
	check(dip == 0 && left == 0, "one past the limit is left out", dip);
	dip = dipUnder(1300, 0, left, 340);
	check(dip > 5 && left == 0, "...but not past a larger limit", dip);
	dip = dipUnder(1300, 0, left, 0);
	check(dip > 5 && left == 0, "...nor with no limit", dip);
	dip = dipUnder(480, 0, left, 100);
	check(dip == 0 && left == 0, "a smaller limit leaves out smaller ones", dip);
}

// A ship 3000 units long, sailing, turning, resting: the waves with its footprint kept
// between steps against the waves with it made anew each step.
workpool::Pool* g_pool = nullptr;  // (the threads the big ship is made on, if any)
bool g_replay = true;  // (whether a ship that hardly moves puts the same push down again)

std::vector<float> ship(bool keep, float speed, float turn, float heave) {
	wave::Sim s;
	s.settings.replayBodies = g_replay;
	s.settings.pool = g_pool;
	s.settings.maxBodyCells = 0;
	s.settings.keepRasters = keep;
	std::vector<wave::TileDesc> tiles;
	for (int y = 0; y < 30; ++y)
		for (int x = 0; x < 100; ++x) {
			wave::TileDesc d;
			d.gx = x; d.gy = y; d.water.assign(256, 1);
			tiles.push_back(d);
		}
	s.setSurface({ 0.0f }, tiles);
	const float L = 3000;
	std::vector<float> hull;
	{
		std::vector<float> b = box(L, -300, 200);
		for (size_t k = 0; k < b.size(); k += 3) hull.insert(hull.end(), { b[k], b[k + 1] / 7, b[k + 2] });
	}
	s.setShape(1, { hull });
	double t = 1;
	for (int n = 0; n < 240; ++n) {
		t += 1.0 / 60;
		wave::BodyInput b;
		b.id = 1; b.shape = 1;
		const float yaw = turn * float(t - 1), c = std::cos(yaw), sn = std::sin(yaw);
		wave::Mat34 m = { { { c, -sn, 0, 600 + speed * float(t - 1) }, { sn, c, 0, 960 }, { 0, 0, 1, heave * std::sin(2.0f * float(t - 1)) } } };
		b.parts = { m };
		s.setBodies(t, { b });
		s.advance(t);
	}
	std::vector<float> out;
	for (int tt = 0; tt < 100 * 30; ++tt) {
		if (!s.simulated(tt)) continue;
		float h[289], sx[289], sy[289], f[289];
		s.sampleNodes(tt, 16, h, sx, sy, f);
		out.insert(out.end(), h, h + 289);
	}
	return out;
}

void kept() {
	struct { const char* name; float speed, turn, heave; } cases[] = {
		{ "sailing", 300, 0, 0 }, { "drifting", 20, 0, 0 }, { "resting", 0, 0, 0 }, { "turning", 150, 0.02f, 0 }, { "bobbing", 100, 0, 1.5f } };
	for (auto& c : cases) {
		std::vector<float> a = ship(false, c.speed, c.turn, c.heave), b = ship(true, c.speed, c.turn, c.heave);
		bool same = a.size() == b.size();
		double sq = 0, top = 0;
		for (size_t i = 0; same && i < a.size(); ++i) {
			sq += double(a[i] - b[i]) * (a[i] - b[i]);
			top = std::max(top, double(std::fabs(a[i])));
		}
		const double rms = same ? std::sqrt(sq / a.size()) : 1e9;
		char what[120];
		std::snprintf(what, sizeof what, "a big ship's kept footprint gives the same waves: %s", c.name);
		check(same && top > 5 && rms < 0.02 * top, what, float(rms / std::max(top, 1.0)));
	}
}

// A big ship that hardly moves puts its push down again for a few steps: the waves it makes
// are those of making it anew each step.
void replayed() {
	struct { const char* name; float speed, turn, heave; } cases[] = { { "resting", 0, 0, 0 }, { "bobbing", 0, 0, 1.5f }, { "creeping", 4, 0, 0.5f } };
	for (auto& c : cases) {
		g_replay = false;
		std::vector<float> a = ship(true, c.speed, c.turn, c.heave);
		g_replay = true;
		std::vector<float> b = ship(true, c.speed, c.turn, c.heave);
		bool same = a.size() == b.size();
		double sq = 0, top = 0;
		for (size_t i = 0; same && i < a.size(); ++i) {
			sq += double(a[i] - b[i]) * (a[i] - b[i]);
			top = std::max(top, double(std::fabs(a[i])));
		}
		const double rms = same ? std::sqrt(sq / a.size()) : 1e9;
		char what[120];
		std::snprintf(what, sizeof what, "a ship that hardly moves, put down again, gives the same waves: %s", c.name);
		check(same && top > 5 && rms < 0.03 * top, what, float(rms / std::max(top, 1.0)));
	}
}

// A ship at rest for a while lets the tiles under it sleep; a wave that then comes up to it, or
// the ship moving off, is what the water makes with every tile stepped.
bool g_sleep = true;
int g_slept = 0;

std::vector<float> rested(bool leaves) {
	wave::Sim s;
	s.settings.sleepTiles = g_sleep;
	s.settings.maxBodyCells = 0;
	std::vector<wave::TileDesc> tiles;
	for (int y = 0; y < 14; ++y)
		for (int x = 0; x < 20; ++x) {
			wave::TileDesc d;
			d.gx = x; d.gy = y; d.water.assign(256, 1);
			tiles.push_back(d);
		}
	s.setSurface({ 0.0f }, tiles);
	std::vector<float> hull;
	{
		std::vector<float> b = box(500, -150, 100);
		for (size_t k = 0; k < b.size(); k += 3) hull.insert(hull.end(), { b[k], b[k + 1] / 4, b[k + 2] });
	}
	s.setShape(1, { hull });
	double t = 1;
	g_slept = 0;
	for (int n = 0; n < 1500; ++n) {
		t += 1.0 / 60;
		wave::BodyInput b;
		b.id = 1; b.shape = 1;
		const float go = leaves && n > 1000 ? 120.0f * float(n - 1000) / 60 : 0.0f;
		wave::Mat34 m = { { { 1, 0, 0, 300 + go }, { 0, 1, 0, 450 }, { 0, 0, 1, 0 } } };
		b.parts = { m };
		s.setBodies(t, { b });
		if (n == 1000 && !leaves) s.addImpulse(0, 520, 450, 4, 10);  // a splash beside it
		s.advance(t);
		if (n == 990) g_slept = s.stats().sleeping;
	}
	std::vector<float> out;
	for (int tt = 0; tt < 20 * 14; ++tt) {
		if (!s.simulated(tt)) continue;
		float h[289], sx[289], sy[289], f[289];
		s.sampleNodes(tt, 16, h, sx, sy, f);
		out.insert(out.end(), h, h + 289);
	}
	return out;
}

void slept() {
	for (int leaves = 0; leaves < 2; ++leaves) {
		g_sleep = false;
		std::vector<float> a = rested(leaves);
		g_sleep = true;
		std::vector<float> b = rested(leaves);
		bool same = a.size() == b.size();
		double sq = 0, top = 0;
		for (size_t i = 0; same && i < a.size(); ++i) {
			sq += double(a[i] - b[i]) * (a[i] - b[i]);
			top = std::max(top, double(std::fabs(a[i])));
		}
		const double rms = same ? std::sqrt(sq / a.size()) : 1e9;
		char what[120];
		std::snprintf(what, sizeof what, "a resting ship's tiles sleep (%d), and what wakes them: %s", g_slept, leaves ? "the ship leaving" : "a splash beside it");
		check(g_slept > 0 && same && top > 5 && rms < 0.03 * top, what, float(rms / std::max(top, 1.0)));
	}
}

// A rectangle in plan (centre cx, cy; sizes sx, sy), from z0 to z1.
std::vector<float> slab(float cx, float cy, float sx, float sy, float z0, float z1) {
	std::vector<float> v = box(1, z0, z1);
	for (size_t k = 0; k < v.size(); k += 3) {
		v[k] = v[k] * sx + cx;
		v[k + 1] = v[k + 1] * sy + cy;
	}
	return v;
}

// The drawn height inside a ring of walls (centre 384, 384; the inside is 196 across) that has
// floated in the pool a while, at the middle of the tile (5, 5): what the floor under it is, and
// whether the ring has a door.
enum Floor { kNone, kWhole, kBigHole, kSeam, kDeep };

float insideRing(bool seal, bool door, Floor floor) {
	wave::Sim s;
	s.settings.sealWalls = seal;
	pool(s);
	const float bottom = floor == kDeep ? -390.0f : -30.0f;
	std::vector<std::vector<float>> parts = { slab(384, 280, 200, 12, bottom, 20), slab(384, 488, 200, 12, bottom, 20), slab(280, 384, 12, 200, bottom, 20) };
	if (door) {
		parts.push_back(slab(488, 330, 12, 90, bottom, 20));
		parts.push_back(slab(488, 440, 12, 90, bottom, 20));
	} else {
		parts.push_back(slab(488, 384, 12, 200, bottom, 20));
	}
	switch (floor) {
	case kNone: break;
	case kWhole: parts.push_back(slab(384, 384, 216, 216, -40, -30)); break;
	case kDeep: parts.push_back(slab(384, 384, 216, 216, -400, -390)); break;
	case kBigHole:  // (a hole of 100 x 100 in the middle of it)
		parts.push_back(slab(305, 384, 58, 216, -40, -30));
		parts.push_back(slab(463, 384, 58, 216, -40, -30));
		parts.push_back(slab(384, 305, 100, 58, -40, -30));
		parts.push_back(slab(384, 463, 100, 58, -40, -30));
		break;
	case kSeam:  // (two plates, 4 apart)
		parts.push_back(slab(329, 384, 106, 216, -40, -30));
		parts.push_back(slab(439, 384, 106, 216, -40, -30));
		break;
	}
	s.setShape(1, parts);
	double t = 1;
	for (int n = 0; n < 300; ++n) {
		t += 1.0 / 60;
		wave::BodyInput b;
		b.id = 1; b.shape = 1;
		wave::Mat34 m = { { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 } } };
		b.parts = { m };
		s.setBodies(t, { b });
		s.advance(t);
	}
	float h[289], sx[289], sy[289], f[289];
	s.sampleNodes(5 * kSide + 5, 16, h, sx, sy, f);
	return h[8 * 17 + 8];
}

void sealed() {
	const float whole = insideRing(true, false, kWhole), seam = insideRing(true, false, kSeam), deep = insideRing(true, false, kDeep);
	const float none = insideRing(true, false, kNone), hole = insideRing(true, false, kBigHole), door = insideRing(true, true, kWhole);
	const float off = insideRing(false, false, kWhole);
	check(whole < -4.0f, "water inside walls and a floor is pushed out", whole);
	check(seam < -4.0f, "...a seam in the floor does not let it in", seam);
	check(deep < -4.0f, "...nor does a floor far under the surface", deep);
	check(std::fabs(none) < 3.0f, "walls with no floor under them let the water in", none);
	check(std::fabs(hole) < 3.0f, "...so does a floor with a big hole in it", hole);
	check(std::fabs(door) < 3.0f, "...and a gap in the walls", door);
	check(std::fabs(off) < 3.0f, "...and with it off the walls leave the inside alone", off);
}

// Splashes, foam and moving boxes: everything the water holds afterwards.
std::vector<float> busy(workpool::Pool* threads) {
	wave::Sim s;
	s.settings.pool = threads;
	pool(s);
	for (int k = 0; k < 6; ++k) s.setShape(k + 1, { box(32, -10, 12) });
	double t = 1;
	for (int n = 0; n < 240; ++n) {
		t += 1.0 / 60;
		std::vector<wave::BodyInput> in;
		for (int k = 0; k < 6; ++k) {
			wave::BodyInput b;
			b.id = k + 1; b.shape = k + 1;
			wave::Mat34 m = { { { 1, 0, 0, 100 + (80.0f + 25 * k) * n / 60 }, { 0, 1, 0, 100 + 100.0f * k }, { 0, 0, 1, 0 } } };
			b.parts = { m };
			in.push_back(b);
		}
		s.setBodies(t, in);
		if (n % 30 == 0) {
			s.addImpulse(0, 100 + n * 2.0f, 384, 3, 12);
			s.addFoam(0, 600, 100 + n * 2.0f, 30, 0.8f);
		}
		s.advance(t);
	}
	std::vector<float> out;
	float h[289], sx[289], sy[289], f[289];
	for (int tile = 0; tile < kSide * kSide; ++tile) {
		if (!s.simulated(tile)) continue;
		s.sampleNodes(tile, 16, h, sx, sy, f);
		out.push_back(float(tile));
		out.insert(out.end(), h, h + 289);
		out.insert(out.end(), f, f + 289);
	}
	return out;
}

void threads() {
	const std::vector<float> one = busy(nullptr);
	workpool::Pool p;
	for (int n : { 2, 5, 8, 3, 1 }) {
		p.resize(n);
		const bool same = p.size() == n && busy(&p) == one;
		char what[64];
		std::snprintf(what, sizeof what, "the same water on %d threads", n);
		check(same && one.size() > 1000, what, float(one.size() / 579));
	}
	// every item once, whatever the sizes, over and over
	p.resize(6);
	bool every = true;
	for (int round = 0; round < 4000; ++round) {
		const int n = round % 97, grain = 1 + round % 7;
		std::vector<int> seen(size_t(n), 0);
		p.run(n, grain, [&](int first, int last, int worker) {
			for (int i = first; i < last; ++i) seen[size_t(i)] += worker >= 0 && worker < 6 ? 1 : 100;
		});
		for (int v : seen) every &= v == 1;
	}
	check(every, "the threads do each thing exactly once", 1);
}

// A big ship made and pushed on several threads: the waves of one thread.
void bigThreads() {
	struct { const char* name; float speed, turn, heave; } cases[] = { { "sailing", 300, 0, 0 }, { "turning", 150, 0.02f, 0 }, { "resting", 0, 0, 0 }, { "bobbing", 100, 0, 1.5f } };
	workpool::Pool p;
	p.resize(4);
	for (auto& c : cases) {
		g_pool = nullptr;
		std::vector<float> a = ship(true, c.speed, c.turn, c.heave);
		g_pool = &p;
		std::vector<float> b = ship(true, c.speed, c.turn, c.heave);
		g_pool = nullptr;
		bool same = a.size() == b.size();
		double sq = 0, top = 0;
		for (size_t i = 0; same && i < a.size(); ++i) {
			sq += double(a[i] - b[i]) * (a[i] - b[i]);
			top = std::max(top, double(std::fabs(a[i])));
		}
		const double rms = same ? std::sqrt(sq / a.size()) : 1e9;
		char what[120];
		std::snprintf(what, sizeof what, "a big ship made on 4 threads gives the same waves: %s", c.name);
		check(same && top > 5 && rms < 0.005 * top, what, float(rms / std::max(top, 1.0)));
	}
}

}  // namespace

int main() {
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	{
		wave::Sim s; pool(s); double t = 1;
		run(s, t, 0, 4, 8);  // (settling in may splash a little)
		float f = run(s, t, 0, 2, 8);
		check(f == 0, "a body at rest makes no foam", f);
	}
	{
		wave::Sim s; pool(s); double t = 1;
		float f = run(s, t, 10, 4, 8);
		check(f < 0.1f, "...nor does one drifting slowly (10 u/s)", f);
	}
	{
		wave::Sim s; pool(s); double t = 1;
		float f = run(s, t, 30, 3, 8);
		check(f < 0.15f, "...or at 30 u/s", f);
	}
	for (float speed : { 60.0f, 120.0f }) {
		wave::Sim s; pool(s); double t = 1;
		float f = run(s, t, speed, 2, 8);
		std::printf("info body at %.0f u/s, 8 deep: foam %.3f, %.0f in all\n", speed, f, total(s));
	}
	{
		wave::Sim s; pool(s); double t = 1;
		float f = run(s, t, 220, 2, 10);
		check(f > 0.4f, "a fast body leaves foam", f);
		idle(s, t, 1);
		check(thickest(s) > 0.1f, "...that stays a while behind it", thickest(s));
		idle(s, t, 8);
		check(thickest(s) == 0, "...and fades away", thickest(s));
		idle(s, t, 40);
		check(s.stats().tiles == 0, "tiles are let go once still", float(s.stats().tiles));
	}
	{
		wave::Sim s; pool(s); double t = 1;
		run(s, t, 220, 2, 10);
		idle(s, t, 0.1f);
		const Spread young = spread(s);
		idle(s, t, 1.9f);
		const Spread old = spread(s);
		check(young.across > 14, "a wake is wider than the 32 wide box", young.across);
		check(old.across > young.across * 1.15f, "...and goes on spreading", old.across / young.across);
		// gaps: a solid band as wide as this would fill most of its width
		const float filled = old.nodes * 16.0f / (440 * old.across * 3.5f);
		check(filled < 0.7f, "...breaking up into patches", filled);
	}
	{
		wave::Sim s; pool(s); double t = 1;
		s.advance(t);
		s.addFoam(0, 384, 384, 16, 0.9f);
		t += 0.05; s.advance(t);
		const Spread a = spread(s);
		idle(s, t, 1.5f);
		const Spread b = spread(s);
		check(b.across > a.across * 1.3f, "a splash of foam scatters outwards", b.across / a.across);
	}
	{
		// water only in the strip 360 < y < 408: foam stays on it and slides along the walls
		wave::Sim s; double t = 1;
		std::vector<wave::TileDesc> tiles;
		for (int y = 0; y < kSide; ++y)
			for (int x = 0; x < kSide; ++x) {
				wave::TileDesc d;
				d.gx = x; d.gy = y;
				d.water.assign(wave::kN * wave::kN, 0);
				for (int j = 0; j < wave::kN; ++j)
					for (int i = 0; i < wave::kN; ++i)
						d.water[j * wave::kN + i] = std::fabs((y * 16 + j) * 4.0f - 384) < 24;
				tiles.push_back(d);
			}
		s.setSurface({ 0.0f }, tiles);
		const float f = run(s, t, 220, 2, 10);
		idle(s, t, 1);
		check(f > 0.4f && thickest(s) > 0.1f, "foam keeps to a narrow channel", thickest(s));
		idle(s, t, 40);
		check(thickest(s) == 0 && s.stats().tiles == 0, "...and goes there too", thickest(s));
	}
	{
		wave::Sim s; pool(s); double t = 1;
		s.settings.foam = 3;
		s.advance(t);
		for (int i = 0; i < 600; ++i) {
			s.addFoam(0, 100 + i % 560, 384, 48, 1.0f);
			t += 1.0 / 60; s.advance(t);
		}
		check(thickest(s) > 0.5f && thickest(s) <= 1.0f, "a flood of foam is capped and stays in range", thickest(s));
		s.settings.foam = 0;
		t += 0.1; s.advance(t);
		check(thickest(s) == 0, "...and switching foam off clears it", thickest(s));
	}
	{
		wave::Sim s; pool(s); double t = 1;
		s.advance(t);
		s.addImpulse(0, 384, 384, 12, 8);
		float f = 0;
		for (int i = 0; i < 60; ++i) { t += 1.0 / 60; s.advance(t); f = std::max(f, thickest(s)); }
		check(f > 0.1f, "a hard hit breaks into foam", f);
	}
	{
		wave::Sim s; pool(s); double t = 1;
		s.advance(t);
		s.addImpulse(0, 384, 384, 0.4f, 6);
		float f = 0;
		for (int i = 0; i < 60; ++i) { t += 1.0 / 60; s.advance(t); f = std::max(f, thickest(s)); }
		check(f < 0.06f, "a gentle one next to none", f);
	}
	{
		wave::Sim s; pool(s); double t = 1;
		s.advance(t);
		s.addFoam(0, 384, 384, 16, 0.9f);
		t += 0.1; s.advance(t);
		check(thickest(s) > 0.6f, "a patch put down shows", thickest(s));
		const float first = total(s);
		idle(s, t, 2.5f);
		check(thickest(s) > 0.1f && thickest(s) < 0.8f && total(s) < first * 0.6f, "...is thinner after half its life", total(s) / first);
		idle(s, t, 20);
		check(thickest(s) == 0 && s.stats().tiles == 0, "...and gone later", thickest(s));
		s.settings.foam = 0;
		s.addFoam(0, 384, 384, 16, 0.9f);
		float f = run(s, t, 220, 1, 10);
		check(f == 0 && thickest(s) == 0, "with foam off there is none", f);
	}
	wakes();
	rate();
	large();
	kept();
	replayed();
	slept();
	sealed();
	bigThreads();
	threads();
	std::printf(fails ? "FAILED (%d)\n" : "PASSED\n", fails);
	return fails;
}
