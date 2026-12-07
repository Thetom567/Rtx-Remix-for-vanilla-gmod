// A tiled pool drawn with plain Direct3D 9, shared by the tests. GPL-2.0 (see LICENSE).
#pragma once
#include "../render.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace scn {

constexpr int W = 1280, H = 720;

struct V { float x, y, z; DWORD c; };

void quad(std::vector<V>& out, V a, V b, V c, V d) {
	for (V v : { a, b, c, a, c, d }) out.push_back(v);
}

DWORD tone(int i, int j, DWORD a, DWORD b) { return ((i + j) & 1) ? a : b; }

std::vector<V> scene() {
	std::vector<V> v;
	const float S = 64;
	// pool floor (z = -96) and deck (z = 8) in checker tiles; pool spans -512..512 x 0..1024
	for (int i = -16; i < 16; ++i)
		for (int j = -6; j < 28; ++j) {
			float x = i * S, y = j * S;
			bool pool = i >= -8 && i < 8 && j >= 0 && j < 16;
			float z = pool ? -96.0f : 8.0f;
			DWORD c = pool ? tone(i, j, 0xFFD8E4E0, 0xFF7FB6C2) : tone(i, j, 0xFFB09A86, 0xFF8C7A6A);
			quad(v, { x, y, z, c }, { x + S, y, z, c }, { x + S, y + S, z, c }, { x, y + S, z, c });
		}
	for (int i = -8; i < 8; ++i) {
		float x = i * S;
		DWORD c = tone(i, 0, 0xFF9CC4CC, 0xFF6F9FAA);
		quad(v, { x, 1024, -96, c }, { x + S, 1024, -96, c }, { x + S, 1024, 8, c }, { x, 1024, 8, c });
		float y = (i + 8) * S;
		quad(v, { -512, y, -96, c }, { -512, y + S, -96, c }, { -512, y + S, 8, c }, { -512, y, 8, c });
		quad(v, { 512, y, -96, c }, { 512, y + S, -96, c }, { 512, y + S, 8, c }, { 512, y, 8, c });
	}
	// coloured pillars behind the pool, to see them mirrored
	const DWORD cols[3] = { 0xFFD84030, 0xFFE8C020, 0xFF30A050 };
	for (int k = 0; k < 3; ++k) {
		float x = -360.0f + 360.0f * k, y = 1150;
		quad(v, { x, y, 8, cols[k] }, { x + 100, y, 8, cols[k] }, { x + 100, y, 330, cols[k] }, { x, y, 330, cols[k] });
	}
	return v;
}

// The same pool with a floor that rises out of the water on one side, and a pillar.
float beachFloor(float x, float y) {
	float z = 40 - (x + 512 - 36 * std::sin(y / 90)) * 0.25f;
	return z > 24 ? 24 : z < -150 ? -150 : z;
}
bool beachPillar(float x, float y) { return x > 128 && x < 224 && y > 320 && y < 416; }

std::vector<V> beach() {
	std::vector<V> v;
	for (V q : scene())
		v.push_back(q);
	// drop the flat floor and the walls under the water
	std::vector<V> kept;
	for (size_t i = 0; i + 2 < v.size(); i += 3) {
		bool floor = v[i].z == -96 && v[i + 1].z == -96 && v[i + 2].z == -96;
		if (!floor) kept.insert(kept.end(), v.begin() + i, v.begin() + i + 3);
	}
	for (auto& q : kept)
		if (q.z == -96) q.z = -150;
	const float S = 32;
	for (int i = -16; i < 16; ++i)
		for (int j = 0; j < 32; ++j) {
			float x = i * S, y = j * S;
			bool dry = beachFloor(x + 16, y + 16) > -6;
			DWORD c = dry ? tone(i, j, 0xFFD9C79A, 0xFFC2AD80) : tone(i, j, 0xFFD8E4E0, 0xFF7FB6C2);
			quad(kept, { x, y, beachFloor(x, y), c }, { x + S, y, beachFloor(x + S, y), c },
			     { x + S, y + S, beachFloor(x + S, y + S), c }, { x, y + S, beachFloor(x, y + S), c });
		}
	const float px[5] = { 128, 224, 224, 128, 128 }, py[5] = { 320, 320, 416, 416, 320 };
	for (int k = 0; k < 4; ++k) {
		DWORD c = (k & 1) ? 0xFF8A6048 : 0xFFA07258;
		quad(kept, { px[k], py[k], -150, c }, { px[k + 1], py[k + 1], -150, c }, { px[k + 1], py[k + 1], 70, c }, { px[k], py[k], 70, c });
	}
	quad(kept, { 128, 320, 70, 0xFFB88A6C }, { 224, 320, 70, 0xFFB88A6C }, { 224, 416, 70, 0xFFB88A6C }, { 128, 416, 70, 0xFFB88A6C });
	return kept;
}

