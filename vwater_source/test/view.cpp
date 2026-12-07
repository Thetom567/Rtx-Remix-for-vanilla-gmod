// What is skipped when there is nothing to do: whether any water is in a view (it must never
// say no when some is), and that the ripple mesh is only made again when it would differ.
// (No graphics.)
#include "../water.h"

#include <chrono>
#include <cmath>
#include <cstdio>

namespace {

int fails = 0;
void check(bool ok, const char* what, double got) {
	std::printf("%s %-60s %.3f\n", ok ? "ok  " : "FAIL", what, got);
	if (!ok) ++fails;
}

// A view from (x, y, z) turned by yaw and pitched up by pitch (degrees), 90 wide, 16:9.
water::Frustum look(float x, float y, float z, float yaw, float pitch) {
	const float a = yaw * 3.14159265f / 180, p = pitch * 3.14159265f / 180;
	const float c = std::cos(a), s = std::sin(a), cp = std::cos(p), sp = std::sin(p);
	return { { x, y, z }, { c * cp, s * cp, sp }, { s, -c, 0 }, { -c * sp, -s * sp, cp }, 1.0f, 9.0f / 16.0f };
}

bool inView(const water::Frustum& v, float x, float y, float z) {
	const float d[3] = { x - v.eye[0], y - v.eye[1], z - v.eye[2] };
	float f = 0, r = 0, u = 0;
	for (int k = 0; k < 3; ++k) { f += d[k] * v.fwd[k]; r += d[k] * v.right[k]; u += d[k] * v.up[k]; }
	return f > 0.1f && std::fabs(r) <= f * v.tanH && std::fabs(u) <= f * v.tanV;
}

// The ripple mesh is the last of a frame's while tiles ripple.
const water::Mesh* ripples() {
	auto f = water::frame();
	return water::stats().tiles > 0 ? f->meshes.back().get() : nullptr;
}

}  // namespace

