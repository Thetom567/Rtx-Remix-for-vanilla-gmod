// Vanilla Water: the Direct3D 9 renderer. GPL-2.0 (see LICENSE).
#include "render.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace render {
namespace {

const char* kShader = R"HLSL(
row_major float4x4 gViewProj : register(c0);
float4 gDirX  : register(c4);   // see DrawParams::gerstner: four waves in each
float4 gDirY  : register(c5);
float4 gK     : register(c6);
float4 gPhase : register(c7);
float4 gAmp   : register(c8);
float4 gSteep : register(c9);
float4 gGer   : register(c10);  // calm-down depth, grid size, 0, on

// sin of angles in radians to within 0.1%, from a parabola made rounder (so that it needs no
// instruction the oldest shader compilers lack)
float4 wavesin(float4 x) {
	float4 t = frac(x * 0.15915494 + 0.5) * 2 - 1;  // -1 to 1 for -pi to pi
	float4 y = 4 * t - 4 * t * abs(t);
	return 0.225 * (y * abs(y) - y) + y;
}

// The four waves' sum at a point: how far it moves (x, y, up) and the slope's parts (x, y,
// and the divisor of both). The phase of each is worked out by the game, which keeps the
// numbers small however long it has run.
void gerstnerAt(float2 p, out float3 d, out float3 n) {
	float4 phase = gK * (gDirX * p.x + gDirY * p.y) + gPhase;
	float4 s = gAmp * wavesin(phase);
	float4 c = gAmp * wavesin(phase + 1.5707963);
	float4 qc = gSteep * c;
	d = float3(dot(qc, gDirX), dot(qc, gDirY), dot(s, float4(1, 1, 1, 1)));
	float4 kc = gK * c;
	n = float3(-dot(kc, gDirX), -dot(kc, gDirY), 1 - dot(gSteep * gK * s, float4(1, 1, 1, 1)));
}

struct VSOut {
	float4 pos : POSITION;
	float3 world : TEXCOORD0;
	float3 normal : TEXCOORD1;
	float4 clip : TEXCOORD2;
	float foam : TEXCOORD3;
	float2 water : TEXCOORD4;  // depth (-1: unknown), distance to land
};

// (a pixel shader may not take the vertex shader's POSITION)
struct PSIn {
	float3 world : TEXCOORD0;
	float3 normal : TEXCOORD1;
	float4 clip : TEXCOORD2;
	float foam : TEXCOORD3;
	float2 water : TEXCOORD4;
};

VSOut vs_main(float3 pos : POSITION, float3 normal : NORMAL, float foam : TEXCOORD0, float2 water : TEXCOORD1) {
	VSOut o;
	// (worked out for every vertex, with all heights 0 when there are no waves: that adds
	// nothing, and costs the card a few dozen operations a vertex)
	// Worked out at the corners of the 64-unit grid and blended between them, so that
	// every mesh, coarse or fine, lies on one surface and has no cracks between its parts.
	float2 q = pos.xy / gGer.y;
	float2 f = frac(q);
	float2 o0 = (q - f) * gGer.y;
	float3 d00, d10, d01, d11, n00, n10, n01, n11;
	gerstnerAt(o0, d00, n00);
	gerstnerAt(o0 + float2(gGer.y, 0), d10, n10);
	gerstnerAt(o0 + float2(0, gGer.y), d01, n01);
	gerstnerAt(o0 + gGer.yy, d11, n11);
	float4 w = float4((1 - f.x) * (1 - f.y), f.x * (1 - f.y), (1 - f.x) * f.y, f.x * f.y);
	float3 d = d00 * w.x + d10 * w.y + d01 * w.z + d11 * w.w;
	float3 n = n00 * w.x + n10 * w.y + n01 * w.z + n11 * w.w;
	// calmer where the water is shallow, so that it meets the land
	float calm = saturate(water.x / gGer.x);
	calm = lerp(1, calm * calm * (3 - 2 * calm), saturate(water.x + 1));  // (-1: depth not known)
	float3 at = pos + d * calm;
	float2 slope = normal.xy / max(normal.z, 0.1) + calm * n.xy / max(n.z, 0.1);
	float3 nrm = normalize(float3(slope, 1));
	o.pos = mul(float4(at, 1), gViewProj);
	o.world = pos;
	o.normal = nrm;
	o.clip = o.pos;
	o.foam = foam;
	o.water = water;
	return o;
}

float4 cEye      : register(c0);   // xyz, time
float4 cTint     : register(c1);   // rgb, clarity
float4 cDeep     : register(c2);   // rgb, ambient
float4 cSun      : register(c3);   // dir, intensity
float4 cFogColor : register(c4);   // rgb, max density
float4 cFog      : register(c5);   // start, end, ior, refraction strength
float4 cDetail   : register(c6);   // strength, 1 / repeat, has refraction, has reflection
float4 cMotion   : register(c7);
float4 cMisc     : register(c8);   // reflect z, underwater, half texel x, y
float4 cHorizon  : register(c9);   // rgb, assumed depth
float4 cZenith   : register(c10);
float4 cAxes     : register(c11);  // camera right.xy, forward.xy
float4 cShore    : register(c12);  // shore foam, 1 / its width, use known depth

sampler2D sRefract : register(s0);
sampler2D sReflect : register(s1);
sampler2D sNormal  : register(s2);
sampler2D sFoam    : register(s3);

float4 ps_main(PSIn i) : COLOR {
	float3 toEye = cEye.xyz - i.world;
	float dist = length(toEye);
	float3 V = toEye / max(dist, 0.001);

	// So that the small waves do not show their repeat: the pattern is bent, and stronger in
	// some places than others, over many times its own size; and a third, larger layer
	// crosses the other two. (The foam map's g and b hold smooth noise for this.)
	float2 uv = i.world.xy * cDetail.y;
	float2 bend = tex2D(sFoam, uv * 0.137 + cEye.w * float2(0.004, 0.003)).gb - 0.5;
	float gust = tex2D(sFoam, float2(uv.y, -uv.x) * 0.059 + 0.37 - cEye.w * float2(0.002, 0.0035)).g;
	float2 buv = uv + bend * 0.6;
	float2 d1 = tex2D(sNormal, buv + cMotion.xy * cEye.w).xy * 2 - 1;
	float2 uv2 = float2(buv.x * 1.37 + buv.y * 0.64, buv.y * 1.37 - buv.x * 0.64) * 1.31;
	float2 d2 = tex2D(sNormal, uv2 + cMotion.zw * cEye.w).xy * 2 - 1;
	float2 uv3 = float2(uv.x * 0.8 - uv.y * 0.6, uv.x * 0.6 + uv.y * 0.8) * 0.233 - bend.yx * 0.25;
	float2 d3 = tex2D(sNormal, uv3 + (cMotion.xy + cMotion.zw) * cEye.w * 0.31).xy * 2 - 1;
	float2 bump = ((d1 + d2) * 0.21 * (0.55 + 0.9 * gust) + d3 * 0.08) * cDetail.x;

	float under = cMisc.y;  // 0 or 1
	float3 n = normalize(normalize(i.normal) + float3(bump, 0));
	n *= 1 - 2 * under;
	float cosV = saturate(abs(dot(n, V)));

	float ior = cFog.z;
	float f0 = (ior - 1) / (ior + 1);
	f0 *= f0;

	float2 screen = i.clip.xy / i.clip.w * float2(0.5, -0.5) + 0.5 + cMisc.zw;
	// the water's depth here: the map's where known, else the assumed one
	float known = saturate(i.water.x + 1) * cShore.z;
	float depth = lerp(cHorizon.w, max(i.water.x, 0), known);

	float2 off = float2(dot(n.xy, cAxes.xy), -dot(n.xy, cAxes.zw)) * cFog.w * 0.06 / (1 + dist / 600);
	off *= saturate(depth / 24);  // shallow water shifts what lies below it little
	float3 behind = tex2D(sRefract, saturate(screen + off)).rgb;
	float2 ruv = float2(screen.x, 1 - screen.y) + off * float2(1, -1) * 1.5;
	float4 image = tex2D(sReflect, saturate(ruv));  // alpha 0: nothing was drawn there

	float path = depth / max(cosV, 0.25);
	float3 through = pow(max(cTint.rgb, 0.001), path / cTint.w);
	float3 deep = cDeep.rgb * cDeep.w;
	float3 r = reflect(-V, n);
	r.z = abs(r.z);

	// from above: what lies below, filtered by the water, against the mirrored world or the sky
	float fresAbove = saturate(f0 + (1 - f0) * pow(1 - cosV, 5));
	float3 body = behind * through + deep * (1 - through);
	float3 sky = lerp(cHorizon.rgb, cZenith.rgb, saturate(r.z * 1.4)) * saturate(cDeep.w + 0.15);
	float usePlanar = cDetail.w * saturate((24 - abs(i.world.z - cMisc.x)) * 1000);
	float3 mirror = lerp(sky, image.rgb, usePlanar * image.a);
	float glint = pow(saturate(dot(r, cSun.xyz)), 600) * cSun.w;
	float3 above = lerp(body, mirror, fresAbove) + glint * float3(1.0, 0.95, 0.85) * 3;
	// no copy of the scene: blend over it instead
	float clear = dot(through, float3(0.3, 0.55, 0.15));
	float alphaAbove = saturate(1 - clear * (1 - fresAbove) * 0.85);
	float3 blended = lerp(deep, mirror, saturate(fresAbove / max(alphaAbove, 0.05))) + glint;
	above = lerp(blended, above, cDetail.z);

	// the surface fades out where the water runs out
	float edge = saturate(depth / 5);
	above = lerp(lerp(above, tex2D(sRefract, saturate(screen)).rgb, cDetail.z), above, edge);
	alphaAbove *= edge;

	// foam along land and over the shallowest water, lapping in bands
	float slow = tex2D(sFoam, i.world.xy / 384 + cEye.w * 0.008).r;
	float atLand = saturate(1 - i.water.y * cShore.y);
	float shallow = saturate(1 - depth / 6) * known * 0.7;
	float wave = abs(frac(i.water.y * cShore.y * 1.1 + cEye.w * 0.29 + slow * 1.4) * 2 - 1);  // rolls toward land
	float lap = 0.56 + 0.44 * wave * wave * (3 - 2 * wave);
	float shore = saturate(max(atLand, shallow) * lap * cShore.x * 0.9);

	// foam: two drifting layers of a bubble pattern; thick foam covers, thinning foam
	// breaks up until only the walls between its bubbles are left
	float2 fbend = tex2D(sFoam, i.world.xy / 613 + 0.19).gb - 0.5;  // (so it does not tile)
	float2 fuv = i.world.xy / 96 + fbend * 0.9 + bump * 0.06;
	float p1 = tex2D(sFoam, fuv + cMotion.xy * cEye.w * 0.15).r;
	float p2 = tex2D(sFoam, fuv * 2.7 + 0.37 - cMotion.zw * cEye.w * 0.1).r;
	float thick = max(saturate(i.foam), shore);
	float lace = p1 * 0.6 + p2 * 0.4;
	float cover = saturate((lace - 0.85 + thick * 1.1) * 3.2) * saturate(thick * 4) * 0.95;
	float3 foamColor = float3(0.78, 0.83, 0.86) * saturate(cDeep.w * 0.85 + 0.08 + cSun.w * 0.12);
	// a wake's water is full of fine bubbles: light turquoise around and between the foam,
	// and the thickest foam (the prop wash) brighter than the rest
	float lit = saturate(cDeep.w * 0.85 + 0.08 + cSun.w * 0.12);
	float aerated = saturate(thick * 1.6) * (1 - cover) * (0.25 + p2 * 0.6);
	above = lerp(above, float3(0.22, 0.62, 0.6) * (0.5 + lit * 0.6), aerated);
	foamColor *= 0.72 + 0.26 * saturate(lace + thick * 0.35);
	above = lerp(above, foamColor, cover);
	alphaAbove = max(alphaAbove, max(cover, aerated * 0.8));

	float fog = saturate((dist - cFog.x) / max(cFog.y - cFog.x, 1)) * cFogColor.w;
	above = lerp(above, cFogColor.rgb, fog);

	// from below: Snell's window, total reflection past the critical angle. What is
	// reflected there is the water itself, which looks like its fog.
	float3 inside = lerp(deep, cFogColor.rgb, saturate(cFogColor.w * 100) * 0.85);
	inside *= 1.2 - saturate(r.z * 1.3) * 0.5;  // deeper water is darker, so the waves show
	float k = 1 - ior * ior * (1 - cosV * cosV);
	float fresUnder = saturate(f0 + (1 - f0) * pow(1 - sqrt(max(k, 0)), 5));
	fresUnder = lerp(1, fresUnder, saturate(k * 100000 + 1));
	float3 below = lerp(behind, inside, fresUnder);
	float alphaBelow = saturate(0.25 + 0.7 * fresUnder);
	below = lerp(below, foamColor * 0.5, cover * 0.7);  // against the light
	below = lerp(below, cFogColor.rgb, fog);  // far off, the surface goes into the haze
	alphaBelow = max(alphaBelow, max(cover * 0.7, fog));

	float alpha = lerp(lerp(alphaAbove, alphaBelow, under), 1, cDetail.z);
	return float4(lerp(above, below, under), alpha);
}
)HLSL";

