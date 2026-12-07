// The waves' push on floating things: other things' waves move them, their own never do.
// Boxes float in a pool, bobbing and braked roughly as the game's physics has it, their
// shapes pushing the water; pushes are asked for 20 times a second, as the addon does.
// (No graphics.)
#include "../water.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {

int fails = 0;
void check(bool ok, const char* what, float got) {
	std::printf("%s %-60s %.3f\n", ok ? "ok  " : "FAIL", what, got);
	if (!ok) ++fails;
}

// A box, w x l in plan, from z0 to z1.
std::vector<float> shape(float w, float l, float z0, float z1) {
	float a = w / 2, b = l / 2;
	const float c[8][3] = { { -a, -b, z0 }, { a, -b, z0 }, { a, b, z0 }, { -a, b, z0 }, { -a, -b, z1 }, { a, -b, z1 }, { a, b, z1 }, { -a, b, z1 } };
	const int f[12][3] = { { 0, 1, 2 }, { 0, 2, 3 }, { 4, 5, 6 }, { 4, 6, 7 }, { 0, 1, 5 }, { 0, 5, 4 }, { 1, 2, 6 }, { 1, 6, 5 }, { 2, 3, 7 }, { 2, 7, 6 }, { 3, 0, 4 }, { 3, 4, 7 } };
	std::vector<float> v;
	for (auto& t : f)
		for (int i : t) v.insert(v.end(), c[i], c[i] + 3);
	return v;
}

struct Box {
	float x, y, z = 0, vx = 0, vy = 0, vz = 0, half = 16;
	water::Push push;
};

struct Result {
	float speed = 0;     // the fastest box at the end
	float bob = 0;       // the furthest any box went from its rest height (after the first second)
	float lateBob = 0;   // ...in the last two seconds
};

struct Pool {
	double t = 0;
	water::View view { 0, 0, 200, 0, 0, -1, -1, 16, 60000, 600, 3000 };
	Pool() {
		water::destroyAll();
		water::setSurface({ 0.0f }, { { water::Poly { -1024, -1024, 1024, -1024, 1024, 1024, -1024, 1024 } } });
		water::setShape(1, { shape(32, 32, -8, 8) });
	}
	// a mover: something that gets about by itself (a swimmer, a boat), at a steady speed
	bool mover = false;
	float mx = 0, my = 0, mvx = 0;
	float pushed = 0;  // the strongest push seen
	// damp: how strongly the water brakes the boxes (vertical, across), 1/s
	Result run(std::vector<Box>& boxes, float seconds, bool push, float upDamp, float drag) {
		Result r;
		const int frames = int(seconds * 60);
		for (int f = 0; f < frames; ++f) {
			t += 1.0 / 60;
			std::vector<wave::BodyInput> bodies;
			for (size_t i = 0; i < boxes.size(); ++i) {
				wave::BodyInput b;
				b.id = int(i) + 1; b.shape = 1;
				wave::Mat34 m = { { { 1, 0, 0, boxes[i].x }, { 0, 1, 0, boxes[i].y }, { 0, 0, 1, boxes[i].z } } };
				b.parts = { m };
				bodies.push_back(b);
			}
			if (mover) {
				mx += mvx / 60;
				wave::BodyInput b;
				b.id = 1000; b.shape = 1; b.moves = true;
				wave::Mat34 m = { { { 1, 0, 0, mx }, { 0, 1, 0, my }, { 0, 0, 1, 0 } } };
				b.parts = { m };
				bodies.push_back(b);
			}
			water::queueBodies(t, bodies);
			water::updateNow(t, view);
			if (f % 3 == 0 && push) {
				std::vector<water::Floater> in;
				for (const Box& b : boxes) in.push_back({ 0, b.x, b.y, b.half, b.half });
				std::vector<water::Push> out;
				if (!water::pushes(in, out)) { std::printf("FAIL the waves were busy\n"); ++fails; }
				for (size_t i = 0; i < boxes.size(); ++i) {
					boxes[i].push = out[i];
					pushed = std::max(pushed, std::hypot(out[i].ax, out[i].ay));
					for (float l : out[i].lift) pushed = std::max(pushed, std::fabs(l));
				}
			}
			const float dt = 1.0f / 60;
			for (Box& b : boxes) {
				const water::Push& p = b.push;
				const float lift = (p.lift[0] + p.lift[1] + p.lift[2] + p.lift[3]) / 4;
				b.vx += (p.ax - drag * b.vx) * dt;
				b.vy += (p.ay - drag * b.vy) * dt;
				b.vz += (lift - 75 * b.z - upDamp * b.vz) * dt;  // the game's buoyancy: a spring
				b.x += b.vx * dt;
				b.y += b.vy * dt;
				b.z += b.vz * dt;
				if (f >= 60) r.bob = std::max(r.bob, std::fabs(b.z));
				if (f >= frames - 120) r.lateBob = std::max(r.lateBob, std::fabs(b.z));
			}
		}
		for (const Box& b : boxes) r.speed = std::max(r.speed, std::sqrt(b.vx * b.vx + b.vy * b.vy));
		return r;
	}
};

}  // namespace

