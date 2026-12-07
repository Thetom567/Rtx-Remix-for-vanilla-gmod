// The depth and shore distance the surface's vertices carry, and that its meshes still cover
// the water exactly. (No graphics.)
#include "../water.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <utility>

namespace {

int fails = 0;
void check(bool ok, const char* what, double got) {
	std::printf("%s %-60s %.3f\n", ok ? "ok  " : "FAIL", what, got);
	if (!ok) ++fails;
}

constexpr int kSide = 10;             // tiles
constexpr float kSize = kSide * 64;   // a square pool from (0, 0)

// A beach rising out of the water below x = 128, and a rock.
float floorDepth(float x, float y) {
	if (std::fabs(x - 448) < 16 && std::fabs(y - 320) < 16) return 0;
	return std::max(0.0f, (x - 128) * 0.5f);
}

struct Look {
	double area = 0, wrong = 0, spread = 0;  // covered; wound the wrong way; disagreeing vertices
	int verts = 0, bad = 0;
	std::map<std::pair<int, int>, std::pair<float, float>> at;  // position -> depth, shore
};

Look look() {
	Look l;
	auto f = water::frame();
	for (const auto& m : f->meshes) {
		for (const water::Vertex& v : m->v) {
			++l.verts;
			bool ok = std::isfinite(v.depth) && std::isfinite(v.shore) && (v.depth == -1 || v.depth >= -1) && v.shore >= 0 && v.shore <= water::kShoreFar;
			if (!ok) ++l.bad;
			auto k = std::make_pair(int(std::lround(v.x * 16)), int(std::lround(v.y * 16)));
			auto it = l.at.find(k);
			if (it == l.at.end()) l.at[k] = { v.depth, v.shore };
			else l.spread = std::max({ l.spread, double(std::fabs(it->second.first - v.depth)), double(std::fabs(it->second.second - v.shore)) });
		}
		for (size_t i = 0; i + 2 < m->idx.size(); i += 3) {
			const water::Vertex &a = m->v[m->idx[i]], &b = m->v[m->idx[i + 1]], &c = m->v[m->idx[i + 2]];
			double z = (double(b.x) - a.x) * (double(c.y) - a.y) - (double(b.y) - a.y) * (double(c.x) - a.x);
			l.area += std::fabs(z) / 2;
			if (z > 0.01) l.wrong += z / 2;  // clockwise from above is negative
		}
	}
	return l;
}

float depthAt(const Look& l, float x, float y) {
	auto it = l.at.find({ int(x * 16), int(y * 16) });
	return it == l.at.end() ? -999.0f : it->second.first;
}
float shoreAt(const Look& l, float x, float y) {
	auto it = l.at.find({ int(x * 16), int(y * 16) });
	return it == l.at.end() ? -999.0f : it->second.second;
}

void give(int gx, int gy) {
	float d[64];
	for (int j = 0; j < 8; ++j)
		for (int i = 0; i < 8; ++i) d[j * 8 + i] = floorDepth(gx * 64 + (i + 0.5f) * 8, gy * 64 + (j + 0.5f) * 8);
	water::setDepth(0, gx, gy, d);
}

}  // namespace