// Passes over the whole screen. The constants are arrays: given a register each, Wine's
// compiler packs together whichever a shader happens to use.
const char* kScreenShader = R"HLSL(
float4 cView[4] : register(c0);
#define cRight cView[0]  // camera right, scaled to the screen's half width at distance 1
#define cUp    cView[1]  // camera up, likewise
#define cFwd   cView[2]
#define cPlace cView[3]  // quad depth, half texel x, y

struct VSOut {
	float4 pos : POSITION;
	float2 uv : TEXCOORD0;
	float3 ray : TEXCOORD1;
};
struct PSIn {
	float2 uv : TEXCOORD0;
	float3 ray : TEXCOORD1;
};

VSOut vs_screen(float2 pos : POSITION) {
	VSOut o;
	o.pos = float4(pos, cPlace.x, 1);
	o.uv = pos * float2(0.5, -0.5) + 0.5 + cPlace.yz;
	o.ray = cFwd.xyz + cRight.xyz * pos.x + cUp.xyz * pos.y;
	return o;
}

float4 cData[6] : register(c0);
#define cEye     cData[0]  // xyz, time
#define cSun     cData[1]  // dir, intensity
#define cHorizon cData[2]  // rgb, ambient
#define cZenith  cData[3]
#define cWater   cData[4]  // surface height, wobble, rays
#define cTint    cData[5]

