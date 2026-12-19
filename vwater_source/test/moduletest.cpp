// Runs the real module DLL the way the game would, as far as that goes without the game: a
// stand-in ILuaBase, stand-in materialsystem.dll and shaderapidx9.dll next to this program,
// a pure Direct3D 9 device, both threading modes and nonsense arguments.
//     moduletest.exe <output folder>      (the three DLLs in the current folder)
// GPL-2.0 (see LICENSE).
#define INITGUID
#include <GarrysMod/Lua/Interface.h>

#include "scene.h"

#include <tlhelp32.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace GarrysMod::Lua;

namespace {

struct Value;
using Table = std::map<std::string, Value>;
struct Matrix {
	ILuaBase::UserData ud;
	float m[16];
};
struct Value {
	int type = Type::Nil;
	double n = 0;
	std::string s;
	std::shared_ptr<Table> t;
	std::shared_ptr<Matrix> mat;
	CFunc f = nullptr;
	Vector v;
};

std::string keyOf(const Value& v) {
	return v.type == Type::Number ? "#" + std::to_string(static_cast<long long>(v.n)) : "s" + v.s;
}

Value num(double n) { Value v; v.type = Type::Number; v.n = n; return v; }
Value str(const std::string& s) { Value v; v.type = Type::String; v.s = s; return v; }
Value boolValue(bool b) { Value v; v.type = Type::Bool; v.n = b; return v; }
Value vec(float x, float y, float z) { Value v; v.type = Type::Vector; v.v.x = x; v.v.y = y; v.v.z = z; return v; }
Value table() { Value v; v.type = Type::Table; v.t = std::make_shared<Table>(); return v; }
Value arr(const std::vector<Value>& items) {
	Value v = table();
	for (size_t i = 0; i < items.size(); ++i) (*v.t)[keyOf(num(i + 1.0))] = items[i];
	return v;
}
Value nums(const std::vector<double>& items) {
	std::vector<Value> v;
	for (double d : items) v.push_back(num(d));
	return arr(v);
}
Value rec(std::initializer_list<std::pair<const char*, Value>> fields) {
	Value v = table();
	for (const auto& f : fields) (*v.t)[keyOf(str(f.first))] = f.second;
	return v;
}
Value matrix(float x, float y, float z) {
	Value v;
	v.type = Type::Matrix;
	v.mat = std::make_shared<Matrix>();
	const float m[16] = { 1, 0, 0, x, 0, 1, 0, y, 0, 0, 1, z, 0, 0, 0, 1 };
	std::memcpy(v.mat->m, m, sizeof m);
	v.mat->ud.data = v.mat->m;
	v.mat->ud.type = static_cast<unsigned char>(Type::Matrix);
	return v;
}

[[noreturn]] void die(const char* what) {
	std::printf("mock Lua: %s\n", what);
	std::exit(2);
}

class Mock : public ILuaBase {
public:
	std::vector<Value> stack;
	Value globals = table();

	Value& at(int i) {
		static Value none;
		if (i == INDEX_GLOBAL) return globals;
		int k = i > 0 ? i - 1 : static_cast<int>(stack.size()) + i;
		if (k < 0 || k >= static_cast<int>(stack.size())) { none = Value {}; return none; }
		return stack[k];
	}
	Value popValue() {
		if (stack.empty()) die("stack underflow");
		Value v = stack.back();
		stack.pop_back();
		return v;
	}