void camera(render::DrawParams& p, float ex, float ey, float ez, float pitch, float roll) {
	float c = std::cos(pitch), s = std::sin(pitch);
	p.eye[0] = ex; p.eye[1] = ey; p.eye[2] = ez;
	p.fwd[0] = 0; p.fwd[1] = c; p.fwd[2] = -s;
	p.right[0] = 1; p.right[1] = 0; p.right[2] = 0;
	p.up[0] = 0; p.up[1] = s * roll; p.up[2] = c * roll;
	p.fov = 90; p.aspect = float(W) / H; p.znear = 7; p.zfar = 28000;
}

void drawScene(IDirect3DDevice9* d, const std::vector<V>& v, const render::DrawParams& p) {
	float tanH = std::tan(p.fov * 0.5f * 3.14159265f / 180.0f), tanV = tanH / p.aspect, q = p.zfar / (p.zfar - p.znear);
	D3DMATRIX m {};
	float* a = &m.m[0][0];
	auto dot = [](const float* x, const float* y) { return x[0] * y[0] + x[1] * y[1] + x[2] * y[2]; };
	for (int r = 0; r < 3; ++r) { a[r * 4] = p.right[r] / tanH; a[r * 4 + 1] = p.up[r] / tanV; a[r * 4 + 2] = p.fwd[r] * q; a[r * 4 + 3] = p.fwd[r]; }
	a[12] = -dot(p.eye, p.right) / tanH; a[13] = -dot(p.eye, p.up) / tanV;
	a[14] = -dot(p.eye, p.fwd) * q - q * p.znear; a[15] = -dot(p.eye, p.fwd);
	D3DMATRIX id {}; id.m[0][0] = id.m[1][1] = id.m[2][2] = id.m[3][3] = 1;
	d->SetTransform(D3DTS_WORLD, &id); d->SetTransform(D3DTS_VIEW, &id); d->SetTransform(D3DTS_PROJECTION, &m);
	d->SetVertexShader(nullptr); d->SetPixelShader(nullptr);
	d->SetRenderState(D3DRS_LIGHTING, FALSE); d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
	d->SetRenderState(D3DRS_ZENABLE, TRUE); d->SetTexture(0, nullptr);
	d->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
	d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, UINT(v.size() / 3), v.data(), sizeof(V));
}

bool save(IDirect3DDevice9* d, const std::string& path) {
	IDirect3DSurface9 *back = nullptr, *mem = nullptr;
	d->GetRenderTarget(0, &back);
	d->CreateOffscreenPlainSurface(W, H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &mem, nullptr);
	if (FAILED(d->GetRenderTargetData(back, mem))) return false;
	D3DLOCKED_RECT lr;
	mem->LockRect(&lr, nullptr, D3DLOCK_READONLY);
	BITMAPFILEHEADER fh {}; BITMAPINFOHEADER ih {};
	fh.bfType = 0x4D42; fh.bfOffBits = sizeof fh + sizeof ih; fh.bfSize = fh.bfOffBits + W * H * 4;
	ih.biSize = sizeof ih; ih.biWidth = W; ih.biHeight = -H; ih.biPlanes = 1; ih.biBitCount = 32;
	FILE* f = std::fopen(path.c_str(), "wb");
	std::fwrite(&fh, sizeof fh, 1, f); std::fwrite(&ih, sizeof ih, 1, f);
	for (int y = 0; y < H; ++y) std::fwrite(static_cast<char*>(lr.pBits) + y * lr.Pitch, 4, W, f);
	std::fclose(f);
	mem->UnlockRect(); mem->Release(); back->Release();
	return true;
}

}  // namespace scn