sampler2D sScene  : register(s0);
sampler2D sNormal : register(s1);
sampler2D sFoam   : register(s2);

float4 ps_sky(PSIn i) : COLOR {
	float3 dir = normalize(i.ray);
	float3 sky = lerp(cHorizon.rgb, cZenith.rgb, saturate(dir.z * 1.4)) * saturate(cHorizon.w + 0.15);
	sky += pow(saturate(dot(dir, normalize(cSun.xyz))), 600) * cSun.w * float3(1.0, 0.95, 0.85) * 3;
	return float4(sky, saturate(dir.z * 40));
}

// Light in the water at distance d along the view: bright where the surface above, seen
// along the sun's direction, gathers it.
float shaft(float3 dir, float2 slope, float d) {
	float3 p = cEye.xyz + dir * d;
	float below = cWater.x - p.z;
	float2 q = p.xy + slope * below;
	float a = tex2D(sFoam, q / 520 + cEye.w * float2(0.011, 0.007)).r;
	float b = tex2D(sFoam, q / 370 - cEye.w * float2(0.008, 0.012) + 0.31).r;
	return a * b * saturate(below / 12) * saturate(1 - below / 700) * (1 - d / 540);
}

float4 ps_under(PSIn i) : COLOR {
	// two drifting layers of the wave pattern push the picture about, less at the edges
	float2 w = tex2D(sNormal, i.uv * 0.9 + cEye.w * float2(0.031, 0.047)).xy
	         + tex2D(sNormal, i.uv * 1.7 - cEye.w * float2(0.053, 0.029)).xy - 1;
	float edge = saturate(min(min(i.uv.x, 1 - i.uv.x), min(i.uv.y, 1 - i.uv.y)) * 25);
	float3 color = tex2D(sScene, i.uv + w * edge * 0.0035 * cWater.y).rgb;

	float3 dir = normalize(i.ray);
	float2 slope = cSun.xy / max(cSun.z, 0.35);
	float sum = shaft(dir, slope, 30) + shaft(dir, slope, 85) + shaft(dir, slope, 140) + shaft(dir, slope, 200)
	          + shaft(dir, slope, 265) + shaft(dir, slope, 335) + shaft(dir, slope, 410) + shaft(dir, slope, 490);
	float light = saturate((sum / 8 - 0.012) * 3.5);
	float toSun = saturate(dot(dir, cSun.xyz) * 0.5 + 0.5);
	float3 tint = lerp(cTint.rgb, 1, 0.35);
	float amount = cWater.z * (0.25 + 0.75 * toSun * toSun) * clamp(0.6 + dir.z * 1.5, 0.15, 1) * saturate(cHorizon.w);
	color += saturate(tint * light * amount) * (1 - color * 0.7);  // bright things do not wash out
	return float4(color, 1);
}
)HLSL";

constexpr int kNormalSize = 256;

IDirect3DDevice9* g_dev = nullptr;
IDirect3DVertexShader9* g_vs = nullptr;
IDirect3DPixelShader9* g_ps = nullptr;
IDirect3DVertexDeclaration9* g_decl = nullptr;
IDirect3DTexture9* g_normal = nullptr;
IDirect3DTexture9* g_foam = nullptr;
IDirect3DTexture9* g_captures[3] = {};
IDirect3DVertexShader9* g_screenVs = nullptr;
IDirect3DPixelShader9* g_skyPs = nullptr;
IDirect3DPixelShader9* g_underPs = nullptr;
IDirect3DVertexDeclaration9* g_screenDecl = nullptr;
bool g_failed = false;

// Meshes that stay as they are from frame to frame (the flat blocks of water) are sent to the card
// once and drawn from there: DrawIndexedPrimitiveUP copies all of a mesh every frame, which for a
// big ocean is tens of megabytes. Found by Mesh::id; a mesh gets its buffers the second frame it
// is drawn in (the waves' mesh is new every step, and never does). Managed buffers survive a
// device reset; a device that does not offer them (Direct3D 9Ex) gets default-pool ones, and if
// those are refused too it keeps drawing the old way.
struct Buffers {
	IDirect3DVertexBuffer9* vb = nullptr;
	IDirect3DIndexBuffer9* ib = nullptr;
	UINT verts = 0, tris = 0;
	size_t bytes = 0;
	uint64_t last = 0;  // the last frame its mesh was in the frame to draw
};
std::unordered_map<uint64_t, Buffers> g_buffers;
std::unordered_map<uint64_t, uint64_t> g_firstSeen;  // mesh id -> frame
uint64_t g_frameNo = 0;
size_t g_bufferBytes = 0;
D3DPOOL g_bufferPool = D3DPOOL_MANAGED;  // the pool that worked last
constexpr size_t kBufferBytesMax = size_t(384) << 20;  // beyond this the rest is drawn the old way
constexpr size_t kUploadPerFrame = size_t(8) << 20;    // a block that is new is made over a few frames

// Counting the pixels the water shows: an occlusion query around a draw, read a frame or two
// later without waiting. Each is let go as soon as it has answered.
constexpr int kQueries = 4;      // on their way at once, at most
constexpr int kHiddenAfter = 3;  // empty answers running before the water counts as hidden
struct Count { IDirect3DQuery9* query; uint32_t number; };
Count g_counts[kQueries];        // a ring, oldest at g_oldest
int g_oldest = 0, g_countsOut = 0, g_empty = 0;
uint32_t g_counted = 0, g_emptyFrom = 0;
std::atomic<uint32_t> g_hiddenFrom { 0 };

std::mutex g_infoMutex;
Info g_info;

void setError(const std::string& e) {
	std::lock_guard lock(g_infoMutex);
	g_info.error = e;
}

template <typename T>
void release(T*& p) {
	if (p) p->Release();
	p = nullptr;
}

using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT,
                                   UINT, ID3DBlob**, ID3DBlob**);

ID3DBlob* compile(CompileFn fn, const char* source, const char* entry, const char* target) {
	ID3DBlob* code = nullptr;
	ID3DBlob* errors = nullptr;
	HRESULT hr = fn(source, std::strlen(source), "vwater", nullptr, nullptr, entry, target, 0, 0, &code, &errors);
	if (FAILED(hr)) {
		setError(std::string("shader ") + entry + " did not compile: " +
		         (errors ? static_cast<const char*>(errors->GetBufferPointer()) : "unknown error"));
		release(code);
	}
	release(errors);
	return code;
}

// A texture with mipmaps for the CPU to fill.
bool createMap(IDirect3DDevice9* dev, int size, IDirect3DTexture9*& tex) {
	// managed textures survive a device reset; a D3D9Ex device has none, and needs none
	if (SUCCEEDED(dev->CreateTexture(size, size, 0, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, nullptr))) return true;
	if (SUCCEEDED(dev->CreateTexture(size, size, 0, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, nullptr))) return true;
	setError("could not create a water texture");
	return false;
}

