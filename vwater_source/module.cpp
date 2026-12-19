// Vanilla Water native module (gmcl_vwater_win64.dll). GPL-2.0 (see LICENSE).
// Derived from SheepyLord / Xenthio RTX Water's rtxwater.cpp: the Lua bindings and the
// render queue handling are theirs, the RTX Remix backend is replaced by water.cpp (CPU
// meshes) and render.cpp (Direct3D 9).
//
// Threading: GMod renders on its own thread (mat_queue_mode -2) while Lua runs on the
// main thread, and only the render thread may touch D3D9. Everything that does goes
// through the material system's call queue, behind the engine's own calls: a capture
// therefore sees the render target Lua had pushed when it asked, and the draw lands where
// the draw hook is.
//
// Lua interface: global table VWaterNative (see lua/vwater/cl_native.lua).

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define INITGUID
#include <windows.h>
#include <tlhelp32.h>

#include <GarrysMod/Lua/Interface.h>

#include "device.h"
#include "render.h"
#include "water.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

using namespace GarrysMod::Lua;

namespace {

std::string g_initError;

std::mutex g_renderErrorMutex;
std::string g_renderError;

void setRenderError(const char* e) {
	std::lock_guard lock(g_renderErrorMutex);
	g_renderError = e;
}

// ---------------------------------------------------------------- render thread

// GMod's material system has no ICallQueue object behind IMatRenderContext::GetCallQueue:
// in queued mode it returns the queued context's own CMatCallQueue, which client.dll fills
// with inlined code. This does the same, appending { next, functor } elements taken from
// the queue's inline memory stack. The render thread calls each element's functor through
// vtable slot 3 and never touches it again (it then resets the queue's memory), so a job
// deletes itself once it has run. That layout is checked against materialsystem.dll's code
// before first use; if it does not match, nothing is queued.
constexpr int kSlotGetRenderContext = 102;  // IMaterialSystem
constexpr int kSlotGetCallQueue = 145;      // IMatRenderContext
constexpr size_t kQueueStack = 0x10;        // CMatCallQueue: head, tail, then the element stack
constexpr ptrdiff_t kQueueStackSize = 0x1000000;

struct QueueElem {
	QueueElem* next;
	void* functor;
};

void* g_materials = nullptr;
int g_queueLayout = 0;  // 0 not checked yet, 1 recognised, -1 not
std::atomic<int> g_jobsQueued { 0 }, g_jobsRun { 0 };
std::atomic<DWORD> g_jobThread { 0 };
DWORD g_luaThread = 0;

template <typename R, typename... A>
R vcall(void* object, int slot, A... args) {
	using Fn = R (*)(void*, A...);
	return (*reinterpret_cast<Fn**>(object))[slot](object, args...);
}

// Laid out like the MSVC build of tier1's CFunctor: a vtable of AddRef, Release, the
// destructor and operator(). Written out by hand because this compiler's own classes give
// a virtual destructor two slots. Only operator() is called.
struct RenderJob {
	void* const* vtable;
	std::function<void()> fn;
};

int jobRef(RenderJob*) { return 1; }
void* jobDestroy(RenderJob* job, unsigned) { return job; }
void jobCall(RenderJob* job) {
	job->fn();
	g_jobThread = GetCurrentThreadId();
	++g_jobsRun;
	delete job;
}

void* const kJobVtable[] = {
	reinterpret_cast<void*>(&jobRef), reinterpret_cast<void*>(&jobRef),
	reinterpret_cast<void*>(&jobDestroy), reinterpret_cast<void*>(&jobCall),
};

// Looks for code in a module's executable sections; -1 in the pattern matches any byte.
bool findCode(HMODULE module, const std::vector<int>& pattern) {
	auto* base = reinterpret_cast<const uint8_t*>(module);
	auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
	const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
	for (int s = 0; s < nt->FileHeader.NumberOfSections; ++s, ++sec) {
		if (!(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
		const uint8_t* p = base + sec->VirtualAddress;
		size_t n = sec->Misc.VirtualSize;
		for (size_t k = 0; k + pattern.size() <= n; ++k) {
			size_t j = 0;
			while (j < pattern.size() && (pattern[j] < 0 || p[k + j] == pattern[j])) ++j;
			if (j == pattern.size()) return true;
		}
	}
	return false;
}

void pushLe32(std::vector<int>& v, uint32_t x) {
	for (int i = 0; i < 4; ++i) v.push_back(static_cast<int>((x >> (8 * i)) & 0xFF));
}

// The queue sits where the queued context's GetCallQueue says, elements are appended as
// the material system's own inlined QueueCall does, and the render thread runs and then
// resets them as expected.
bool queueLayoutOk(void* rc, char* queue) {
	auto* getQueue = (*reinterpret_cast<const uint8_t***>(rc))[kSlotGetCallQueue];
	if (getQueue[0] != 0x48 || getQueue[1] != 0x8D || getQueue[2] != 0x81 || getQueue[7] != 0xC3) return false;
	uint32_t q;
	std::memcpy(&q, getQueue + 3, 4);  // lea rax, [rcx + q]; ret
	if (queue != static_cast<char*>(rc) + q) return false;
	HMODULE ms = GetModuleHandleW(L"materialsystem.dll");
	// lea rdx,[r10+10h] ... mov rcx,[rdx]; bounds check against 1000000h; bump by 10h;
	// link at the tail ([r10+8]) or the head ([r10]); elem = { 0, functor }
	const std::vector<int> append = {
		0x49, 0x8D, 0x52, 0x10, -1, -1, -1, -1, 0x48, 0x8B, 0x0A, 0x48, 0x8B, 0xC1, 0x48, 0x2B,
		0xC2, 0x48, 0x83, 0xC0, 0x08, 0x48, 0x3D, 0x00, 0x00, 0x00, 0x01, 0x77, -1, 0x48, 0x8D, 0x41,
		0x10, 0x48, 0x89, 0x02, 0x48, 0x85, 0xC9, 0x74, -1, 0x49, 0x8B, 0x42, 0x08, 0x48, 0x85, 0xC0,
		0x74, -1, 0x48, 0x89, 0x08, 0x49, 0x89, 0x4A, 0x08, 0x48, 0xC7, 0x01, 0x00, 0x00, 0x00, 0x00,
		0x4C, 0x89, 0x49, 0x08, 0xC3, 0x49, 0x89, 0x0A, 0x49, 0x89, 0x4A, 0x08, 0x48, 0xC7, 0x01, 0x00,
		0x00, 0x00, 0x00, 0x4C, 0x89, 0x49, 0x08, 0xC3,
	};
	// mov rcx,[rbx+8]; mov rax,[rcx]; call [rax+18h]; mov rbx,[rbx]; test rbx,rbx; jne;
	// then tail = 0, stack = its start, head = 0
	std::vector<int> runner = {
		0x48, 0x8B, 0x4B, 0x08, 0x48, 0x8B, 0x01, 0xFF, 0x50, 0x18, 0x48, 0x8B, 0x1B, 0x48, 0x85, 0xDB,
		0x75, -1, 0x48, 0x8D, 0x87,
	};
	pushLe32(runner, q + 0x18);
	runner.insert(runner.end(), { 0x4C, 0x89, 0xA7 });
	pushLe32(runner, q + 0x08);
	runner.insert(runner.end(), { 0x48, 0x89, 0x87 });
	pushLe32(runner, q + 0x10);
	runner.insert(runner.end(), { 0x4C, 0x89, 0xA7 });
	pushLe32(runner, q);
	return ms && findCode(ms, append) && findCode(ms, runner);
}

const char* const kQueueError =
	"this build of GMod's material system is not recognised (render queue layout); "
	"set gmod_mcore_test 0 and mat_queue_mode 0, then reload the map";

// The queue of the frame being built, or null when the material system is not threaded.
char* callQueue(void** context) {
	void* rc = g_materials ? vcall<void*>(g_materials, kSlotGetRenderContext) : nullptr;
	if (context) *context = rc;
	return rc ? vcall<char*>(rc, kSlotGetCallQueue) : nullptr;
}

bool initMaterials() {
	if (!g_materials) {
		HMODULE ms = GetModuleHandleW(L"materialsystem.dll");
		using CreateInterfaceFn = void* (*)(const char*, int*);
		auto ci = ms ? reinterpret_cast<CreateInterfaceFn>(reinterpret_cast<void*>(GetProcAddress(ms, "CreateInterface"))) : nullptr;
		g_materials = ci ? ci("VMaterialSystem080", nullptr) : nullptr;
		if (!g_materials) {
			g_initError = "the material system interface (VMaterialSystem080) was not found";
			return false;
		}
	}
	// check the queue now if the material system is threaded (otherwise on first use)
	void* rc = nullptr;
	char* queue = callQueue(&rc);
	if (queue && g_queueLayout != 1) g_queueLayout = queueLayoutOk(rc, queue) ? 1 : -1;
	if (queue && g_queueLayout < 0) {
		g_initError = kQueueError;
		return false;
	}
	return true;
}

// The shaderapi the game runs on, by module name without ".dll": "shaderapidx9" (the default,
// and the only one this module can draw on), or what -shaderapi named ("shaderapidx12"...).
// Empty if none is found. The game loads one; if the DirectX 9 one is there it is the answer.
std::string loadedShaderApi() {
	if (GetModuleHandleW(L"shaderapidx9.dll")) return "shaderapidx9";
	std::string found;
	for (int attempt = 0; attempt < 4 && found.empty(); ++attempt) {
		// the snapshot fails with ERROR_BAD_LENGTH when a module is being loaded as it is taken
		HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
		if (snap == INVALID_HANDLE_VALUE) {
			if (GetLastError() != ERROR_BAD_LENGTH) break;
			continue;
		}
		MODULEENTRY32W e {};
		e.dwSize = sizeof e;
		for (BOOL more = Module32FirstW(snap, &e); more && found.empty(); more = Module32NextW(snap, &e)) {
			std::wstring name = e.szModule;
			if (name.size() < 13 || _wcsnicmp(name.c_str(), L"shaderapi", 9) != 0 ||
			    _wcsicmp(name.c_str() + name.size() - 4, L".dll") != 0)
				continue;
			// it is shown to the player: plain characters only
			for (size_t i = 0; i < name.size() - 4 && found.size() < 40; ++i) {
				wchar_t c = name[i];
				if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
				if ((c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') || c == L'_' || c == L'-' || c == L'.')
					found += static_cast<char>(c);
			}
		}
		CloseHandle(snap);
	}
	return found;
}

// Runs fn on the thread that drives D3D9: queued behind the frame being built, or here
// when the material system is not threaded (Lua is then the render thread). Called while
// the frame is being drawn, when the queue takes calls. False if the queue cannot be used.
bool onRenderThread(std::function<void()> fn) {
	if (!g_materials) return false;
	void* rc = nullptr;
	char* queue = callQueue(&rc);
	if (!queue) {
		fn();
		return true;
	}
	if (g_queueLayout == 0) g_queueLayout = queueLayoutOk(rc, queue) ? 1 : -1;
	if (g_queueLayout < 0) {
		setRenderError(kQueueError);
		return false;
	}
	char** stack = reinterpret_cast<char**>(queue + kQueueStack);
	char* e = *stack;
	if (!e || (e - reinterpret_cast<char*>(stack)) + 8 > kQueueStackSize) return true;  // full: skipped
	*stack = e + sizeof(QueueElem);
	auto* elem = reinterpret_cast<QueueElem*>(e);
	elem->next = nullptr;
	elem->functor = new RenderJob { kJobVtable, std::move(fn) };
	auto** head = reinterpret_cast<QueueElem**>(queue);
	auto** tail = reinterpret_cast<QueueElem**>(queue + 8);
	if (*tail) (*tail)->next = elem;
	else *head = elem;
	*tail = elem;
	++g_jobsQueued;
	return true;
}

// The game's device. Render thread only.
IDirect3DDevice9* gameDevice() {
	static IDirect3DDevice9* dev = nullptr;
	static void** slot = nullptr;
	static DWORD nextSearch = 0;
	if (dev && device::holds(slot, dev)) return dev;
	dev = nullptr;
	if (nextSearch && static_cast<LONG>(GetTickCount() - nextSearch) < 0) return nullptr;
	dev = device::findIn(GetModuleHandleW(L"shaderapidx9.dll"), &slot);
	nextSearch = 0;
	if (!dev) {
		nextSearch = GetTickCount() + 2000;  // the search is not free: not every frame
		setRenderError("the game's Direct3D 9 device was not found in shaderapidx9.dll");
	} else {
		setRenderError("");
	}
	return dev;
}

// Queued jobs run after Lua may have closed this module, so it stays loaded for the
// life of the game (it is reused, state and all, by the next map's Lua state).
void pinModule() {
	HMODULE self = nullptr;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
	                   reinterpret_cast<LPCWSTR>(&pinModule), &self);
}

// ---------------------------------------------------------------- Lua helpers

// Any server's client Lua reaches these functions: nothing it sends may be taken on trust.

constexpr double kWorld = 131072;  // far outside any map

double finite(double v, double def) { return std::isfinite(v) ? v : def; }

// A number argument, clamped.
double arg(ILuaBase* L, int index, double lo, double hi) {
	return std::clamp(finite(L->CheckNumber(index), 0), lo, hi);
}

double field(ILuaBase* L, int t, const char* name, double def) {
	L->GetField(t, name);
	double v = L->IsType(-1, Type::Number) ? L->GetNumber(-1) : def;
	L->Pop();
	return finite(v, def);
}

bool fieldBool(ILuaBase* L, int t, const char* name, bool def) {
	L->GetField(t, name);
	bool v = L->IsType(-1, Type::Bool) ? L->GetBool(-1) : def;
	L->Pop();
	return v;
}

// t[i], when it is a number.
double item(ILuaBase* L, int t, int i, double def) {
	L->PushNumber(i);
	L->GetTable(t);
	double v = L->IsType(-1, Type::Number) ? L->GetNumber(-1) : def;
	L->Pop();
	return finite(v, def);
}

// The array of numbers on top of the stack (empty if it is not a table).
std::vector<float> floats(ILuaBase* L, int maxCount) {
	std::vector<float> v;
	if (!L->IsType(-1, Type::Table)) return v;
	int t = L->Top();
	int n = std::min(L->ObjLen(t), maxCount);
	v.reserve(n);
	for (int i = 1; i <= n; ++i) {
		L->PushNumber(i);
		L->GetTable(t);
		v.push_back(static_cast<float>(L->GetNumber(-1)));
		L->Pop();
	}
	return v;
}

// t.name as a Vector or an array of numbers; leaves `out` as it is otherwise.
void fieldVec(ILuaBase* L, int t, const char* name, float* out, int count) {
	L->GetField(t, name);
	if (count == 3 && L->IsType(-1, Type::Vector)) {
		const Vector& v = L->GetVector(-1);
		if (std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z)) {
			out[0] = v.x; out[1] = v.y; out[2] = v.z;
		}
	} else if (L->IsType(-1, Type::Table)) {
		int vt = L->Top();
		for (int i = 0; i < count; ++i) out[i] = static_cast<float>(item(L, vt, i + 1, out[i]));
	}
	L->Pop();
}

// A surface polygon is flat {x1, y1, x2, y2, ...}: an even count of at least six finite
// numbers inside the world.
bool usablePolygon(const std::vector<float>& poly) {
	if (poly.size() < 6 || poly.size() % 2 != 0) return false;
	for (float v : poly)
		if (!(std::fabs(v) <= kWorld)) return false;
	return true;
}

// ---------------------------------------------------------------- Lua functions

// ShaderApi(): the shaderapi the game runs on, "shaderapidx9" for the default one (see
// loadedShaderApi). The addon asks before Init and stays off on any other: the water is
// drawn with the Direct3D 9 device inside shaderapidx9.dll, which the others do not have.
LUA_FUNCTION(Native_ShaderApi) {
	LUA->PushString(loadedShaderApi().c_str());
	return 1;
}

LUA_FUNCTION(Native_Init) {
	bool ok = initMaterials();
	if (ok && !GetModuleHandleW(L"shaderapidx9.dll")) {
		g_initError = "shaderapidx9.dll is not loaded";
		ok = false;
	}
	if (ok) water::startWorker();
	LUA->PushBool(ok);
	LUA->PushString(ok ? "" : g_initError.c_str());
	return 2;
}

// SetSurface(planes): planes = { { z = z, polys = { {x1, y1, ...}, ... } }, ... }
// (polygons counter-clockwise from above). Returns the tile count.
LUA_FUNCTION(Native_SetSurface) {
	LUA->CheckType(1, Type::Table);
	std::vector<float> planeZ;
	std::vector<std::vector<water::Poly>> polys;
	int np = std::min(LUA->ObjLen(1), 4096);
	for (int pi = 1; pi <= np; ++pi) {
		LUA->PushNumber(pi);
		LUA->GetTable(1);
		int pt = LUA->Top();
		// every plane keeps its place, usable or not: impulses refer to planes by index
		planeZ.push_back(0);
		polys.emplace_back();
		if (LUA->IsType(pt, Type::Table)) {
			planeZ.back() = static_cast<float>(std::clamp(field(LUA, pt, "z", 0), -kWorld, kWorld));
			LUA->GetField(pt, "polys");
			int list = LUA->Top();
			int npoly = LUA->IsType(list, Type::Table) ? std::min(LUA->ObjLen(list), 65536) : 0;
			for (int k = 1; k <= npoly; ++k) {
				LUA->PushNumber(k);
				LUA->GetTable(list);
				water::Poly poly = floats(LUA, 4096);
				LUA->Pop();
				if (usablePolygon(poly)) polys.back().push_back(std::move(poly));
			}
			LUA->Pop();  // polys
		}
		LUA->Pop();  // plane
	}
	LUA->PushNumber(water::setSurface(planeZ, polys));
	return 1;
}

// SetShape(key, parts): parts = { {x1, y1, z1, x2, ...}, ... }, each a convex part as a
// triangle soup in the space of the matrix that places it (see SetBodies).
LUA_FUNCTION(Native_SetShape) {
	int key = static_cast<int>(arg(LUA, 1, -2e9, 2e9));
	LUA->CheckType(2, Type::Table);
	std::vector<std::vector<float>> parts;
	int np = std::min(LUA->ObjLen(2), 256);
	for (int i = 1; i <= np; ++i) {
		LUA->PushNumber(i);
		LUA->GetTable(2);
		std::vector<float> v = floats(LUA, 9 * 8192);
		LUA->Pop();
		v.resize(v.size() - v.size() % 9);
		bool ok = !v.empty();
		for (float x : v) ok = ok && std::fabs(x) <= kWorld;
		if (ok) parts.push_back(std::move(v));
	}
	water::setShape(key, parts);
	return 0;
}

// SetBodies(time, bodies): bodies = { { entityIndex, shapeKey, matrix [, matrix ...] }, ... },
// one matrix placing every part of the shape or one per part. Every body in or near the
// water: those left out are gone.
LUA_FUNCTION(Native_SetBodies) {
	double time = finite(LUA->CheckNumber(1), 0);
	LUA->CheckType(2, Type::Table);
	std::vector<wave::BodyInput> bodies;
	int nb = std::min(LUA->ObjLen(2), 4096);
	bodies.reserve(nb);
	for (int i = 1; i <= nb; ++i) {
		LUA->PushNumber(i);
		LUA->GetTable(2);
		int bt = LUA->Top();
		if (LUA->IsType(bt, Type::Table)) {
			wave::BodyInput b;
			int n = std::min(LUA->ObjLen(bt), 258);
			b.id = static_cast<int>(std::clamp(item(LUA, bt, 1, 0), -2e9, 2e9));
			b.shape = static_cast<int>(std::clamp(item(LUA, bt, 2, 0), -2e9, 2e9));
			for (int k = 3; k <= n; ++k) {
				LUA->PushNumber(k);
				LUA->GetTable(bt);
				// a VMatrix userdata holds a row-major 4 x 4 of floats
				const float* m = LUA->GetUserType<float>(-1, Type::Matrix);
				bool ok = m != nullptr;
				for (int q = 0; ok && q < 12; ++q) ok = std::fabs(m[q]) <= kWorld;
				if (ok) {
					wave::Mat34 M;
					for (int r = 0; r < 3; ++r)
						for (int c = 0; c < 4; ++c) M.m[r][c] = m[r * 4 + c];
					b.parts.push_back(M);
				}
				LUA->Pop();
			}
			LUA->GetField(bt, "moves");
			b.moves = LUA->IsType(-1, Type::Bool) && LUA->GetBool(-1);
			LUA->Pop();
			if (!b.parts.empty()) bodies.push_back(std::move(b));
		}
		LUA->Pop();
	}
	water::queueBodies(time, std::move(bodies));
	return 0;
}

// AddImpulse(plane, x, y, depth, radius): a dent in the surface (bullets).
// Tiles() -> { plane, gx, gy, plane, gx, gy, ... }: the surface's 64-unit tiles.
LUA_FUNCTION(Native_Tiles) {
	std::vector<water::TileRef> list = water::tiles();
	LUA->CreateTable();
	double n = 0;
	for (const water::TileRef& t : list)
		for (int v : { t.plane + 1, t.gx, t.gy }) {
			LUA->PushNumber(++n);
			LUA->PushNumber(v);
			LUA->SetTable(-3);
		}
	return 1;
}

// SetDepth(plane, gx, gy, { 64 depths }) -> bool: the depth under the centre of each of the
// tile's 8 x 8 cells, row by row from its low x and y corner (0: land).
LUA_FUNCTION(Native_SetDepth) {
	int plane = static_cast<int>(arg(LUA, 1, 0, 1e6)) - 1;
	int gx = static_cast<int>(arg(LUA, 2, -1e6, 1e6));
	int gy = static_cast<int>(arg(LUA, 3, -1e6, 1e6));
	LUA->CheckType(4, Type::Table);
	constexpr int kCount = water::kDepthCells * water::kDepthCells;
	float depth[kCount];
	for (int i = 0; i < kCount; ++i) depth[i] = static_cast<float>(item(LUA, 4, i + 1, -1));
	LUA->PushBool(water::setDepth(plane, gx, gy, depth));
	return 1;
}

LUA_FUNCTION(Native_ApplyDepth) {
	water::applyDepth();
	return 0;
}

LUA_FUNCTION(Native_AddImpulse) {
	int plane = static_cast<int>(arg(LUA, 1, 0, 1e6)) - 1;
	float x = static_cast<float>(arg(LUA, 2, -kWorld, kWorld));
	float y = static_cast<float>(arg(LUA, 3, -kWorld, kWorld));
	float depth = static_cast<float>(arg(LUA, 4, -256, 256));
	float radius = static_cast<float>(arg(LUA, 5, 0, 256));
	bool carries = !LUA->IsType(6, Type::Bool) || LUA->GetBool(6);
	if (plane >= 0) water::queueImpulse(plane, x, y, depth, radius, carries);
	return 0;
}

// AddFoam(plane, x, y, radius, amount): a patch of foam, amount 0 to 1 at its middle.
LUA_FUNCTION(Native_AddFoam) {
	int plane = static_cast<int>(arg(LUA, 1, 0, 1e6)) - 1;
	float x = static_cast<float>(arg(LUA, 2, -kWorld, kWorld));
	float y = static_cast<float>(arg(LUA, 3, -kWorld, kWorld));
	float radius = static_cast<float>(arg(LUA, 4, 0, 256));
	float amount = static_cast<float>(arg(LUA, 5, 0, 1));
	if (plane >= 0 && amount > 0) water::queueFoam(plane, x, y, radius, amount);
	return 0;
}

// SetWaves{ damping, strength, headMax, tau, maxTiles, foam, foamLife, threads, maxBody }: simulation settings
// (missing ones stay as they are).
LUA_FUNCTION(Native_SetWaves) {
	LUA->CheckType(1, Type::Table);
	water::WaveSettings w;
	w.damping = field(LUA, 1, "damping", NAN);
	w.strength = field(LUA, 1, "strength", NAN);
	w.headMax = field(LUA, 1, "headMax", NAN);
	w.tau = field(LUA, 1, "tau", NAN);
	w.maxTiles = field(LUA, 1, "maxTiles", NAN);
	w.foam = field(LUA, 1, "foam", NAN);
	w.foamLife = field(LUA, 1, "foamLife", NAN);
	w.threads = field(LUA, 1, "threads", NAN);
	w.maxBody = field(LUA, 1, "maxBody", NAN);
	water::setWaves(w);
	return 0;
}

// Update(now, ex, ey, ez, fx, fy, fz, cosView, cellsPerTile, vertexBudget, near, far)
// Asks the worker for an update from this view and returns the last finished update's
// vertices, tiles and milliseconds (worker time).
LUA_FUNCTION(Native_Update) {
	double now = finite(LUA->CheckNumber(1), 0);
	water::View v;
	v.ex = static_cast<float>(arg(LUA, 2, -kWorld, kWorld));
	v.ey = static_cast<float>(arg(LUA, 3, -kWorld, kWorld));
	v.ez = static_cast<float>(arg(LUA, 4, -kWorld, kWorld));
	v.fx = static_cast<float>(arg(LUA, 5, -1, 1));
	v.fy = static_cast<float>(arg(LUA, 6, -1, 1));
	v.fz = static_cast<float>(arg(LUA, 7, -1, 1));
	v.cosView = static_cast<float>(arg(LUA, 8, -1, 1));
	v.n = static_cast<int>(arg(LUA, 9, 2, 32));
	v.budget = static_cast<int>(arg(LUA, 10, 0, 2e6));
	v.nearD = static_cast<float>(arg(LUA, 11, 0, 1e6));
	v.farD = static_cast<float>(arg(LUA, 12, 0, 1e6));
	water::requestUpdate(now, v);
	water::Stats s = water::stats();
	LUA->PushNumber(s.verts);
	LUA->PushNumber(s.tiles);
	LUA->PushNumber(s.ms);
	return 3;
}

// Pushes({ plane, x, y, rx, ry, ... }) -> { ax, ay, up+x, up-x, up+y, up-y, ... }: what the
// waves do to floating things (water.h). False while the waves are being updated.
LUA_FUNCTION(Native_Pushes) {
	LUA->CheckType(1, Type::Table);
	int n = std::min(LUA->ObjLen(1) / 5, 64);
	std::vector<water::Floater> in(n);
	for (int i = 0; i < n; ++i) {
		water::Floater& f = in[i];
		f.plane = static_cast<int>(std::clamp(item(LUA, 1, i * 5 + 1, 0), 0.0, 1e6)) - 1;
		f.x = static_cast<float>(std::clamp(item(LUA, 1, i * 5 + 2, 0), -double(kWorld), double(kWorld)));
		f.y = static_cast<float>(std::clamp(item(LUA, 1, i * 5 + 3, 0), -double(kWorld), double(kWorld)));
		f.rx = static_cast<float>(std::clamp(item(LUA, 1, i * 5 + 4, 0), 0.0, 4096.0));
		f.ry = static_cast<float>(std::clamp(item(LUA, 1, i * 5 + 5, 0), 0.0, 4096.0));
	}
	std::vector<water::Push> out;
	if (!water::pushes(in, out)) {
		LUA->PushBool(false);
		return 1;
	}
	LUA->CreateTable();
	double k = 0;
	for (const water::Push& p : out)
		for (float v : { p.ax, p.ay, p.lift[0], p.lift[1], p.lift[2], p.lift[3] }) {
			LUA->PushNumber(++k);
			LUA->PushNumber(v);
			LUA->SetTable(-3);
		}
	return 1;
}

// CaptureRefraction() / CaptureReflection(): remember the render target that is pushed
// right now as the picture of what lies below / the mirrored world, for the next Draw.
int captureCall(ILuaBase* LUA, render::Capture which) {
	LUA->PushBool(onRenderThread([which] {
		if (IDirect3DDevice9* d = gameDevice()) render::capture(d, which);
	}));
	return 1;
}

LUA_FUNCTION(Native_CaptureRefraction) { return captureCall(LUA, render::kRefraction); }
LUA_FUNCTION(Native_CaptureReflection) { return captureCall(LUA, render::kReflection); }
LUA_FUNCTION(Native_CaptureScene) { return captureCall(LUA, render::kScene); }

// The parameters of the drawing calls (see render.h).
render::DrawParams drawParams(ILuaBase* LUA) {
	LUA->CheckType(1, Type::Table);
	render::DrawParams p {};
	p.fwd[0] = 1;
	p.right[1] = -1;
	p.up[2] = 1;
	fieldVec(LUA, 1, "eye", p.eye, 3);
	fieldVec(LUA, 1, "fwd", p.fwd, 3);
	fieldVec(LUA, 1, "right", p.right, 3);
	fieldVec(LUA, 1, "up", p.up, 3);
	auto num = [&](const char* name, float& out, double lo, double hi) {
		out = static_cast<float>(std::clamp(field(LUA, 1, name, out), lo, hi));
	};
	num("fov", p.fov, 1, 175);
	num("aspect", p.aspect, 0.1, 20);
	num("znear", p.znear, 0.1, 1000);
	num("zfar", p.zfar, 1001, 1e7);
	num("time", p.time, -1e7, 1e7);
	fieldVec(LUA, 1, "tint", p.tint, 3);
	num("clarity", p.clarity, 1, 1e6);
	num("ior", p.ior, 1, 3);
	fieldVec(LUA, 1, "deep", p.deep, 3);
	num("ambient", p.ambient, 0, 4);
	fieldVec(LUA, 1, "sunDir", p.sunDir, 3);
	num("sun", p.sun, 0, 10);
	fieldVec(LUA, 1, "fogColor", p.fogColor, 3);
	num("fogDensity", p.fogDensity, 0, 1);
	num("fogStart", p.fogStart, -1e7, 1e7);
	num("fogEnd", p.fogEnd, -1e7, 1e7);
	num("strength", p.strength, 0, 8);
	num("repeatUnits", p.repeat, 1, 1e6);
	fieldVec(LUA, 1, "motion", p.motion, 4);
	num("reflectZ", p.reflectZ, -kWorld, kWorld);
	num("refraction", p.refraction, 0, 8);
	num("depth", p.depth, 0, 4096);
	p.useDepth = fieldBool(LUA, 1, "useDepth", true);
	num("shoreFoam", p.shoreFoam, 0, 4);
	num("shoreWidth", p.shoreWidth, 1, 60);
	fieldVec(LUA, 1, "gerstner", p.gerstner, 24);
	num("gerstnerFade", p.gerstnerFade, 1, 4096);
	{
		// (the water's box is judged with a margin of 64 units: the waves stay inside it)
		float total = 0;
		for (float& w : p.gerstner)
			if (!std::isfinite(w)) w = 0;
		for (int k = 0; k < 4; ++k) {
			p.gerstner[16 + k] = std::clamp(p.gerstner[16 + k], 0.0f, 40.0f);
			p.gerstner[20 + k] = std::clamp(p.gerstner[20 + k], 0.0f, 1.0f);
			total += p.gerstner[16 + k];
		}
		if (total > 40.0f)
			for (int k = 0; k < 4; ++k) p.gerstner[16 + k] *= 40.0f / total;
	}
	p.underwater = fieldBool(LUA, 1, "underwater", false);
	p.useReflection = fieldBool(LUA, 1, "useReflection", true);
	// (a whole number, kept exact: not through num, which makes floats)
	p.query = static_cast<uint32_t>(std::clamp(field(LUA, 1, "query", 0), 0.0, 4.0e9));
	fieldVec(LUA, 1, "horizon", p.horizon, 3);
	fieldVec(LUA, 1, "zenith", p.zenith, 3);
	num("surfaceZ", p.surfaceZ, -kWorld, kWorld);
	num("wobble", p.wobble, 0, 4);
	num("rays", p.rays, 0, 4);
	return p;
}

// Draw(params): draws the water into the current view. Returns false if the render queue
// cannot be used (the module must then be left alone).
LUA_FUNCTION(Native_Draw) {
	render::DrawParams p = drawParams(LUA);

	std::shared_ptr<const water::Frame> frame = water::frame();
	LUA->PushBool(onRenderThread([p, frame = std::move(frame)] {
		IDirect3DDevice9* d = gameDevice();
		if (!d) return;
		static const water::Frame empty;
		render::draw(d, frame ? *frame : empty, p);
	}));
	return 1;
}

// DrawSky(params): the sky where nothing was drawn, for an eye under water.
LUA_FUNCTION(Native_DrawSky) {
	render::DrawParams p = drawParams(LUA);
	LUA->PushBool(onRenderThread([p] {
		if (IDirect3DDevice9* d = gameDevice()) render::drawSky(d, p);
	}));
	return 1;
}

// DrawUnderwater(params): redraws the view captured with CaptureScene, as seen in water.
LUA_FUNCTION(Native_DrawUnderwater) {
	render::DrawParams p = drawParams(LUA);
	LUA->PushBool(onRenderThread([p] {
		if (IDirect3DDevice9* d = gameDevice()) render::drawUnderwater(d, p);
	}));
	return 1;
}

// Lets go of captures no Draw is going to use, so they cannot hold up a device reset.
LUA_FUNCTION(Native_ReleaseCaptures) {
	onRenderThread([] { render::releaseCaptures(); });
	return 0;
}

// Visible(params): whether any water can be in the view that Draw(params) would draw into
// (its eye, fwd, right, up, fov and aspect).
LUA_FUNCTION(Native_Visible) {
	LUA->CheckType(1, Type::Table);
	water::Frustum v { {}, { 1, 0, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, 1, 1 };
	fieldVec(LUA, 1, "eye", v.eye, 3);
	fieldVec(LUA, 1, "fwd", v.fwd, 3);
	fieldVec(LUA, 1, "right", v.right, 3);
	fieldVec(LUA, 1, "up", v.up, 3);
	const double fov = std::clamp(field(LUA, 1, "fov", 90), 1.0, 175.0);
	const double aspect = std::clamp(field(LUA, 1, "aspect", 1.7), 0.1, 20.0);
	// (judged a little wider than drawn, to be on the safe side)
	v.tanH = static_cast<float>(std::tan(fov * 0.5 * 3.14159265 / 180.0) * 1.1);
	v.tanV = static_cast<float>(v.tanH / aspect);
	LUA->PushBool(water::visible(v));
	return 1;
}

// HiddenSince(): the `query` number of the first of the latest Draws that showed no pixel
// of water, if they all have for some frames; else 0.
LUA_FUNCTION(Native_HiddenSince) {
	LUA->PushNumber(render::hiddenSince());
	return 1;
}

// ForgetSeen(): drops what HiddenSince goes by, and the counts under way.
LUA_FUNCTION(Native_ForgetSeen) {
	onRenderThread([] { render::forgetSeen(); });
	return 0;
}

LUA_FUNCTION(Native_ClearRipples) {
	water::clearRipples();
	return 0;
}

LUA_FUNCTION(Native_Shutdown) {
	water::destroyAll();
	return 0;
}

LUA_FUNCTION(Native_Stats) {
	water::Stats s = water::stats();
	render::Info info = render::info();
	std::string error = info.error;
	{
		std::lock_guard lock(g_renderErrorMutex);
		if (!g_renderError.empty()) error = g_renderError;
	}
	LUA->CreateTable();
	auto num = [&](const char* name, double v) {
		LUA->PushNumber(v);
		LUA->SetField(-2, name);
	};
	num("verts", s.verts);
	num("tiles", s.tiles);
	num("ms", s.ms);
	num("simTiles", s.simTiles);
	num("bodies", s.bodies);
	num("simMs", s.simMs);
	num("bodyMs", s.bodyMs);
	num("simSleeping", s.simSleeping);
	num("waveMs", s.waveMs);
	num("foamMs", s.foamMs);
	num("simSteps", s.simSteps);
	num("threads", s.threads);
	num("staticMeshes", s.staticMeshes);
	num("tilesTotal", s.tilesTotal);
	num("draws", info.draws);
	num("buffers", info.buffers);
	LUA->PushString(info.bufferError.c_str()); LUA->SetField(-2, "bufferError");
	num("jobsQueued", g_jobsQueued);
	num("jobsRun", g_jobsRun);
	LUA->PushBool(g_jobThread != 0 && g_jobThread != g_luaThread); LUA->SetField(-2, "jobsOnRenderThread");
	LUA->PushBool(info.refraction); LUA->SetField(-2, "refraction");
	LUA->PushBool(info.reflection); LUA->SetField(-2, "reflection");
	LUA->PushString(error.c_str()); LUA->SetField(-2, "renderError");
	return 1;
}

}  // namespace

GMOD_MODULE_OPEN() {
	pinModule();
	g_luaThread = GetCurrentThreadId();
	LUA->PushSpecial(SPECIAL_GLOB);
	LUA->CreateTable();
	const std::pair<const char*, CFunc> functions[] = {
		{ "ShaderApi", Native_ShaderApi }, { "Init", Native_Init }, { "SetSurface", Native_SetSurface }, { "SetShape", Native_SetShape },
		{ "Tiles", Native_Tiles }, { "SetDepth", Native_SetDepth }, { "ApplyDepth", Native_ApplyDepth },
		{ "SetBodies", Native_SetBodies }, { "AddImpulse", Native_AddImpulse }, { "AddFoam", Native_AddFoam },
		{ "SetWaves", Native_SetWaves }, { "Pushes", Native_Pushes },
		{ "Update", Native_Update }, { "CaptureRefraction", Native_CaptureRefraction },
		{ "CaptureReflection", Native_CaptureReflection }, { "Draw", Native_Draw },
		{ "ReleaseCaptures", Native_ReleaseCaptures }, { "CaptureScene", Native_CaptureScene },
		{ "DrawSky", Native_DrawSky }, { "DrawUnderwater", Native_DrawUnderwater }, { "ClearRipples", Native_ClearRipples },
		{ "Shutdown", Native_Shutdown }, { "Stats", Native_Stats }, { "Visible", Native_Visible },
		{ "HiddenSince", Native_HiddenSince }, { "ForgetSeen", Native_ForgetSeen },
	};
	for (const auto& f : functions) {
		LUA->PushCFunction(f.second);
		LUA->SetField(-2, f.first);
	}
	LUA->PushNumber(13);  // the addon checks it (cl_native.lua)
	LUA->SetField(-2, "Version");
	LUA->SetField(-2, "VWaterNative");
	LUA->Pop();
	return 0;
}

GMOD_MODULE_CLOSE() {
	water::stopWorker();
	water::destroyAll();
	return 0;
}