	int Top() override { return static_cast<int>(stack.size()); }
	void Push(int i) override { Value v = at(i); stack.push_back(v); }
	void Pop(int n) override { while (n-- > 0) popValue(); }
	void GetTable(int i) override {
		Value t = at(i), k = popValue(), out;
		if (t.type == Type::Table && t.t->count(keyOf(k))) out = (*t.t)[keyOf(k)];
		stack.push_back(out);
	}
	void GetField(int i, const char* name) override {
		Value t = at(i), out;
		if (t.type == Type::Table && t.t->count(keyOf(str(name)))) out = (*t.t)[keyOf(str(name))];
		stack.push_back(out);
	}
	void SetField(int i, const char* name) override {
		Value t = at(i), v = popValue();
		if (t.type != Type::Table) die("SetField on a non-table");
		(*t.t)[keyOf(str(name))] = v;
	}
	void CreateTable() override { stack.push_back(table()); }
	void SetTable(int i) override {
		Value t = at(i), v = popValue(), k = popValue();
		if (t.type != Type::Table) die("SetTable on a non-table");
		(*t.t)[keyOf(k)] = v;
	}
	void SetMetaTable(int) override { die("SetMetaTable"); }
	bool GetMetaTable(int) override { die("GetMetaTable"); }
	void Call(int, int) override { die("Call"); }
	int PCall(int, int, int) override { die("PCall"); }
	int Equal(int, int) override { die("Equal"); }
	int RawEqual(int, int) override { die("RawEqual"); }
	void Insert(int) override { die("Insert"); }
	void Remove(int) override { die("Remove"); }
	int Next(int) override { die("Next"); }
	void* NewUserdata(unsigned int) override { die("NewUserdata"); }
	void ThrowError(const char* e) override { die(e); }
	void CheckType(int i, int type) override { if (at(i).type != type) die("CheckType failed"); }
	void ArgError(int, const char* e) override { die(e); }
	void RawGet(int) override { die("RawGet"); }
	void RawSet(int) override { die("RawSet"); }
	const char* GetString(int i, unsigned int*) override { return at(i).s.c_str(); }
	double GetNumber(int i) override { return at(i).type == Type::Number ? at(i).n : 0; }
	bool GetBool(int i) override { return at(i).type == Type::Bool && at(i).n != 0; }
	CFunc GetCFunction(int i) override { return at(i).f; }
	void* GetUserdata(int i) override { return at(i).mat ? &at(i).mat->ud : nullptr; }
	void PushNil() override { stack.push_back({}); }
	void PushString(const char* s, unsigned int) override { stack.push_back(str(s)); }
	void PushNumber(double n) override { stack.push_back(num(n)); }
	void PushBool(bool b) override { stack.push_back(boolValue(b)); }
	void PushCFunction(CFunc f) override { Value v; v.type = Type::Function; v.f = f; stack.push_back(v); }
	void PushCClosure(CFunc, int) override { die("PushCClosure"); }
	void PushUserdata(void*) override { die("PushUserdata"); }
	int ReferenceCreate() override { die("ReferenceCreate"); }
	void ReferenceFree(int) override { die("ReferenceFree"); }
	void ReferencePush(int) override { die("ReferencePush"); }
	void PushSpecial(int type) override { if (type != SPECIAL_GLOB) die("PushSpecial"); stack.push_back(globals); }
	bool IsType(int i, int type) override { return at(i).type == type; }
	int GetType(int i) override { return at(i).type; }
	const char* GetTypeName(int) override { return "?"; }
	void CreateMetaTableType(const char*, int) override { die("CreateMetaTableType"); }
	const char* CheckString(int i) override { CheckType(i, Type::String); return at(i).s.c_str(); }
	double CheckNumber(int i) override { CheckType(i, Type::Number); return at(i).n; }
	int ObjLen(int i) override {
		Value v = at(i);
		if (v.type != Type::Table) return 0;
		int n = 0;
		while (v.t->count(keyOf(num(n + 1.0)))) ++n;
		return n;
	}
	const QAngle& GetAngle(int i) override { return at(i).v; }
	const Vector& GetVector(int i) override { return at(i).v; }
	void PushAngle(const QAngle&) override { die("PushAngle"); }
	void PushVector(const Vector&) override { die("PushVector"); }
	void SetState(lua_State*) override {}
	int CreateMetaTable(const char*) override { die("CreateMetaTable"); }
	bool PushMetaTable(int) override { die("PushMetaTable"); }
	void PushUserType(void*, int) override { die("PushUserType"); }
	void SetUserType(int, void*) override { die("SetUserType"); }
};

Mock g_lua;
lua_State g_state {};
int g_fails = 0;

void check(bool ok, const char* what) {
	std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok) ++g_fails;
}

std::vector<Value> call(const char* name, std::vector<Value> args = {}) {
	Value lib = (*g_lua.globals.t)[keyOf(str("VWaterNative"))];
	if (lib.type != Type::Table) die("no VWaterNative table");
	Value fn = (*lib.t)[keyOf(str(name))];
	if (!fn.f) die(name);
	g_lua.stack = std::move(args);
	int n = fn.f(&g_state);
	std::vector<Value> out(g_lua.stack.end() - n, g_lua.stack.end());
	g_lua.stack.clear();
	return out;
}