// A tileable slope map: a sum of sine waves with whole numbers of cycles across it.
bool makeNormalMap(IDirect3DDevice9* dev) {
	const int N = kNormalSize;
	std::vector<float> sx(N * N, 0.0f), sy(N * N, 0.0f);
	uint32_t seed = 0x9E3779B9u;
	auto rnd = [&seed] {
		seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
		return (seed & 0xFFFFFF) / 16777216.0f;
	};
	for (int w = 0; w < 56; ++w) {
		int kx = 0, ky = 0;
		while (kx * kx + ky * ky < 9) {
			kx = static_cast<int>(rnd() * 29) - 14;
			ky = static_cast<int>(rnd() * 29) - 14;
		}
		float k = std::sqrt(static_cast<float>(kx * kx + ky * ky));
		float amp = 1.0f / std::pow(k, 0.6f);  // slope amplitude
		float phase = rnd() * 6.2831853f;
		for (int y = 0; y < N; ++y)
			for (int x = 0; x < N; ++x) {
				float c = std::cos(6.2831853f * (kx * x + ky * y) / N + phase) * amp;
				sx[y * N + x] += c * kx / k;
				sy[y * N + x] += c * ky / k;
			}
	}
	float top = 0.001f;
	for (int i = 0; i < N * N; ++i) top = std::max({ top, std::fabs(sx[i]), std::fabs(sy[i]) });
	for (int i = 0; i < N * N; ++i) { sx[i] /= top; sy[i] /= top; }

	if (!createMap(dev, N, g_normal)) return false;
	int size = N;
	for (UINT level = 0; level < g_normal->GetLevelCount(); ++level) {
		D3DLOCKED_RECT lr;
		if (FAILED(g_normal->LockRect(level, &lr, nullptr, 0))) {
			setError("could not fill the normal map texture");
			return false;
		}
		for (int y = 0; y < size; ++y) {
			uint32_t* row = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(lr.pBits) + y * lr.Pitch);
			for (int x = 0; x < size; ++x) {
				auto byte = [](float v) { return static_cast<uint32_t>(std::clamp(v * 127.5f + 127.5f, 0.0f, 255.0f)); };
				row[x] = 0xFF000000u | (byte(sx[y * size + x]) << 16) | (byte(sy[y * size + x]) << 8) | 255u;
			}
		}
		g_normal->UnlockRect(level);
		int half = size / 2;
		if (half < 1) break;
		std::vector<float> hx(half * half), hy(half * half);
		for (int y = 0; y < half; ++y)
			for (int x = 0; x < half; ++x) {
				int a = 2 * y * size + 2 * x, b = a + size;
				hx[y * half + x] = 0.25f * (sx[a] + sx[a + 1] + sx[b] + sx[b + 1]);
				hy[y * half + x] = 0.25f * (sy[a] + sy[a + 1] + sy[b] + sy[b + 1]);
			}
		sx.swap(hx);
		sy.swap(hy);
		size = half;
	}
	return true;
}

// A tileable foam pattern, 0 to 1: bright walls between bubbles of two sizes.
bool makeFoamMap(IDirect3DDevice9* dev) {
	const int N = kNormalSize;
	uint32_t seed = 0x51F15EEDu;
	auto rnd = [&seed] {
		seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
		return (seed & 0xFFFFFF) / 16777216.0f;
	};
	std::vector<float> v(N * N, 0.0f);
	const struct { int cells; float weight; } layers[] = { { 7, 0.55f }, { 17, 0.45f } };
	for (const auto& layer : layers) {
		const int G = layer.cells;
		std::vector<float> points(G * G * 2);  // one in every grid cell, repeating with the texture
		for (float& q : points) q = rnd();
		for (int y = 0; y < N; ++y)
			for (int x = 0; x < N; ++x) {
				float px = (x + 0.5f) * G / N, py = (y + 0.5f) * G / N;
				int cx = static_cast<int>(px), cy = static_cast<int>(py);
				float first = 1e9f, second = 1e9f;
				for (int dy = -2; dy <= 2; ++dy)
					for (int dx = -2; dx <= 2; ++dx) {
						int k = (((cy + dy + G) % G) * G + (cx + dx + G) % G) * 2;
						float d = std::hypot(cx + dx + points[k] - px, cy + dy + points[k + 1] - py);
						if (d < first) { second = first; first = d; }
						else if (d < second) second = d;
					}
				// zero where two bubbles meet
				float wall = 1.0f - std::clamp((second - first) / 0.55f, 0.0f, 1.0f);
				v[y * N + x] += layer.weight * wall * wall;
			}
	}
	// two smooth tileable noises, 0 to 1, a few humps across: what bends the patterns
	std::vector<float> smooth[2];
	for (auto& field : smooth) {
		field.assign(N * N, 0.0f);
		for (int w = 0; w < 10; ++w) {
			int kx = 0, ky = 0;
			while (kx * kx + ky * ky < 1 || kx * kx + ky * ky > 9) {
				kx = static_cast<int>(rnd() * 7) - 3;
				ky = static_cast<int>(rnd() * 7) - 3;
			}
			const float amp = 1.0f / std::sqrt(static_cast<float>(kx * kx + ky * ky)), phase = rnd() * 6.2831853f;
			for (int y = 0; y < N; ++y)
				for (int x = 0; x < N; ++x) field[y * N + x] += amp * std::cos(6.2831853f * (kx * x + ky * y) / N + phase);
		}
		const auto ends = std::minmax_element(field.begin(), field.end());
		const float low = *ends.first, span = std::max(*ends.second - low, 0.001f);
		for (float& q : field) q = (q - low) / span;
	}
	if (!createMap(dev, N, g_foam)) return false;
	int size = N;
	for (UINT level = 0; level < g_foam->GetLevelCount(); ++level) {
		D3DLOCKED_RECT lr;
		if (FAILED(g_foam->LockRect(level, &lr, nullptr, 0))) {
			setError("could not fill the foam texture");
			return false;
		}
		for (int y = 0; y < size; ++y) {
			uint32_t* row = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(lr.pBits) + y * lr.Pitch);
			for (int x = 0; x < size; ++x) {
				auto byte = [](float q) { return static_cast<uint32_t>(std::clamp(q * 255.0f, 0.0f, 255.0f)); };
				const int at = y * size + x;
				row[x] = 0xFF000000u | (byte(v[at]) << 16) | (byte(smooth[0][at]) << 8) | byte(smooth[1][at]);
			}
		}
		g_foam->UnlockRect(level);
		int half = size / 2;
		if (half < 1) break;
		for (std::vector<float>* field : { &v, &smooth[0], &smooth[1] }) {
			std::vector<float> h(half * half);
			for (int y = 0; y < half; ++y)
				for (int x = 0; x < half; ++x) {
					int a = 2 * y * size + 2 * x, b = a + size;
					h[y * half + x] = 0.25f * ((*field)[a] + (*field)[a + 1] + (*field)[b] + (*field)[b + 1]);
				}
			field->swap(h);
		}
		size = half;
	}
	return true;
}

void releaseBuffers() {
	for (auto& e : g_buffers) {
		release(e.second.vb);
		release(e.second.ib);
	}
	g_buffers.clear();
	g_firstSeen.clear();
	g_bufferBytes = 0;
	g_bufferPool = D3DPOOL_MANAGED;
}