int main() {
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	// ---- views of a 640 x 640 pool from (0, 0) at height 0
	water::setSurface({ 0.0f }, { { water::Poly { 0, 0, 640, 0, 640, 640, 0, 640 } } });
	check(water::visible(look(-100, 320, 80, 0, -20)), "water ahead is in view", 1);
	check(!water::visible(look(-300, 320, 80, 180, 0)), "...turned away it is not", 0);
	check(water::visible(look(320, 320, 80, 0, -89)), "straight down onto it", 1);
	check(!water::visible(look(320, 320, 200, 0, 89)), "...and straight up, not", 0);
	check(!water::visible(look(-500, 320, 80, 90, 0)), "off to one side, not", 0);
	{
		// never "no" while any point of the water is in the view
		unsigned seed = 1;
		auto rnd = [&](float lo, float hi) { seed = seed * 1103515245u + 12345u; return lo + (hi - lo) * ((seed >> 8) & 0xFFFF) / 65535.0f; };
		int missed = 0, seen = 0, skipped = 0;
		for (int i = 0; i < 4000; ++i) {
			const water::Frustum v = look(rnd(-900, 1500), rnd(-900, 1500), rnd(1, 600), rnd(0, 360), rnd(-89, 89));
			bool any = false;
			for (int y = 0; y <= 80 && !any; ++y)
				for (int x = 0; x <= 80 && !any; ++x) any = inView(v, x * 8.0f, y * 8.0f, 0);
			const bool says = water::visible(v);
			if (any) ++seen;
			if (any && !says) ++missed;
			if (!says) ++skipped;
		}
		check(missed == 0 && seen > 200, "never says no while water is in view (4000 views)", missed);
		check(skipped > 800, "...and does say no for many without", skipped);
	}

	// ---- the ripple mesh
	water::setSurface({ 0.0f }, { { water::Poly { -1024, -1024, 1024, -1024, 1024, 1024, -1024, 1024 } } });
	water::View view { 0, 0, 200, 0, 0, -1, -1, 16, 60000, 600, 3000 };
	double t = 1;
	water::updateNow(t, view);
	for (int i = 0; i < 40; ++i) {
		if (i % 4 == 0) water::queueImpulse(0, -200.0f + i * 10, 0, 3, 24);
		t += 1.0 / 60;
		water::updateNow(t, view);
	}
	check(ripples() != nullptr, "waves make a ripple mesh", water::stats().tiles);
	const water::Mesh* was = ripples();
	const size_t verts = was->v.size();
	auto keep = water::frame();  // (held, so that a new mesh cannot reuse the old one's address)
	water::updateNow(t, view);
	check(water::stats().simSteps == 0 && ripples() == was, "no step: the mesh is kept", water::stats().simSteps);
	check(water::stats().verts == int(verts), "...and still counted", water::stats().verts);
	water::View turned = view;
	turned.fx = 0.001f;
	water::updateNow(t, turned);
	check(ripples() == was, "...also when the view moves a little", 0);
	t += 1.0 / 60;
	water::updateNow(t, view);
	check(water::stats().simSteps > 0 && ripples() != was, "a step makes a new one", water::stats().simSteps);

	keep = water::frame(); was = ripples();
	water::View far = view;
	far.nearD = 1;  // everything is now far off: drawn coarser
	water::updateNow(t, far);
	check(water::stats().simSteps == 0 && ripples() != was && ripples()->v.size() < was->v.size(),
	      "a change of detail makes a new one, step or not", double(ripples()->v.size()));

	keep = water::frame(); was = ripples();
	water::View away = view;
	away.fz = 0; away.fx = 1; away.cosView = 0.7f;  // only the tiles ahead
	water::updateNow(t, away);
	check(ripples() != was, "...and so does a change of the tiles drawn", water::stats().tiles);

	water::updateNow(t, view);
	const int inView = water::stats().tiles;
	water::View cut = view;
	cut.farD = 1;  // a distance asked for: nothing is that near
	water::updateNow(t, cut);
	check(water::stats().tiles < inView, "a distance limit leaves tiles flat", water::stats().tiles);
	water::View open = view;
	open.farD = 0;  // none asked for: all in view
	water::updateNow(t, open);
	check(water::stats().tiles == inView && inView > 0, "no limit of distance draws all in view", water::stats().tiles);

	water::updateNow(t, view);
	keep = water::frame(); was = ripples();
	float deep[water::kDepthCells * water::kDepthCells];
	for (float& d : deep) d = 40;
	for (const water::TileRef& r : water::tiles()) water::setDepth(r.plane, r.gx, r.gy, deep);
	water::applyDepth();
	water::updateNow(t, view);
	check(water::stats().simSteps == 0 && ripples() != was && ripples()->v[0].depth > 30, "new depths make a new one",
	      ripples()->v[0].depth);

	// what an update costs with and without something new
	double with = 0, without = 0;
	for (int i = 0; i < 60; ++i) {
		if (i % 4 == 0) water::queueImpulse(0, -200.0f + i * 7, 60, 3, 24);
		t += 1.0 / 60;
		water::updateNow(t, view);
		with += water::stats().ms;
		water::updateNow(t, view);
		without += water::stats().ms;
	}
	std::printf("info %d tiles, %d vertices: %.3f ms an update with a step, %.3f without\n", water::stats().tiles,
	            water::stats().verts, with / 60, without / 60);

	// how many tiles are simulated at once: a limit, or none
	{
		auto spread = [&](double limit) {
			water::clearRipples();
			water::WaveSettings w { NAN, NAN, NAN, NAN, limit, NAN, NAN, NAN, NAN };
			water::setWaves(w);
			for (int gy = 0; gy < 12; ++gy)
				for (int gx = 0; gx < 12; ++gx) water::queueImpulse(0, -900.0f + gx * 150, -900.0f + gy * 150, 3, 24);
			for (int i = 0; i < 6; ++i) {
				t += 1.0 / 60;
				water::updateNow(t, view);
			}
			return water::stats().simTiles;
		};
		const int limited = spread(20), unlimited = spread(0);
		check(limited <= 20, "a limit of tiles holds", limited);
		check(unlimited > 60, "0 is no limit of tiles", unlimited);
	}

	water::clearRipples();
	water::updateNow(t, view);
	check(water::stats().tiles == 0 && water::stats().verts == 0, "cleared, nothing ripples", water::stats().tiles);
	water::destroyAll();
	check(!water::visible(look(-100, 320, 80, 0, -20)), "no water, nothing in view", 0);
	std::printf(fails ? "FAILED (%d)\n" : "PASSED\n", fails);
	return fails;
}