Value stats() { return call("Stats")[0]; }
double stat(const Value& s, const char* name) { return (*s.t)[keyOf(str(name))].n; }
std::string statStr(const Value& s, const char* name) { return (*s.t)[keyOf(str(name))].s; }

// a 40 x 40 x 40 box as a triangle soup
Value boxPart() {
	std::vector<double> v;
	const float h = 20;
	auto tri = [&](int axis, float side) {
		const float q[6][2] = { { -h, -h }, { h, -h }, { h, h }, { -h, -h }, { h, h }, { -h, h } };
		for (auto& c : q) {
			float p[3];
			p[axis] = side; p[(axis + 1) % 3] = c[0]; p[(axis + 2) % 3] = c[1];
			v.insert(v.end(), { p[0], p[1], p[2] });
		}
	};
	for (int a = 0; a < 3; ++a) { tri(a, -h); tri(a, h); }
	return arr({ nums(v) });
}

void update(double now) {
	call("Update", { num(now), num(0), num(-150), num(170), num(0), num(0.9), num(-0.43), num(0.2), num(16), num(60000),
	                 num(900), num(5000) });
}

// Threads of this process.
int threadCount() {
	HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
	THREADENTRY32 e {};
	e.dwSize = sizeof e;
	int n = 0;
	for (BOOL more = Thread32First(all, &e); more; more = Thread32Next(all, &e)) n += e.th32OwnerProcessID == GetCurrentProcessId();
	CloseHandle(all);
	return n;
}

std::vector<char> readFile(const std::string& path) {
	std::vector<char> v;
	if (FILE* f = std::fopen(path.c_str(), "rb")) {
		char buf[65536];
		size_t n;
		while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) v.insert(v.end(), buf, buf + n);
		std::fclose(f);
	}
	return v;
}

// The game running on another shaderapi (-shaderapi shaderapidx12): its DLL is loaded instead of
// shaderapidx9.dll. The module says which one it is, and Init refuses and starts nothing.
int otherShaderApi(const std::string& api) {
	HMODULE ms = LoadLibraryA(".\\materialsystem.dll");
	HMODULE sa = LoadLibraryA((".\\" + api + ".dll").c_str());
	HMODULE mod = LoadLibraryA(".\\gmcl_vwater_win64.dll");
	check(ms && sa && mod, "the DLLs load");
	if (!(ms && sa && mod)) return 1;
	auto open = reinterpret_cast<int (*)(lua_State*)>(reinterpret_cast<void*>(GetProcAddress(mod, "gmod13_open")));
	auto close = reinterpret_cast<int (*)(lua_State*)>(reinterpret_cast<void*>(GetProcAddress(mod, "gmod13_close")));
	check(open && close, "gmod13_open and gmod13_close are exported");
	if (!(open && close)) return 1;
	g_state.luabase = &g_lua;
	const int before = threadCount();
	open(&g_state);
	Value lib = (*g_lua.globals.t)[keyOf(str("VWaterNative"))];
	check(lib.type == Type::Table && (*lib.t)[keyOf(str("Version"))].n == 13, "the module is version 13");
	check(call("ShaderApi")[0].s == api, ("ShaderApi says " + api).c_str());
	auto init = call("Init");
	check(init[0].n == 0 && !init[1].s.empty(), ("Init refuses: " + init[1].s).c_str());
	Sleep(100);
	check(threadCount() <= before, "...and starts no thread");
	close(&g_state);
	std::printf(g_fails ? "FAILED (%d)\n" : "PASSED\n", g_fails);
	return g_fails;
}

}  // namespace