bool ensureResources(IDirect3DDevice9* dev) {
	if (dev != g_dev) {
		// (objects of an earlier device are let go with it)
		releaseBuffers();
		g_dev = dev;
		g_vs = nullptr; g_ps = nullptr; g_decl = nullptr; g_normal = nullptr; g_foam = nullptr;
		g_screenVs = nullptr; g_skyPs = nullptr; g_underPs = nullptr; g_screenDecl = nullptr;
		g_failed = false;
		g_countsOut = g_empty = 0;
		g_hiddenFrom = 0;
	}
	if (g_failed) return false;
	if (g_vs && g_ps && g_decl && g_normal && g_foam && g_screenVs && g_skyPs && g_underPs && g_screenDecl) return true;
	g_failed = true;  // until everything is made

	HMODULE dll = LoadLibraryA("d3dcompiler_47.dll");
	auto fn = dll ? reinterpret_cast<CompileFn>(reinterpret_cast<void*>(GetProcAddress(dll, "D3DCompile"))) : nullptr;
	if (!fn) {
		setError("d3dcompiler_47.dll was not found");
		return false;
	}
	ID3DBlob* vs = compile(fn, kShader, "vs_main", "vs_3_0");
	ID3DBlob* ps = vs ? compile(fn, kShader, "ps_main", "ps_3_0") : nullptr;
	bool ok = vs && ps;
	if (ok) {
		HRESULT hv = dev->CreateVertexShader(static_cast<const DWORD*>(vs->GetBufferPointer()), &g_vs);
		HRESULT hp = dev->CreatePixelShader(static_cast<const DWORD*>(ps->GetBufferPointer()), &g_ps);
		ok = SUCCEEDED(hv) && SUCCEEDED(hp);
		if (!ok) {
			char text[96];
			std::snprintf(text, sizeof text, "the graphics device refused the shaders (vertex %08lx, pixel %08lx)",
			              static_cast<unsigned long>(hv), static_cast<unsigned long>(hp));
			setError(text);
		}
	}
	release(vs);
	release(ps);
	if (!ok) return false;
	const D3DVERTEXELEMENT9 elements[] = {
		{ 0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
		{ 0, 12, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_NORMAL, 0 },
		{ 0, 24, D3DDECLTYPE_FLOAT1, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
		{ 0, 28, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 1 },
		D3DDECL_END()
	};
	if (FAILED(dev->CreateVertexDeclaration(elements, &g_decl))) {
		setError("could not create the vertex declaration");
		return false;
	}
	ID3DBlob* screen = compile(fn, kScreenShader, "vs_screen", "vs_3_0");
	ID3DBlob* sky = screen ? compile(fn, kScreenShader, "ps_sky", "ps_3_0") : nullptr;
	ID3DBlob* under = sky ? compile(fn, kScreenShader, "ps_under", "ps_3_0") : nullptr;
	ok = screen && sky && under
	     && SUCCEEDED(dev->CreateVertexShader(static_cast<const DWORD*>(screen->GetBufferPointer()), &g_screenVs))
	     && SUCCEEDED(dev->CreatePixelShader(static_cast<const DWORD*>(sky->GetBufferPointer()), &g_skyPs))
	     && SUCCEEDED(dev->CreatePixelShader(static_cast<const DWORD*>(under->GetBufferPointer()), &g_underPs));
	const bool compiled = screen && sky && under;
	release(screen);
	release(sky);
	release(under);
	const D3DVERTEXELEMENT9 corners[] = {
		{ 0, 0, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
		D3DDECL_END()
	};
	if (!ok || FAILED(dev->CreateVertexDeclaration(corners, &g_screenDecl))) {
		if (compiled) setError("the graphics device refused the screen shaders");
		return false;
	}
	if (!makeNormalMap(dev) || !makeFoamMap(dev)) return false;
	g_failed = false;
	setError("");
	return true;
}

float dot3(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

// The engine's perspective projection, for row vectors: clip = (p, 1) * M.
void viewProjection(const DrawParams& p, float m[16]) {
	float tanH = std::tan(p.fov * 0.5f * 3.14159265f / 180.0f);
	float tanV = tanH / p.aspect;
	float q = p.zfar / (p.zfar - p.znear);
	for (int r = 0; r < 3; ++r) {
		m[r * 4 + 0] = p.right[r] / tanH;
		m[r * 4 + 1] = p.up[r] / tanV;
		m[r * 4 + 2] = p.fwd[r] * q;
		m[r * 4 + 3] = p.fwd[r];
	}
	m[12] = -dot3(p.eye, p.right) / tanH;
	m[13] = -dot3(p.eye, p.up) / tanV;
	m[14] = -dot3(p.eye, p.fwd) * q - q * p.znear;
	m[15] = -dot3(p.eye, p.fwd);
}

void sampler(IDirect3DDevice9* dev, DWORD s, IDirect3DTexture9* tex, bool wrap) {
	dev->SetTexture(s, tex);
	DWORD address = wrap ? D3DTADDRESS_WRAP : D3DTADDRESS_CLAMP;
	dev->SetSamplerState(s, D3DSAMP_ADDRESSU, address);
	dev->SetSamplerState(s, D3DSAMP_ADDRESSV, address);
	dev->SetSamplerState(s, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
	dev->SetSamplerState(s, D3DSAMP_MINFILTER, wrap ? D3DTEXF_ANISOTROPIC : D3DTEXF_LINEAR);
	dev->SetSamplerState(s, D3DSAMP_MIPFILTER, wrap ? D3DTEXF_LINEAR : D3DTEXF_NONE);
	dev->SetSamplerState(s, D3DSAMP_MAXANISOTROPY, wrap ? 8 : 1);
	dev->SetSamplerState(s, D3DSAMP_MAXMIPLEVEL, 0);
	dev->SetSamplerState(s, D3DSAMP_MIPMAPLODBIAS, 0);
	dev->SetSamplerState(s, D3DSAMP_SRGBTEXTURE, FALSE);
}

// The mirrored view has no sky (the engine draws none when looking from under water): marks,
// in the current target's alpha, what was drawn over the cleared depth (1) and what was not
// (0), so that the water can show the sky's colours there. Without a depth buffer all of it
// counts as drawn.
void markEmpty(IDirect3DDevice9* dev, const D3DSURFACE_DESC& desc) {
	IDirect3DStateBlock9* saved = nullptr;
	if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &saved)) || !saved) return;
	// (outside the engine's scene or in it: BeginScene fails in the second case)
	const bool began = SUCCEEDED(dev->BeginScene());
	D3DVIEWPORT9 whole { 0, 0, desc.Width, desc.Height, 0, 1 };
	dev->SetViewport(&whole);
	dev->SetVertexShader(nullptr);
	dev->SetPixelShader(nullptr);
	dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
	dev->SetStreamSourceFreq(0, 1);
	const std::pair<D3DRENDERSTATETYPE, DWORD> states[] = {
		{ D3DRS_ZWRITEENABLE, FALSE }, { D3DRS_CULLMODE, D3DCULL_NONE }, { D3DRS_FILLMODE, D3DFILL_SOLID },
		{ D3DRS_ALPHABLENDENABLE, FALSE }, { D3DRS_ALPHATESTENABLE, FALSE }, { D3DRS_STENCILENABLE, FALSE },
		{ D3DRS_SCISSORTESTENABLE, FALSE }, { D3DRS_FOGENABLE, FALSE }, { D3DRS_SRGBWRITEENABLE, FALSE },
		{ D3DRS_DEPTHBIAS, 0 }, { D3DRS_SLOPESCALEDEPTHBIAS, 0 }, { D3DRS_CLIPPLANEENABLE, 0 },
		{ D3DRS_LIGHTING, FALSE }, { D3DRS_SHADEMODE, D3DSHADE_FLAT },
		{ D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALPHA },
	};
	for (const auto& s : states) dev->SetRenderState(s.first, s.second);
	dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
	dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
	dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
	dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
	dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
	dev->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);

	auto cover = [&](float z, DWORD color, DWORD test) {
		struct Corner { float x, y, z, w; DWORD color; };
		const float r = desc.Width - 0.5f, b = desc.Height - 0.5f;
		const Corner quad[4] = { { -0.5f, -0.5f, z, 1, color }, { r, -0.5f, z, 1, color },
		                         { -0.5f, b, z, 1, color }, { r, b, z, 1, color } };
		dev->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
		dev->SetRenderState(D3DRS_ZFUNC, test);
		dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(Corner));
	};
	cover(0.5f, 0xFF000000u, D3DCMP_ALWAYS);
	IDirect3DSurface9* depth = nullptr;
	if (SUCCEEDED(dev->GetDepthStencilSurface(&depth)) && depth) {
		cover(1.0f, 0x00000000u, D3DCMP_LESSEQUAL);  // passes only where the depth is still 1
		depth->Release();
	}
	if (began) dev->EndScene();
	saved->Apply();
	saved->Release();
}

}  // namespace

