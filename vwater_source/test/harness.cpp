// Offline check of the renderer: a tiled pool drawn with plain Direct3D 9 on a pure device,
// the water over it through render.cpp, waves from the simulation. Writes BMP screenshots.
//     harness.exe <output folder>
#define INITGUID
#include "../device.h"
#include "../render.h"
#include "scene.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

using namespace scn;
IDirect3DDevice9* volatile g_deviceSlot = nullptr;  // what device::findIn has to find
struct Holder { void* other[5]; IDirect3DDevice9* dev; };
Holder* volatile g_holder = nullptr;      // ...also one level down

}  // namespace

int main(int argc, char** argv) {
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	std::string out = argc > 1 ? argv[1] : ".";
	WNDCLASSA wc {}; wc.lpfnWndProc = DefWindowProcA; wc.lpszClassName = "h"; wc.hInstance = GetModuleHandleA(nullptr);
	RegisterClassA(&wc);
	HWND win = CreateWindowA("h", "h", WS_POPUP, 0, 0, W, H, nullptr, nullptr, wc.hInstance, nullptr);
	IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
	D3DPRESENT_PARAMETERS pp {};
	pp.Windowed = TRUE; pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.BackBufferFormat = D3DFMT_X8R8G8B8;
	pp.BackBufferWidth = W; pp.BackBufferHeight = H; pp.EnableAutoDepthStencil = TRUE; pp.AutoDepthStencilFormat = D3DFMT_D24S8;
	IDirect3DDevice9* d = nullptr;
	HRESULT hr = d3d->CreateDevice(0, D3DDEVTYPE_HAL, win, D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_PUREDEVICE, &pp, &d);
	if (FAILED(hr)) { std::printf("no device %08lx\n", hr); return 1; }
	g_deviceSlot = d;
	IDirect3DDevice9* found = device::findIn(GetModuleHandleA(nullptr));
	std::printf("device search: %s\n", found == g_deviceSlot ? "found" : "NOT FOUND");
	int fails = found == g_deviceSlot ? 0 : 1;
	g_holder = new Holder { {}, d };
	g_deviceSlot = nullptr;
	found = device::findIn(GetModuleHandleA(nullptr));
	std::printf("device search, indirect: %s\n", found == d ? "found" : "NOT FOUND");
	if (found != d) ++fails;

	IDirect3DTexture9 *refr = nullptr, *refl = nullptr;
	d->CreateTexture(W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &refr, nullptr);
	d->CreateTexture(W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &refl, nullptr);
	IDirect3DSurface9 *back = nullptr, *refrS = nullptr, *reflS = nullptr;
	d->GetRenderTarget(0, &back); refr->GetSurfaceLevel(0, &refrS); refl->GetSurfaceLevel(0, &reflS);

	water::setSurface({ 0.0f }, { { water::Poly { -512, 0, 512, 0, 512, 1024, -512, 1024 } } });
	std::vector<V> world = scene();
	double t = 1.0;
	water::View view { 0, -150, 170, 0, 0.9f, -0.43f, 0.2f, 16, 60000, 900, 5000 };
	water::updateNow(t, view);
	water::queueImpulse(0, -120, 330, 7, 14);
	water::queueImpulse(0, 180, 520, 5, 10);
	// foam: three patches, thick to thin, and a box ploughing across the pool
	water::setShape(1, { std::vector<float> {
		-24, -24, -10, 24, -24, -10, 24, 24, -10, -24, -24, -10, 24, 24, -10, -24, 24, -10,
		-24, -24, 10, 24, -24, 10, 24, 24, 10, -24, -24, 10, 24, 24, 10, -24, 24, 10 } });
	for (int i = 0; i < 70; ++i) {
		t += 1.0 / 60;
		wave::BodyInput b;
		b.id = 1; b.shape = 1;
		b.parts = { wave::Mat34 { { { 1, 0, 0, -320 + 240.0f * i / 60 }, { 0, 1, 0, 190 }, { 0, 0, 1, 0 } } } };
		water::queueBodies(t, { b });
		if (i == 45) {
			water::queueFoam(0, 40, 110, 36, 1.0f);
			water::queueFoam(0, 170, 150, 36, 0.6f);
			water::queueFoam(0, 290, 200, 36, 0.3f);
		}
		water::updateNow(t, view);
	}
	water::Stats st = water::stats();
	std::printf("water: %d tiles, %d simulated, %d rippling, %d verts, %.2f ms\n", st.tilesTotal, st.simTiles, st.tiles, st.verts, st.ms);
	if (st.tiles <= 0 || st.verts <= 0) ++fails;

	auto pixels = [&] {
		std::vector<uint32_t> px(size_t(W) * H);
		IDirect3DSurface9* mem = nullptr;
		d->CreateOffscreenPlainSurface(W, H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &mem, nullptr);
		D3DLOCKED_RECT lr;
		if (mem && SUCCEEDED(d->GetRenderTargetData(back, mem)) && SUCCEEDED(mem->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
					px[y * W + x] = reinterpret_cast<const uint32_t*>(static_cast<char*>(lr.pBits) + y * lr.Pitch)[x] & 0xFFFFFF;
			mem->UnlockRect();
		}
		if (mem) mem->Release();
		return px;
	};
	// a shader that compiles wrongly paints black: nothing in these scenes is
	auto notBlack = [&](const char* name) {
		size_t black = 0;
		for (uint32_t c : pixels()) black += c == 0;
		if (black > 100) { std::printf("%s: %zu black pixels\n", name, black); ++fails; }
	};
	struct Shot { const char* name; float ey, ez, pitch; bool refraction, reflection, under; };
	const Shot shots[] = {
		{ "above", -150, 170, 0.45f, true, true, false },
		{ "above_noreflection", -150, 170, 0.45f, true, false, false },
		{ "fallback_blend", -150, 170, 0.45f, false, false, false },
		{ "under", 120, -50, -0.35f, true, false, true },
	};
	for (const Shot& s : shots) {
		render::DrawParams p;
		camera(p, 0, s.ey, s.ez, s.pitch, 1);
		p.time = float(t); p.reflectZ = 0; p.underwater = s.under; p.repeat = 256; p.strength = 0.6f;
		d->BeginScene();
		if (s.reflection) {
			// the mirrored view Lua renders with render.RenderView: angles (-p, y, -r) from the mirrored eye
			render::DrawParams m = p;
			m.eye[2] = -p.eye[2]; m.fwd[2] = -p.fwd[2]; m.up[1] = -p.up[1];
			d->SetRenderTarget(0, reflS);
			d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFF7090C0, 1, 0);
			std::vector<V> above;
			for (size_t i = 0; i + 2 < world.size(); i += 3)
				if (world[i].z >= 0 && world[i + 1].z >= 0 && world[i + 2].z >= 0) above.insert(above.end(), world.begin() + i, world.begin() + i + 3);
			drawScene(d, above, m);
			render::capture(d, render::kReflection);
			// the mask the shader reads: alpha only where something was drawn, colour untouched
			{
				IDirect3DSurface9* mem = nullptr;
				d->CreateOffscreenPlainSurface(W, H, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &mem, nullptr);
				D3DLOCKED_RECT lr;
				size_t drawn = 0, empty = 0, wrong = 0;
				if (mem && SUCCEEDED(d->GetRenderTargetData(reflS, mem)) && SUCCEEDED(mem->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
					for (int y = 0; y < H; ++y) {
						const uint32_t* row = reinterpret_cast<const uint32_t*>(static_cast<char*>(lr.pBits) + y * lr.Pitch);
						for (int x = 0; x < W; ++x) {
							const bool cleared = (row[x] & 0xFFFFFF) == 0x7090C0;
							const uint32_t a = row[x] >> 24;
							if (a == 255 && !cleared) ++drawn;
							else if (a == 0 && cleared) ++empty;
							else ++wrong;
						}
					}
					mem->UnlockRect();
				}
				if (mem) mem->Release();
				std::printf("reflection mask: %zu drawn, %zu empty, %zu wrong\n", drawn, empty, wrong);
				if (drawn < 1000 || empty < 1000 || wrong != 0) ++fails;
			}
			d->SetRenderTarget(0, back);
		}
		d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFF7090C0, 1, 0);
		drawScene(d, world, p);
		if (s.refraction) {
			d->StretchRect(back, nullptr, refrS, nullptr, D3DTEXF_NONE);
			d->SetRenderTarget(0, refrS);
			render::capture(d, render::kRefraction);
			d->SetRenderTarget(0, back);
		}
		render::draw(d, *water::frame(), p);
		// the fixed-function state must be back: this marker is drawn with it
		d->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
		d->EndScene();
		render::Info info = render::info();
		std::printf("%s: draws %d, refraction %d, reflection %d, error '%s'\n", s.name, info.draws, info.refraction,
		            info.reflection, info.error.c_str());
		if (!info.error.empty() || info.draws <= 0 || info.refraction != s.refraction || info.reflection != s.reflection) ++fails;
		if (!save(d, out + "/" + s.name + ".bmp")) ++fails;
		notBlack(s.name);
	}
	// depth and shoreline foam over a sloping floor with a pillar, and the same without
	water::clearRipples();
	water::setSurface({ 0.0f }, { { water::Poly { -512, 0, 512, 0, 512, 1024, -512, 1024 } } });
	for (const water::TileRef& tile : water::tiles()) {
		float depth[64];
		for (int j = 0; j < 8; ++j)
			for (int i = 0; i < 8; ++i) {
				float x = tile.gx * 64 + (i + 0.5f) * 8, y = tile.gy * 64 + (j + 0.5f) * 8;
				depth[j * 8 + i] = beachPillar(x, y) ? 0.0f : std::fmax(0.0f, -beachFloor(x, y));
			}
		if (!water::setDepth(tile.plane, tile.gx, tile.gy, depth)) ++fails;
	}
	water::applyDepth();
	water::updateNow(t += 1.0 / 60, view);
	std::vector<V> shore = beach();
	for (int k = 0; k < 3; ++k) {
		const char* name = k == 0 ? "beach" : k == 1 ? "beach_off" : "beach_under";
		render::DrawParams p;
		camera(p, -90, -200, 250, 0.52f, 1);
		if (k == 2) camera(p, -90, 60, -40, -0.25f, 1);
		p.time = 3.0f; p.repeat = 256; p.strength = 0.35f; p.useReflection = false; p.underwater = k == 2;
		if (k == 1) { p.useDepth = false; p.shoreFoam = 0; }
		d->BeginScene();
		d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFF7090C0, 1, 0);
		drawScene(d, shore, p);
		d->StretchRect(back, nullptr, refrS, nullptr, D3DTEXF_NONE);
		d->SetRenderTarget(0, refrS);
		render::capture(d, render::kRefraction);
		d->SetRenderTarget(0, back);
		render::draw(d, *water::frame(), p);
		d->EndScene();
		render::Info info = render::info();
		std::printf("%s: draws %d, error '%s'\n", name, info.draws, info.error.c_str());
		if (!info.error.empty() || info.draws <= 0) ++fails;
		if (!save(d, out + "/" + name + ".bmp")) ++fails;
		notBlack(name);
	}
	// looking from under water: sky where nothing was drawn, the surface in haze, then the
	// wavering view with the sun's shafts
	water::setSurface({ 0.0f }, { { water::Poly { -512, 0, 512, 0, 512, 1024, -512, 1024 } } });
	water::queueImpulse(0, -60, 300, 9, 20);
	water::queueImpulse(0, 150, 420, 7, 14);
	for (int i = 0; i < 40; ++i) water::updateNow(t += 1.0 / 60, view);
	auto brightness = [](uint32_t c) { return int((c >> 16) & 255) + int((c >> 8) & 255) + int(c & 255); };
	for (int k = 0; k < 2; ++k) {
		const char* name = k == 0 ? "underwater" : "underwater_up";
		render::DrawParams p;
		camera(p, 0, 80, -70, k == 0 ? -0.28f : -0.95f, 1);
		p.time = 4.2f; p.repeat = 256; p.strength = 0.6f; p.useReflection = false; p.underwater = true;
		p.fogColor[0] = 0.09f; p.fogColor[1] = 0.23f; p.fogColor[2] = 0.27f;
		p.fogStart = 0; p.fogEnd = 1100; p.fogDensity = 1;
		p.surfaceZ = 0; p.wobble = 1; p.rays = 1;
		const uint32_t haze = 0x173B45;
		auto view3d = [&] {
			d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFF000000 | haze, 1, 0);
			drawScene(d, world, p);
		};
		d->BeginScene();
		view3d();
		d->EndScene();
		const std::vector<uint32_t> before = pixels();
		d->BeginScene();
		render::drawSky(d, p);
		d->EndScene();
		const std::vector<uint32_t> sky = pixels();
		size_t filled = 0, spoiled = 0;
		for (size_t i = 0; i < before.size(); ++i) {
			if (sky[i] == before[i]) continue;
			if (before[i] == haze) ++filled;
			else ++spoiled;
		}
		std::printf("%s sky: %zu filled, %zu drawn things changed\n", name, filled, spoiled);
		if (filled < 1000 || spoiled != 0) ++fails;

		d->BeginScene();
		d->StretchRect(back, nullptr, refrS, nullptr, D3DTEXF_NONE);
		d->SetRenderTarget(0, refrS);
		render::capture(d, render::kRefraction);
		d->SetRenderTarget(0, back);
		render::draw(d, *water::frame(), p);
		d->EndScene();
		const std::vector<uint32_t> plain = pixels();
		size_t covered = 0, black = 0;
		for (size_t i = 0; i < plain.size(); ++i) {
			covered += plain[i] != sky[i];
			black += plain[i] == 0;
		}
		std::printf("%s surface: %zu pixels, %zu black\n", name, covered, black);
		if (covered < 100000 || black > 100) ++fails;
		if (!save(d, out + "/" + name + "_plain.bmp")) ++fails;
		auto after = [&](float wobble, float rays) {
			render::DrawParams q = p;
			q.wobble = wobble; q.rays = rays;
			d->StretchRect(back, nullptr, refrS, nullptr, D3DTEXF_NONE);
			d->SetRenderTarget(0, refrS);
			render::capture(d, render::kScene);
			d->SetRenderTarget(0, back);
			d->BeginScene();
			render::drawUnderwater(d, q);
			d->EndScene();
			return pixels();
		};
		auto restore = [&] {
			d->StretchRect(refrS, nullptr, back, nullptr, D3DTEXF_NONE);
		};
		// with nothing asked for, the picture comes out as it went in
		const std::vector<uint32_t> same = after(0, 0);
		size_t off = 0;
		for (size_t i = 0; i < plain.size(); ++i) off += same[i] != plain[i];
		save(d, out + "/" + name + "_idle.bmp");
		const std::vector<uint32_t> lit = after(0, 1);
		size_t brighter = 0, darker = 0;
		for (size_t i = 0; i < plain.size(); ++i) {
			brighter += brightness(lit[i]) > brightness(plain[i]) + 6;
			darker += brightness(lit[i]) < brightness(plain[i]);
		}
		restore();
		const std::vector<uint32_t> bent = after(1, 0);
		size_t moved = 0;
		for (size_t i = 0; i < plain.size(); ++i) moved += bent[i] != plain[i];
		restore();
		after(1, 1);
		render::Info info = render::info();
		std::printf("%s: %zu off when idle, shafts %zu brighter %zu darker, %zu moved, error '%s'\n", name, off,
		            brighter, darker, moved, info.error.c_str());
		if (!info.error.empty() || off != 0 || brighter < 1000 || darker != 0 || moved < 1000) ++fails;
		if (!save(d, out + "/" + name + ".bmp")) ++fails;
		// the pass lets its capture go: a second one without a new capture does nothing
		const std::vector<uint32_t> once = pixels();
		d->BeginScene();
		render::drawUnderwater(d, p);
		d->EndScene();
		if (pixels() != once) { std::printf("%s: a stale capture was drawn\n", name); ++fails; }
	}
	// capturing the back buffer must not count
	render::capture(d, render::kRefraction);
	d->BeginScene(); render::DrawParams p; camera(p, 0, -150, 170, 0.45f, 1); render::draw(d, *water::frame(), p); d->EndScene();
	if (render::info().refraction) { std::printf("back buffer was captured\n"); ++fails; }
	// the pixels the water shows are counted: some in the open, none behind the world
	uint32_t number = 100;
	auto frames = [&](int count, float depth) {  // depth 0: something in front of everything
		render::DrawParams q; camera(q, 0, -150, 170, 0.45f, 1);
		for (int i = 0; i < count; ++i) {
			d->BeginScene();
			d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFF000000, depth, 0);
			q.query = ++number;
			render::draw(d, *water::frame(), q);
			d->EndScene();
			d->Present(nullptr, nullptr, nullptr, nullptr);
			Sleep(5);
		}
	};
	auto counted = [&](const char* what, bool ok) {
		std::printf("%s %s (hidden since %u, at %u)\n", ok ? "ok  " : "FAIL", what, unsigned(render::hiddenSince()), unsigned(number));
		if (!ok) ++fails;
	};
	frames(20, 1);
	counted("water in the open is not hidden", render::hiddenSince() == 0);
	frames(20, 0);
	counted("water behind the world is", render::hiddenSince() == 121);
	frames(8, 1);
	counted("...until it shows again", render::hiddenSince() == 0);
	frames(20, 0);
	++number;
	frames(1, 0);
	counted("after frames left out, nothing is known", render::hiddenSince() == 0);
	frames(10, 0);
	render::forgetSeen();
	counted("...nor once forgotten", render::hiddenSince() == 0);
	frames(2, 0);  // leaves a count on its way
	// nothing of the water's may block a device reset
	refrS->Release(); reflS->Release(); refr->Release(); refl->Release(); back->Release();
	hr = d->Reset(&pp);
	std::printf("device reset: %08lx\n", hr);
	if (FAILED(hr)) ++fails;
	d->BeginScene(); d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFF000000, 1, 0);
	render::draw(d, *water::frame(), p); d->EndScene();
	if (render::info().draws <= 0) ++fails;
	++number;
	frames(20, 0);
	counted("counting works after the reset", render::hiddenSince() != 0);
	frames(8, 1);
	counted("...both ways", render::hiddenSince() == 0);
	render::forgetSeen();
	water::destroyAll();
	d->Release();
	d3d->Release();
	std::printf(fails ? "FAILED (%d)\n" : "PASSED\n", fails);
	return fails;
}