int main(int argc, char** argv) {
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	std::string out = argc > 1 ? argv[1] : ".";
	if (argc > 2 && std::string(argv[2]) != "shaderapidx9") return otherShaderApi(argv[2]);
	using namespace scn;
	WNDCLASSA wc {}; wc.lpfnWndProc = DefWindowProcA; wc.lpszClassName = "m"; wc.hInstance = GetModuleHandleA(nullptr);
	RegisterClassA(&wc);
	HWND win = CreateWindowA("m", "m", WS_POPUP, 0, 0, W, H, nullptr, nullptr, wc.hInstance, nullptr);
	IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
	D3DPRESENT_PARAMETERS pp {};
	pp.Windowed = TRUE; pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.BackBufferFormat = D3DFMT_X8R8G8B8;
	pp.BackBufferWidth = W; pp.BackBufferHeight = H; pp.EnableAutoDepthStencil = TRUE; pp.AutoDepthStencilFormat = D3DFMT_D24S8;
	IDirect3DDevice9* d = nullptr;
	if (FAILED(d3d->CreateDevice(0, D3DDEVTYPE_HAL, win,
	                             D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_PUREDEVICE | D3DCREATE_MULTITHREADED, &pp, &d))) {
		std::printf("no device\n");
		return 1;
	}

	HMODULE ms = LoadLibraryA(".\\materialsystem.dll"), sa = LoadLibraryA(".\\shaderapidx9.dll");
	HMODULE mod = LoadLibraryA(".\\gmcl_vwater_win64.dll");
	check(ms && sa && mod, "the DLLs load");
	if (!(ms && sa && mod)) return 1;
	auto proc = [](HMODULE m, const char* n) { return reinterpret_cast<void*>(GetProcAddress(m, n)); };
	reinterpret_cast<void (*)(void*)>(proc(sa, "SetDevice"))(d);
	auto setQueued = reinterpret_cast<void (*)(bool)>(proc(ms, "SetQueued"));
	auto queueCall = reinterpret_cast<void (*)(std::function<void()>*)>(proc(ms, "QueueCall"));
	auto runQueue = reinterpret_cast<int (*)()>(proc(ms, "RunQueue"));
	auto open = reinterpret_cast<int (*)(lua_State*)>(proc(mod, "gmod13_open"));
	auto close = reinterpret_cast<int (*)(lua_State*)>(proc(mod, "gmod13_close"));
	check(open && close, "gmod13_open and gmod13_close are exported");

	g_state.luabase = &g_lua;
	open(&g_state);
	check(g_lua.stack.empty(), "opening leaves the stack empty");
	check((*(*g_lua.globals.t)[keyOf(str("VWaterNative"))].t)[keyOf(str("Version"))].n == 13, "the module is version 13");
	check(call("ShaderApi")[0].s == "shaderapidx9", "ShaderApi says shaderapidx9");
	auto init = call("Init");
	check(init[0].n == 1, ("Init " + init[1].s).c_str());

	Value pool = nums({ -512, 0, 512, 0, 512, 1024, -512, 1024 });
	Value planes = arr({ rec({ { "z", num(0) }, { "polys", arr({ pool }) } }) });
	check(call("SetSurface", { planes })[0].n == 256, "SetSurface makes 256 tiles");
	Value list = call("Tiles")[0];
	check(list.type == Type::Table && list.t->size() == 256 * 3, "Tiles lists them");
	auto entry = [&](int i) { return (*list.t)[keyOf(num(i))]; };
	check(call("SetDepth", { entry(1), entry(2), entry(3), nums(std::vector<double>(64, 40.0)) })[0].n == 1, "SetDepth accepted");
	check(call("SetDepth", { num(1), num(500), num(500), nums({}) })[0].n == 0, "...not for a tile there is not");
	call("ApplyDepth");
	check(g_lua.stack.empty(), "...leaving the stack empty");
	call("SetShape", { num(1), boxPart() });
	call("SetWaves", { rec({ { "damping", num(0.35) }, { "strength", num(1) }, { "maxTiles", num(1500) } }) });
	double t = 1.0;
	for (int i = 0; i < 100; ++i, t += 1.0 / 60) {
		call("SetBodies", { num(t), arr({ arr({ num(7), num(1), matrix(-300.0f + 5 * i, 300, -4) }) }) });
		if (i == 40) call("AddImpulse", { num(1), num(180), num(520), num(7), num(14) });
		update(t);
		Sleep(4);
	}
	Sleep(100);
	Value s = stats();
	std::printf("      tiles %g, simulated %g, bodies %g, verts %g, %.2f ms\n", stat(s, "tiles"), stat(s, "simTiles"),
	            stat(s, "bodies"), stat(s, "verts"), stat(s, "ms"));
	check(stat(s, "tiles") > 0 && stat(s, "verts") > 0 && stat(s, "bodies") == 1, "a moving body makes waves");
	// what the waves do to floating things: those of a swimmer, here, going by one
	double strongest = 0;
	size_t answers = 0;
	call("ClearRipples");
	for (int i = 0; i < 150; ++i, t += 1.0 / 60) {
		Value swimmer = arr({ num(8), num(1), matrix(-160.0f + 2.5f * i, 260, -4) });
		(*swimmer.t)[keyOf(str("moves"))] = boolValue(true);
		call("SetBodies", { num(t), arr({ swimmer }) });
		update(t);
		Sleep(4);
		Value got = call("Pushes", { nums({ 1, 40, 320, 16, 16 }) })[0];
		if (got.type != Type::Table) continue;
		answers = got.t->size();
		for (int k = 1; k <= 6; ++k) strongest = std::max(strongest, std::fabs((*got.t)[keyOf(num(k))].n));
	}
	std::printf("      strongest push %.2f\n", strongest);
	check(answers == 6 && strongest > 1, "a swimmer's waves push a floating thing");
	Sleep(20);
	check(call("Pushes", { arr({}) })[0].type == Type::Table, "nothing floating is fine");
	// foam alone, on still water, is drawn too
	call("ClearRipples");
	call("AddFoam", { num(1), num(0), num(300), num(24), num(1) });
	for (int i = 0; i < 20; ++i, t += 1.0 / 60) { update(t); Sleep(4); }
	Sleep(100);
	check(stat(stats(), "tiles") > 0 && stat(stats(), "verts") > 0, "a patch of foam is drawn");

	IDirect3DTexture9 *refr = nullptr, *refl = nullptr;
	d->CreateTexture(W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &refr, nullptr);
	d->CreateTexture(W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &refl, nullptr);
	IDirect3DSurface9 *back = nullptr, *refrS = nullptr, *reflS = nullptr;
	d->GetRenderTarget(0, &back); refr->GetSurfaceLevel(0, &refrS); refl->GetSurfaceLevel(0, &reflS);

	render::DrawParams c;
	camera(c, 0, -150, 170, 0.45f, 1);
	Value params = rec({
		{ "eye", vec(c.eye[0], c.eye[1], c.eye[2]) }, { "fwd", vec(c.fwd[0], c.fwd[1], c.fwd[2]) },
		{ "right", vec(c.right[0], c.right[1], c.right[2]) }, { "up", vec(c.up[0], c.up[1], c.up[2]) },
		{ "fov", num(c.fov) }, { "aspect", num(c.aspect) }, { "znear", num(c.znear) }, { "zfar", num(c.zfar) },
		{ "time", num(t) }, { "tint", nums({ 0.5, 0.8, 0.85 }) }, { "repeatUnits", num(256) }, { "strength", num(0.6) },
		{ "motion", nums({ 0.05, 0.035, -0.03, -0.055 }) }, { "reflectZ", num(0) },
	});
	check(call("Visible", { params })[0].n == 1, "water ahead can be seen");
	{
		Value away = rec({ { "eye", vec(c.eye[0], c.eye[1], c.eye[2]) }, { "fwd", vec(0, -1, 0) }, { "right", vec(-1, 0, 0) },
		                   { "up", vec(0, 0, 1) }, { "fov", num(c.fov) }, { "aspect", num(c.aspect) } });
		check(call("Visible", { away })[0].n == 0 && g_lua.stack.empty(), "...with it all behind, none");
	}
	std::vector<V> world = scene();
	// what the game does for one view; `queued` hands the game's own part to the queue too
	auto frameOf = [&](bool queued) {
		auto engine = [&](std::function<void()> fn) {
			if (queued) queueCall(&fn);
			else fn();
		};
		engine([&] {
			d->BeginScene();
			d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFF7090C0, 1, 0);
			drawScene(d, world, c);
			d->StretchRect(back, nullptr, refrS, nullptr, D3DTEXF_NONE);
			d->SetRenderTarget(0, refrS);
		});
		check(call("CaptureRefraction")[0].n == 1, "CaptureRefraction accepted");
		engine([&] { d->SetRenderTarget(0, back); });
		check(call("Draw", { params })[0].n == 1, "Draw accepted");
		engine([&] { d->EndScene(); });
	};

	frameOf(false);
	s = stats();
	check(stat(s, "draws") > 0 && stat(s, "refraction") == 1 && statStr(s, "renderError").empty(),
	      ("direct mode draws " + statStr(s, "renderError")).c_str());
	save(d, out + "/module_direct.bmp");

	// Gerstner waves are moved by the vertex shader: the picture changes with them, and is
	// as it was when they have no height
	{
		auto picture = [&](const char* name) {
			frameOf(false);
			save(d, out + "/" + name);
			return readFile(out + "/" + name);
		};
		const double k = 6.2831853 / 1000;
		(*params.t)[keyOf(str("gerstner"))] = nums({ 1, 0, 0, 0,  0, 1, 1, 1,  k, k, k, k,  0.3, 0, 0, 0,  40, 0, 0, 0,  0.5, 0, 0, 0 });
		auto g1 = picture("module_gerstner.bmp");
		check(statStr(stats(), "renderError").empty() && stat(stats(), "draws") > 0, "water draws with Gerstner waves");
		check(!g1.empty() && g1 != readFile(out + "/module_direct.bmp"), "...and they change how the water looks");
		(*params.t)[keyOf(str("gerstner"))] = nums(std::vector<double>(24, 0.0));
		auto g0 = picture("module_gerstner_off.bmp");
		check(!g0.empty() && g0 == readFile(out + "/module_direct.bmp"), "...and with no height the water looks as it did");
		(*params.t).erase(keyOf(str("gerstner")));
	}

	d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF000000, 1, 0);
	setQueued(true);
	frameOf(true);
	check(stat(stats(), "jobsQueued") == 2 && stat(stats(), "jobsRun") == 0, "queued mode only queues");
	int ran = 0;
	std::thread([&] { ran = runQueue(); }).join();
	s = stats();
	check(ran == 5 && stat(s, "jobsRun") == 2 && stat(s, "jobsOnRenderThread") == 1, "the render thread runs the jobs in order");
	check(stat(s, "refraction") == 1 && statStr(s, "renderError").empty(), "queued mode draws with the capture");
	save(d, out + "/module_queued.bmp");
	auto a = readFile(out + "/module_direct.bmp"), b = readFile(out + "/module_queued.bmp");
	check(!a.empty() && a == b, "both modes give the same picture");

	// a reflection capture survives a draw of another view
	std::function<void()> bind = [&] { d->SetRenderTarget(0, reflS); d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFFFF0000, 1, 0); };
	queueCall(&bind);
	call("CaptureReflection");
	std::function<void()> unbind = [&] { d->SetRenderTarget(0, back); d->BeginScene(); };
	queueCall(&unbind);
	(*params.t)[keyOf(str("useReflection"))] = boolValue(false);
	call("Draw", { params });
	runQueue();
	check(stat(stats(), "reflection") == 0, "another view leaves the reflection out");
	(*params.t)[keyOf(str("useReflection"))] = boolValue(true);
	call("Draw", { params });
	std::function<void()> end = [&] { d->EndScene(); };
	queueCall(&end);
	runQueue();
	check(stat(stats(), "reflection") == 1, "...and the main view still has it");

	// the passes for an eye under water, through the queue like the rest
	(*params.t)[keyOf(str("surfaceZ"))] = num(200);
	(*params.t)[keyOf(str("wobble"))] = num(1);
	(*params.t)[keyOf(str("rays"))] = num(1);
	std::function<void()> u1 = [&] { d->SetRenderTarget(0, back); d->BeginScene(); };
	queueCall(&u1);
	check(call("DrawSky", { params })[0].n == 1, "DrawSky accepted");
	std::function<void()> u2 = [&] { d->EndScene(); d->StretchRect(back, nullptr, refrS, nullptr, D3DTEXF_NONE);
	                                 d->SetRenderTarget(0, refrS); };
	queueCall(&u2);
	check(call("CaptureScene")[0].n == 1, "CaptureScene accepted");
	std::function<void()> u3 = [&] { d->SetRenderTarget(0, back); d->BeginScene(); };
	queueCall(&u3);
	check(call("DrawUnderwater", { params })[0].n == 1, "DrawUnderwater accepted");
	std::function<void()> u4 = [&] { d->EndScene(); };
	queueCall(&u4);
	runQueue();
	check(statStr(stats(), "renderError").empty(), ("the underwater passes run " + statStr(stats(), "renderError")).c_str());

	// a capture nobody draws with must not block a reset
	std::function<void()> bind2 = [&] { d->SetRenderTarget(0, reflS); };
	queueCall(&bind2);
	call("CaptureReflection");
	call("CaptureScene");
	std::function<void()> unbind2 = [&] { d->SetRenderTarget(0, back); };
	queueCall(&unbind2);
	call("ReleaseCaptures");
	runQueue();
	setQueued(false);
	refrS->Release(); reflS->Release(); refr->Release(); refl->Release(); back->Release();
	check(SUCCEEDED(d->Reset(&pp)), "the device resets");
	d->BeginScene(); call("Draw", { params }); d->EndScene();
	check(stat(stats(), "draws") > 0, "draws after the reset");
	// calm water (no waves from bodies or foam) is kept on the card, and looks the same
	call("ClearRipples");
	for (int i = 0; i < 20; ++i, t += 1.0 / 60) { update(t); Sleep(4); }
	Sleep(100);
	d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF000000, 1, 0);
	d->BeginScene(); call("Draw", { params }); d->EndScene();
	check(stat(stats(), "buffers") == 0, "...a block is kept only once it has been drawn twice");
	save(d, out + "/module_calm_first.bmp");
	d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF000000, 1, 0);
	d->BeginScene(); call("Draw", { params }); d->EndScene();
	d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF000000, 1, 0);
	d->BeginScene(); call("Draw", { params }); d->EndScene();
	check(stat(stats(), "buffers") > 0, "calm water is kept on the card");
	save(d, out + "/module_calm_third.bmp");
	auto c1 = readFile(out + "/module_calm_first.bmp"), c3 = readFile(out + "/module_calm_third.bmp");
	check(!c1.empty() && c1 == c3, "...and drawn from there it looks the same");

	// water behind the camera is not sent to the card
	Value away = rec({
		{ "eye", vec(c.eye[0], c.eye[1], c.eye[2]) }, { "fwd", vec(-c.fwd[0], -c.fwd[1], c.fwd[2]) },
		{ "right", vec(-c.right[0], -c.right[1], c.right[2]) }, { "up", vec(c.up[0], c.up[1], c.up[2]) },
		{ "fov", num(c.fov) }, { "aspect", num(c.aspect) },
	});
	d->BeginScene(); call("Draw", { away }); d->EndScene();
	check(stat(stats(), "draws") == 0, "water behind the camera is left out");
	d->BeginScene(); call("Draw", { params }); d->EndScene();
	check(stat(stats(), "draws") > 0, "...and drawn when the camera turns back");

	// the module counts the pixels of numbered draws: here something is in front of them all
	check(call("HiddenSince")[0].n == 0, "nothing known as hidden at first");
	for (int i = 1; i <= 12; ++i) {
		(*params.t)[keyOf(str("query"))] = num(1000 + i);
		d->BeginScene();
		d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFF000000, 0, 0);
		call("Draw", { params });
		d->EndScene();
		d->Present(nullptr, nullptr, nullptr, nullptr);
		Sleep(5);
	}
	check(call("HiddenSince")[0].n == 1001, "water behind the world is told as hidden");
	call("ForgetSeen");
	check(call("HiddenSince")[0].n == 0 && g_lua.stack.empty(), "...and forgotten when asked");
	(*params.t)[keyOf(str("query"))] = num(0);

	// nonsense, as a hostile server's Lua could send it
	const double nan = std::nan(""), huge = 1e300;
	call("SetSurface", { arr({ num(1), str("x"),
	                           rec({ { "z", num(nan) }, { "polys", arr({ nums({ 1, 2, 3 }), nums({ 1, 2, 3, 4, 5, 6, 7 }),
	                                                                     nums({ nan, 0, 1, 0, 1, 1 }), nums({ -huge, 0, huge, 0, 0, huge }),
	                                                                     str("p"), arr({ str("a"), str("b") }) }) } }),
	                           rec({ { "polys", num(4) } }), rec({ { "z", num(0) }, { "polys", arr({ pool }) } }) }) });
	call("SetShape", { num(nan), arr({ nums({ 1, 2 }), str("x"), nums({ nan, 0, 0, 0, 0, 0, 0, 0, 0 }) }) });
	call("SetShape", { num(huge), arr({}) });
	call("SetBodies", { num(nan), arr({ arr({}), arr({ num(1) }), arr({ num(huge), num(nan), str("m"), num(3) }),
	                                    num(5), arr({ num(2), num(999), matrix(0, 0, 0) }),
	                                    arr({ num(3), num(1), matrix(static_cast<float>(nan), 1e30f, 0) }) }) });
	call("AddImpulse", { num(-5), num(nan), num(huge), num(nan), num(-1) });
	call("AddImpulse", { num(1e9), num(0), num(0), num(1e300), num(1e300) });
	call("AddImpulse", { num(5), num(10), num(10), num(huge), num(huge) });
	call("SetWaves", { rec({ { "damping", str("x") }, { "maxTiles", num(huge) }, { "tau", num(nan) }, { "foam", num(huge) },
	                         { "foamLife", num(nan) }, { "threads", num(huge) }, { "maxBody", num(huge) } }) });
	call("SetWaves", { rec({ { "maxBody", num(-5) } }) });
	call("Pushes", { arr({ str("x"), num(nan), num(huge), num(-1), num(huge), num(1e9), num(0), num(0), num(nan), num(1), num(7) }) });
	call("Pushes", { arr({}) });
	call("AddImpulse", { num(1), num(0), num(0), num(1), num(4), str("x") });
	call("SetDepth", { num(nan), num(huge), num(-huge), arr({ str("x"), num(nan), num(huge), num(-1) }) });
	call("SetDepth", { num(1), num(0), num(0), arr({ str("x"), num(nan), num(huge), num(-1) }) });
	call("ApplyDepth");
	call("Tiles");
	call("AddFoam", { num(1e9), num(nan), num(huge), num(nan), num(-1) });
	call("AddFoam", { num(1), num(10), num(300), num(huge), num(huge) });
	call("Update", { num(nan), num(nan), num(huge), num(-huge), num(nan), num(0), num(0), num(nan), num(huge), num(-huge),
	                 num(nan), num(huge) });
	for (int i = 0; i < 20; ++i, t += 1.0 / 60) { update(t); Sleep(3); }
	d->BeginScene();
	call("Draw", { rec({ { "eye", str("x") }, { "fov", num(nan) }, { "znear", num(huge) }, { "motion", nums({ 1 }) },
	                     { "tint", num(3) }, { "fwd", vec(static_cast<float>(nan), 0, 0) } }) });
	call("Draw", { table() });
	d->EndScene();
	call("SetSurface", { arr({}) });
	d->BeginScene(); call("Draw", { params }); d->EndScene();
	call("ClearRipples");
	check(true, "survives nonsense");

	call("Shutdown");
	close(&g_state);
	open(&g_state);
	check(call("Init")[0].n == 1, "opens again after closing");
	check(call("SetSurface", { planes })[0].n == 256, "...and builds water again");
	for (int i = 0; i < 5; ++i, t += 1.0 / 60) { update(t); Sleep(5); }
	d->BeginScene(); call("Draw", { params }); d->EndScene();
	check(stat(stats(), "draws") > 0, "...and draws it");
	// helper threads: as many as asked for, all gone before the module is unloaded
	call("SetWaves", { rec({ { "threads", num(4) } }) });
	call("AddImpulse", { num(1), num(0), num(300), num(4), num(24) });
	for (int i = 0; i < 12; ++i, t += 1.0 / 60) { update(t); Sleep(5); }
	check(stat(stats(), "threads") == 4, "shares the waves among the threads asked for");
	const int running = threadCount();
	close(&g_state);
	Sleep(200);
	check(threadCount() <= running - 4, "closing ends the worker and its helpers");
	open(&g_state);
	check(call("Init")[0].n == 1, "opens again after that");
	call("SetWaves", { rec({ { "threads", num(4) } }) });
	call("SetSurface", { planes });
	for (int i = 0; i < 5; ++i, t += 1.0 / 60) { update(t); Sleep(5); }
	close(&g_state);
	std::printf(g_fails ? "FAILED (%d)\n" : "PASSED\n", g_fails);
	return g_fails;
}