void capture(IDirect3DDevice9* dev, Capture which) {
	release(g_captures[which]);
	IDirect3DSurface9* surface = nullptr;
	if (FAILED(dev->GetRenderTarget(0, &surface)) || !surface) return;
	// the screen's back buffer has no texture around it, so it can never be captured by mistake
	void* texture = nullptr;
	if (SUCCEEDED(surface->GetContainer(IID_IDirect3DTexture9, &texture))) {
		g_captures[which] = static_cast<IDirect3DTexture9*>(texture);
		D3DSURFACE_DESC desc {};
		if (which == kReflection && SUCCEEDED(surface->GetDesc(&desc))) markEmpty(dev, desc);
	}
	surface->Release();
}

void releaseCaptures() {
	for (auto& c : g_captures) release(c);
}

uint32_t hiddenSince() { return g_hiddenFrom; }

void forgetSeen() {
	for (; g_countsOut > 0; --g_countsOut, g_oldest = (g_oldest + 1) % kQueries) release(g_counts[g_oldest].query);
	g_empty = 0;
	g_hiddenFrom = 0;
}

namespace {

// Takes in the counts that have arrived, oldest first.
void readCounts() {
	while (g_countsOut > 0) {
		Count& c = g_counts[g_oldest];
		DWORD pixels = 0;
		const HRESULT hr = c.query->GetData(&pixels, sizeof pixels, 0);
		if (hr == S_FALSE) break;  // still on its way
		if (hr != S_OK) {          // (a lost device): nothing is known any more
			forgetSeen();
			break;
		}
		if (pixels) g_empty = 0;
		else if (g_empty++ == 0) g_emptyFrom = c.number;
		release(c.query);
		g_oldest = (g_oldest + 1) % kQueries;
		--g_countsOut;
	}
	g_hiddenFrom = g_empty >= kHiddenAfter ? g_emptyFrom : 0;
}

// Starts counting for the draw numbered `number`. Null if it is not to be counted.
IDirect3DQuery9* beginCount(IDirect3DDevice9* dev, uint32_t number) {
	if (!number) return nullptr;
	if (number != g_counted + 1) forgetSeen();  // frames were left out: start over
	g_counted = number;
	readCounts();
	if (g_countsOut == kQueries) return nullptr;
	IDirect3DQuery9* query = nullptr;
	if (FAILED(dev->CreateQuery(D3DQUERYTYPE_OCCLUSION, &query)) || !query) return nullptr;
	if (FAILED(query->Issue(D3DISSUE_BEGIN))) release(query);
	return query;
}

// Ends it; `whole`: everything meant to be counted was drawn.
void endCount(IDirect3DQuery9* query, uint32_t number, bool whole) {
	if (!query) return;
	if (FAILED(query->Issue(D3DISSUE_END)) || !whole) {
		release(query);
		return;
	}
	g_counts[(g_oldest + g_countsOut++) % kQueries] = { query, number };
}

// Draws a quad over the whole of the current target with one of the screen pixel shaders.
// Depth tested at the far plane (the sky) or not at all, blended by its alpha or not.
void screenPass(IDirect3DDevice9* dev, const DrawParams& p, IDirect3DPixelShader9* ps, bool farOnly,
                IDirect3DTexture9* scene) {
	IDirect3DSurface9* target = nullptr;
	if (FAILED(dev->GetRenderTarget(0, &target)) || !target) return;
	D3DSURFACE_DESC desc {};
	target->GetDesc(&desc);
	void* targetTexture = nullptr;
	bool onItself = false;
	if (scene && SUCCEEDED(target->GetContainer(IID_IDirect3DTexture9, &targetTexture))) {
		onItself = targetTexture == scene;
		static_cast<IDirect3DTexture9*>(targetTexture)->Release();
	}
	target->Release();
	if (onItself) return;
	IDirect3DStateBlock9* saved = nullptr;
	if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &saved)) || !saved) {
		setError("could not save the device state");
		return;
	}
	const bool began = SUCCEEDED(dev->BeginScene());  // fails inside the engine's scene
	D3DVIEWPORT9 vp { 0, 0, desc.Width, desc.Height, 0, 1 };
	D3DVIEWPORT9 actual {};
	if (SUCCEEDED(dev->GetViewport(&actual)) && actual.Width) vp = actual;

	dev->SetVertexDeclaration(g_screenDecl);
	dev->SetVertexShader(g_screenVs);
	dev->SetPixelShader(ps);
	dev->SetStreamSourceFreq(0, 1);
	const std::pair<D3DRENDERSTATETYPE, DWORD> states[] = {
		{ D3DRS_ZENABLE, farOnly ? D3DZB_TRUE : D3DZB_FALSE }, { D3DRS_ZWRITEENABLE, FALSE },
		{ D3DRS_ZFUNC, D3DCMP_LESSEQUAL }, { D3DRS_CULLMODE, D3DCULL_NONE }, { D3DRS_FILLMODE, D3DFILL_SOLID },
		{ D3DRS_ALPHABLENDENABLE, farOnly ? TRUE : FALSE }, { D3DRS_SRCBLEND, D3DBLEND_SRCALPHA },
		{ D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA }, { D3DRS_BLENDOP, D3DBLENDOP_ADD },
		{ D3DRS_SEPARATEALPHABLENDENABLE, FALSE }, { D3DRS_ALPHATESTENABLE, FALSE }, { D3DRS_STENCILENABLE, FALSE },
		{ D3DRS_SCISSORTESTENABLE, FALSE }, { D3DRS_FOGENABLE, FALSE }, { D3DRS_SRGBWRITEENABLE, FALSE },
		{ D3DRS_DEPTHBIAS, 0 }, { D3DRS_SLOPESCALEDEPTHBIAS, 0 }, { D3DRS_CLIPPLANEENABLE, 0 }, { D3DRS_CLIPPING, TRUE },
		{ D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE },
	};
	for (const auto& s : states) dev->SetRenderState(s.first, s.second);
	sampler(dev, 0, scene, false);
	sampler(dev, 1, g_normal, true);
	sampler(dev, 2, g_foam, true);
	// the shafts are soft light: read the pattern from a smaller mip level
	float soften = 1.5f;
	DWORD bias;
	std::memcpy(&bias, &soften, sizeof bias);
	dev->SetSamplerState(2, D3DSAMP_MIPMAPLODBIAS, bias);

	const float tanH = std::tan(p.fov * 0.5f * 3.14159265f / 180.0f), tanV = tanH / p.aspect;
	const float v[4][4] = {
		{ p.right[0] * tanH, p.right[1] * tanH, p.right[2] * tanH, 0 },
		{ p.up[0] * tanV, p.up[1] * tanV, p.up[2] * tanV, 0 },
		{ p.fwd[0], p.fwd[1], p.fwd[2], 0 },
		{ farOnly ? 1.0f : 0.5f, 0.5f / std::max<DWORD>(vp.Width, 1), 0.5f / std::max<DWORD>(vp.Height, 1), 0 },
	};
	dev->SetVertexShaderConstantF(0, &v[0][0], 4);
	const float c[6][4] = {
		{ p.eye[0], p.eye[1], p.eye[2], p.time },
		{ p.sunDir[0], p.sunDir[1], p.sunDir[2], p.sun },
		{ p.horizon[0], p.horizon[1], p.horizon[2], p.ambient },
		{ p.zenith[0], p.zenith[1], p.zenith[2], 0 },
		{ p.surfaceZ, std::max(p.wobble, 0.0f), std::max(p.rays, 0.0f) * (p.sun > 0 ? std::min(p.sun, 1.0f) : 0.0f), 0 },
		{ p.tint[0], p.tint[1], p.tint[2], 0 },
	};
	dev->SetPixelShaderConstantF(0, &c[0][0], 6);

	const float quad[4][2] = { { -1, 1 }, { 1, 1 }, { -1, -1 }, { 1, -1 } };
	if (FAILED(dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof quad[0]))) setError("a screen pass failed");
	if (began) dev->EndScene();
	saved->Apply();
	saved->Release();
}

}  // namespace