int main() {
	// the water's own damping as the game has it, and much weaker, to be safe
	const float damps[2][2] = { { 2.0f, 1.0f }, { 0.5f, 0.25f } };
	for (const auto& d : damps) {
		std::printf("-- damping %.2f up, %.2f across\n", d[0], d[1]);
		{  // alone, bobbing and shoved: nothing of its own comes back to it
			Pool pool;
			std::vector<Box> b = { { -600, 0, 6 } };
			b[0].vx = 60;
			Result r = pool.run(b, 30, true, d[0], d[1]);
			check(pool.pushed == 0, "a box alone is never pushed by its own waves: strongest", pool.pushed);
			check(r.speed < 1.0f, "...and comes to rest: speed", r.speed);
		}
		{  // a splash beside it
			Pool pool;
			std::vector<Box> b = { { 0, 0 } };
			pool.run(b, 1, true, d[0], d[1]);
			water::queueImpulse(0, -90, 0, 7, 20);
			Result r = pool.run(b, 6, true, d[0], d[1]);
			std::printf("     splash: moved %.2f, bobbed %.2f, strongest push %.1f\n", b[0].x, r.bob, pool.pushed);
			check(b[0].x > 4, "a splash pushes a box away", b[0].x);
			check(std::fabs(b[0].y) < b[0].x * 0.25f + 1, "...straight away from it: sideways", b[0].y);
			check(r.bob > 0.4f && r.bob < 12, "...and rocks it", r.bob);
			r = pool.run(b, 20, true, d[0], d[1]);
			check(r.speed < 1.5f && r.lateBob < 0.5f, "...after which it settles: bob", r.lateBob);
		}
		{  // a splash that does not carry (a floating thing's own bobbing, spray)
			Pool pool;
			std::vector<Box> b = { { 0, 0 } };
			pool.run(b, 1, true, d[0], d[1]);
			water::queueImpulse(0, -90, 0, 7, 20, false);
			pool.run(b, 4, true, d[0], d[1]);
			check(pool.pushed == 0, "a splash that does not carry pushes nothing", pool.pushed);
		}
		{  // something swimming past
			Pool pool;
			std::vector<Box> b = { { 0, 0 } };
			pool.mover = true;
			pool.mx = -300; pool.my = -70; pool.mvx = 100;
			Result r = pool.run(b, 6, true, d[0], d[1]);
			const float moved = std::hypot(b[0].x, b[0].y);
			std::printf("     passing: moved %.2f, bobbed %.2f, strongest push %.1f\n", moved, r.bob, pool.pushed);
			check(moved > 1 && r.bob > 0.2f, "something swimming past moves and rocks a box", moved);
		}
		{  // a crowd after a splash: all pushed, all settle
			Pool pool;
			std::vector<Box> b;
			for (int j = 0; j < 3; ++j)
				for (int i = 0; i < 3; ++i) b.push_back({ i * 52.0f, j * 52.0f });
			pool.run(b, 1, true, d[0], d[1]);
			water::queueImpulse(0, 52, -110, 7, 24);
			pool.run(b, 6, true, d[0], d[1]);
			Result r = pool.run(b, 30, true, d[0], d[1]);
			check(r.speed < 2.0f && r.lateBob < 0.5f, "nine boxes settle after a splash: speed", r.speed);
		}
		{  // asked again after a long silence: the old waves are gone
			Pool pool;
			std::vector<Box> b = { { 0, 0 } };
			pool.run(b, 1, true, d[0], d[1]);
			water::queueImpulse(0, -90, 0, 7, 20);
			pool.run(b, 13, false, d[0], d[1]);
			pool.pushed = 0;
			pool.run(b, 1, true, d[0], d[1]);
			check(pool.pushed == 0, "unasked, the pushing waves are let go", pool.pushed);
		}
	}
	std::printf("%s (%d failed)\n", fails ? "FAILED" : "PASSED", fails);
	return fails ? 1 : 0;
}