int main() {
	water::setSurface({ 0.0f }, { { water::Poly { 0, 0, kSize, 0, kSize, kSize, 0, kSize } } });
	check(water::tiles().size() == kSide * kSide, "lists the surface's tiles", double(water::tiles().size()));
	Look l = look();
	check(std::fabs(l.area - kSize * kSize) < 1, "covers the water exactly", l.area);
	check(l.wrong == 0 && l.bad == 0, "wound and valued properly", l.wrong + l.bad);
	check(depthAt(l, 0, 0) == -1, "before the survey the depth is unknown", depthAt(l, 0, 0));
	check(shoreAt(l, 0, 320) == 0, "the wall is land", shoreAt(l, 0, 320));
	check(std::fabs(shoreAt(l, 16, 320) - 16) < 0.01f, "...16 units off it", shoreAt(l, 16, 320));
	check(shoreAt(l, 320, 320) == -999 || shoreAt(l, 320, 320) == 64, "open water is far from it", shoreAt(l, 320, 320));
	const int plain = l.verts;

	// half the tiles first: what is known must not leak into what is not
	for (int gy = 0; gy < kSide; ++gy)
		for (int gx = 0; gx < 5; ++gx) give(gx, gy);
	water::applyDepth();
	l = look();
	check(depthAt(l, 576, 576) == -1, "tiles not surveyed stay unknown", depthAt(l, 576, 576));
	for (int gy = 0; gy < kSide; ++gy)
		for (int gx = 5; gx < kSide; ++gx) give(gx, gy);
	water::applyDepth();
	l = look();
	check(std::fabs(l.area - kSize * kSize) < 1, "still covers the water exactly", l.area);
	check(l.wrong == 0 && l.bad == 0, "still wound and valued properly", l.wrong + l.bad);
	check(l.spread < 0.01, "vertices that meet agree", l.spread);
	check(std::fabs(depthAt(l, 256, 64) - 64) < 0.01f, "depth follows the floor", depthAt(l, 256, 64));
	check(std::fabs(depthAt(l, 640, 640) - 254) < 4.1f, "...to the far corner", depthAt(l, 640, 640));
	check(depthAt(l, 64, 320) == 0, "the beach has none", depthAt(l, 64, 320));
	check(shoreAt(l, 128, 320) == 0, "the water's edge on the beach is land's", shoreAt(l, 128, 320));
	check(std::fabs(shoreAt(l, 152, 320) - 24) < 0.01f, "...24 units out", shoreAt(l, 152, 320));
	check(shoreAt(l, 320, 192) == 64 || shoreAt(l, 320, 192) == -999, "open water is far from land", shoreAt(l, 320, 192));
	check(shoreAt(l, 448, 320) == 0, "the rock is land", shoreAt(l, 448, 320));
	check(std::fabs(shoreAt(l, 480, 320) - 16) < 0.01f, "...16 units off it", shoreAt(l, 480, 320));
	check(std::fabs(shoreAt(l, 480, 352) - std::hypot(16.0f, 16.0f)) < 0.01f, "...and off its corner", shoreAt(l, 480, 352));
	check(l.verts > plain, "finer where it matters", l.verts);
	// an even slope away from land needs no more than the corners of each tile
	check(depthAt(l, 224, 96) == -999 && depthAt(l, 288, 544) == -999, "...and only there", l.verts);

	float bad[64];
	for (float& v : bad) v = NAN;
	check(!water::setDepth(0, 50, 50, bad) && !water::setDepth(3, 0, 0, bad), "refuses tiles the surface lacks", 0);
	water::setDepth(0, 8, 8, bad);
	water::applyDepth();
	l = look();
	check(l.bad == 0 && depthAt(l, 544, 544) == -1, "a depth that is not a number is unknown", depthAt(l, 544, 544));
	give(8, 8);
	water::applyDepth();

	// rippling tiles carry the same values
	water::View view { 150, -100, 170, 0, 0.9f, -0.43f, 0.2f, 16, 60000, 900, 5000 };
	double t = 1;
	water::updateNow(t, view);
	water::queueImpulse(0, 150, 320, 7, 14);
	for (int i = 0; i < 40; ++i) water::updateNow(t += 1.0 / 60, view);
	l = look();
	check(water::stats().tiles > 0, "waves over the beach", water::stats().tiles);
	check(std::fabs(l.area - kSize * kSize) < 1 && l.wrong == 0 && l.bad == 0, "...covering the water exactly", l.area);
	check(std::fabs(depthAt(l, 192, 320) - 32) < 0.5f && std::fabs(shoreAt(l, 152, 320) - 24) < 0.01f, "...with its depth and shore", depthAt(l, 192, 320));

	// a surface with slanted edges: cells cut by them
	water::setSurface({ 0.0f }, { { water::Poly { 0, 0, 500, 40, 230, 470 } } });
	const double tri = std::fabs(500.0 * 470 - 40.0 * 230) / 2;
	l = look();
	check(std::fabs(l.area - tri) < 2 && l.wrong < 0.5 && l.bad == 0, "a slanted pool is covered exactly", l.area - tri);

	water::destroyAll();
	check(water::tiles().empty(), "nothing is left", double(water::tiles().size()));
	water::applyDepth();
	std::printf(fails ? "FAILED (%d)\n" : "PASSED\n", fails);
	return fails;
}