void drawSky(IDirect3DDevice9* dev, const DrawParams& p) {
	if (ensureResources(dev)) screenPass(dev, p, g_skyPs, true, nullptr);
}

void drawUnderwater(IDirect3DDevice9* dev, const DrawParams& p) {
	if (g_captures[kScene] && ensureResources(dev)) screenPass(dev, p, g_underPs, false, g_captures[kScene]);
	release(g_captures[kScene]);
}

// Whether any of a mesh can be in the view: not if all eight corners of its box lie beyond one and
// the same side of it (the test water::visible makes, judged wider than drawn, with the waves'
// reach added). A mesh whose box was not worked out is always drawn.
static bool inView(const water::Mesh& m, const DrawParams& p) {
	if (m.hi[0] < m.lo[0]) return true;
	constexpr float kMargin = 64.0f;  // water::kBoxMargin
	const float tanH = std::tan(std::clamp(p.fov, 1.0f, 175.0f) * 0.5f * 3.14159265f / 180.0f) * 1.2f;
	const float tanV = tanH / std::clamp(p.aspect, 0.1f, 20.0f);
	unsigned beyond = 31;
	for (int k = 0; k < 8 && beyond; ++k) {
		const float d[3] = { ((k & 1) ? m.hi[0] : m.lo[0]) - p.eye[0], ((k & 2) ? m.hi[1] : m.lo[1]) - p.eye[1],
		                     ((k & 4) ? m.hi[2] + kMargin : m.lo[2] - kMargin) - p.eye[2] };
		const float f = d[0] * p.fwd[0] + d[1] * p.fwd[1] + d[2] * p.fwd[2];
		const float r = d[0] * p.right[0] + d[1] * p.right[1] + d[2] * p.right[2];
		const float u = d[0] * p.up[0] + d[1] * p.up[1] + d[2] * p.up[2];
		beyond &= unsigned(f < 0) | unsigned(r > f * tanH) << 1 | unsigned(r < -f * tanH) << 2 |
		          unsigned(u > f * tanV) << 3 | unsigned(u < -f * tanV) << 4;
	}
	return beyond == 0;
}

void draw(IDirect3DDevice9* dev, const water::Frame& frame, const DrawParams& p) {
	if (!ensureResources(dev) || frame.meshes.empty()) {
		releaseCaptures();
		releaseBuffers();
		return;
	}
	// Nothing may be sampled while it is the render target.
	IDirect3DSurface9* target = nullptr;
	if (FAILED(dev->GetRenderTarget(0, &target)) || !target) {
		releaseCaptures();
		return;
	}
	D3DSURFACE_DESC desc {};
	target->GetDesc(&desc);
	void* targetTexture = nullptr;
	if (SUCCEEDED(target->GetContainer(IID_IDirect3DTexture9, &targetTexture))) {
		for (auto& c : g_captures)
			if (c == targetTexture) release(c);
		static_cast<IDirect3DTexture9*>(targetTexture)->Release();
	}
	target->Release();

	// The engine keeps its own record of the device state, so all of it is put back.
	IDirect3DStateBlock9* saved = nullptr;
	if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &saved)) || !saved) {
		setError("could not save the device state");
		releaseCaptures();
		return;
	}

	// (a pure device may refuse GetViewport: the view then covers its whole target)
	D3DVIEWPORT9 vp { 0, 0, desc.Width, desc.Height, 0, 1 };
	D3DVIEWPORT9 actual {};
	if (SUCCEEDED(dev->GetViewport(&actual)) && actual.Width) vp = actual;
	bool refraction = g_captures[kRefraction] != nullptr;
	bool reflection = g_captures[kReflection] != nullptr && !p.underwater && p.useReflection;

	dev->SetVertexDeclaration(g_decl);
	dev->SetVertexShader(g_vs);
	dev->SetPixelShader(g_ps);
	dev->SetStreamSourceFreq(0, 1);

	const std::pair<D3DRENDERSTATETYPE, DWORD> states[] = {
		{ D3DRS_ZENABLE, D3DZB_TRUE }, { D3DRS_ZWRITEENABLE, TRUE }, { D3DRS_ZFUNC, D3DCMP_LESSEQUAL },
		{ D3DRS_CULLMODE, D3DCULL_NONE }, { D3DRS_FILLMODE, D3DFILL_SOLID },
		{ D3DRS_ALPHABLENDENABLE, refraction ? FALSE : TRUE }, { D3DRS_SRCBLEND, D3DBLEND_SRCALPHA },
		{ D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA }, { D3DRS_BLENDOP, D3DBLENDOP_ADD },
		{ D3DRS_SEPARATEALPHABLENDENABLE, FALSE }, { D3DRS_ALPHATESTENABLE, FALSE },
		{ D3DRS_STENCILENABLE, FALSE }, { D3DRS_SCISSORTESTENABLE, FALSE }, { D3DRS_FOGENABLE, FALSE },
		{ D3DRS_SRGBWRITEENABLE, FALSE }, { D3DRS_DEPTHBIAS, 0 }, { D3DRS_SLOPESCALEDEPTHBIAS, 0 },
		{ D3DRS_CLIPPLANEENABLE, 0 }, { D3DRS_CLIPPING, TRUE },
		// the destination's alpha belongs to the engine
		{ D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE },
	};
	for (const auto& s : states) dev->SetRenderState(s.first, s.second);

	sampler(dev, 0, g_captures[kRefraction], false);
	sampler(dev, 1, reflection ? g_captures[kReflection] : nullptr, false);
	sampler(dev, 2, g_normal, true);
	sampler(dev, 3, g_foam, true);

	float m[16];
	viewProjection(p, m);
	dev->SetVertexShaderConstantF(0, m, 4);
	{
		bool gerstner = false;
		for (int k = 0; k < 4; ++k) gerstner = gerstner || p.gerstner[16 + k] > 0.0001f;
		const float g[4] = { std::max(p.gerstnerFade, 1.0f), 64.0f, 0, gerstner ? 1.0f : 0.0f };
		dev->SetVertexShaderConstantF(4, p.gerstner, 6);
		dev->SetVertexShaderConstantF(10, g, 1);
	}

	float repeatInv = 1.0f / std::max(p.repeat, 1.0f);
	const float c[13][4] = {
		{ p.eye[0], p.eye[1], p.eye[2], p.time },
		{ p.tint[0], p.tint[1], p.tint[2], std::max(p.clarity, 1.0f) },
		{ p.deep[0], p.deep[1], p.deep[2], p.ambient },
		{ p.sunDir[0], p.sunDir[1], p.sunDir[2], p.sun },
		{ p.fogColor[0], p.fogColor[1], p.fogColor[2], p.fogDensity },
		{ p.fogStart, p.fogEnd, std::max(p.ior, 1.0f), p.refraction },
		{ p.strength, repeatInv, refraction ? 1.0f : 0.0f, reflection ? 1.0f : 0.0f },
		{ p.motion[0], p.motion[1], p.motion[2], p.motion[3] },
		{ p.reflectZ, p.underwater ? 1.0f : 0.0f, 0.5f / std::max<DWORD>(vp.Width, 1), 0.5f / std::max<DWORD>(vp.Height, 1) },
		{ p.horizon[0], p.horizon[1], p.horizon[2], p.depth },
		{ p.zenith[0], p.zenith[1], p.zenith[2], 0 },
		{ p.right[0], p.right[1], p.fwd[0], p.fwd[1] },
		{ std::max(p.shoreFoam, 0.0f), 1.0f / std::clamp(p.shoreWidth, 1.0f, water::kShoreFar - 4), p.useDepth ? 1.0f : 0.0f, 0 },
	};
	dev->SetPixelShaderConstantF(0, &c[0][0], 13);

	int draws = 0;
	HRESULT failed = S_OK;
	IDirect3DQuery9* count = beginCount(dev, p.query);
	++g_frameNo;
	size_t uploaded = 0;
	for (const auto& mesh : frame.meshes) {
		if (!mesh || mesh->idx.empty()) continue;
		Buffers* kept = nullptr;
		if (mesh->id) {
			auto it = g_buffers.find(mesh->id);
			if (it != g_buffers.end()) {
				it->second.last = g_frameNo;
				kept = &it->second;
			}
		}
		if (!inView(*mesh, p)) continue;
		if (!kept && mesh->id && g_bufferBytes < kBufferBytesMax && uploaded < kUploadPerFrame) {
			auto seen = g_firstSeen.emplace(mesh->id, g_frameNo);
			if (!seen.second) {  // drawn before: it is worth keeping
				Buffers b;
				b.verts = static_cast<UINT>(mesh->v.size());
				b.tris = static_cast<UINT>(mesh->idx.size() / 3);
				b.bytes = mesh->v.size() * sizeof(water::Vertex) + mesh->idx.size() * sizeof(uint32_t);
				// managed first (it survives a reset by itself); a Direct3D 9Ex device has none, and then
				// the default pool is used, as for the water's textures (createMap)
				HRESULT hr = E_FAIL;
				bool ok = false;
				for (D3DPOOL pool : { g_bufferPool, D3DPOOL_DEFAULT }) {
					release(b.vb);
					release(b.ib);
					void* at = nullptr;
					hr = dev->CreateVertexBuffer(static_cast<UINT>(mesh->v.size() * sizeof(water::Vertex)), D3DUSAGE_WRITEONLY,
					                             0, pool, &b.vb, nullptr);
					if (SUCCEEDED(hr) && b.vb) hr = b.vb->Lock(0, 0, &at, 0);
					if (SUCCEEDED(hr) && at) {
						std::memcpy(at, mesh->v.data(), mesh->v.size() * sizeof(water::Vertex));
						b.vb->Unlock();
						hr = dev->CreateIndexBuffer(static_cast<UINT>(mesh->idx.size() * sizeof(uint32_t)), D3DUSAGE_WRITEONLY,
						                            D3DFMT_INDEX32, pool, &b.ib, nullptr);
						at = nullptr;
						if (SUCCEEDED(hr) && b.ib) hr = b.ib->Lock(0, 0, &at, 0);
						if (SUCCEEDED(hr) && at) {
							std::memcpy(at, mesh->idx.data(), mesh->idx.size() * sizeof(uint32_t));
							b.ib->Unlock();
							ok = true;
						}
					}
					if (ok) {
						g_bufferPool = pool;
						break;
					}
					if (pool == D3DPOOL_DEFAULT) break;
				}
				if (!ok) {
					char text[64];
					std::snprintf(text, sizeof text, "buffers refused (%08lx)", static_cast<unsigned long>(hr));
					std::lock_guard lock(g_infoMutex);
					g_info.bufferError = text;
				}
				if (ok) {
					b.last = g_frameNo;
					g_bufferBytes += b.bytes;
					uploaded += b.bytes;
					kept = &g_buffers.emplace(mesh->id, b).first->second;
				} else {  // (this device does not keep them: the old way, and not tried again)
					release(b.vb);
					release(b.ib);
					g_bufferBytes = kBufferBytesMax;
				}
			}
		}
		HRESULT hr;
		if (kept) {
			dev->SetStreamSource(0, kept->vb, 0, sizeof(water::Vertex));
			dev->SetIndices(kept->ib);
			hr = dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, kept->verts, 0, kept->tris);
		} else {
			hr = dev->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 0, static_cast<UINT>(mesh->v.size()),
			                                 static_cast<UINT>(mesh->idx.size() / 3), mesh->idx.data(),
			                                 D3DFMT_INDEX32, mesh->v.data(), sizeof(water::Vertex));
		}
		if (FAILED(hr)) failed = hr;
		else ++draws;
	}
	// let go of what is no longer in the frame (a block that was remade), now and then
	if (g_frameNo % 120 == 0) {
		for (auto it = g_buffers.begin(); it != g_buffers.end();) {
			if (it->second.last + 240 < g_frameNo) {
				g_bufferBytes -= it->second.bytes;
				release(it->second.vb);
				release(it->second.ib);
				it = g_buffers.erase(it);
			} else {
				++it;
			}
		}
		for (auto it = g_firstSeen.begin(); it != g_firstSeen.end();)
			it = it->second + 240 < g_frameNo ? g_firstSeen.erase(it) : std::next(it);
	}
	endCount(count, p.query, SUCCEEDED(failed) && draws > 0);

	saved->Apply();
	saved->Release();
	release(g_captures[kRefraction]);
	if (p.useReflection) release(g_captures[kReflection]);

	std::lock_guard lock(g_infoMutex);
	g_info.draws = draws;
	g_info.buffers = static_cast<int>(g_buffers.size());
	g_info.refraction = refraction;
	g_info.reflection = reflection;
	if (FAILED(failed)) g_info.error = "a draw call failed";
}

Info info() {
	std::lock_guard lock(g_infoMutex);
	return g_info;
}

}  // namespace render
