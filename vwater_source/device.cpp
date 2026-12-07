// Vanilla Water: finds the game's Direct3D 9 device. GPL-2.0 (see LICENSE).
// No hooks and no byte patterns: a pointer in the holder's data is the device if it leads
// to a table of functions inside a d3d9.dll and answers to IDirect3DDevice9.
#include "device.h"

#include <cstdint>
#include <cwchar>

namespace device {
namespace {

// The last region asked about: a module's data is hundreds of thousands of slots.
// Forgotten at the start of every search or check, as memory comes and goes between them.
MEMORY_BASIC_INFORMATION info {};

bool readable(const void* p, size_t size) {
	auto at = static_cast<const char*>(p);
	bool cached = info.RegionSize && at >= static_cast<const char*>(info.BaseAddress) &&
	              at < static_cast<const char*>(info.BaseAddress) + info.RegionSize;
	if (!p || (!cached && !VirtualQuery(p, &info, sizeof info))) return false;
	if (info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
	auto end = static_cast<const char*>(info.BaseAddress) + info.RegionSize;
	return static_cast<const char*>(p) + size <= end;
}

// Whether code at p belongs to a module named d3d9.dll (the system's, DXVK's or a wrapper's).
bool inD3d9(const void* p) {
	HMODULE m = nullptr;
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                        static_cast<LPCWSTR>(p), &m) || !m)
		return false;
	wchar_t path[MAX_PATH] {};
	GetModuleFileNameW(m, path, MAX_PATH);
	const wchar_t* name = std::wcsrchr(path, L'\\');
	return _wcsicmp(name ? name + 1 : path, L"d3d9.dll") == 0;
}

IDirect3DDevice9* asDevice(void* object) {
	if (reinterpret_cast<uintptr_t>(object) < 0x10000 || (reinterpret_cast<uintptr_t>(object) & 7)) return nullptr;
	if (!readable(object, sizeof(void*))) return nullptr;
	void** table = *static_cast<void***>(object);
	if (!readable(table, 3 * sizeof(void*))) return nullptr;
	if (!inD3d9(table[0]) || !inD3d9(table[1]) || !inD3d9(table[2])) return nullptr;
	void* dev = nullptr;
	if (FAILED(static_cast<IUnknown*>(object)->QueryInterface(IID_IDirect3DDevice9, &dev)) || !dev) return nullptr;
	static_cast<IUnknown*>(dev)->Release();
	return static_cast<IDirect3DDevice9*>(dev);
}

}  // namespace

bool holds(void* const* slot, const IDirect3DDevice9* dev) {
	info = {};
	return slot && readable(slot, sizeof(void*)) && *slot == dev;
}

IDirect3DDevice9* findIn(HMODULE holder, void*** slot) {
	if (!holder) return nullptr;
	info = {};
	auto* base = reinterpret_cast<uint8_t*>(holder);
	auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
	// first the pointers in the data itself, then those in the objects they lead to
	for (int depth = 0; depth < 2; ++depth) {
		IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
		for (int s = 0; s < nt->FileHeader.NumberOfSections; ++s, ++sec) {
			if (!(sec->Characteristics & IMAGE_SCN_MEM_WRITE)) continue;
			auto** slots = reinterpret_cast<void**>(base + sec->VirtualAddress);
			size_t count = sec->Misc.VirtualSize / sizeof(void*);
			for (size_t i = 0; i < count; ++i) {
				if (!readable(slots + i, sizeof(void*))) continue;
				void* object = slots[i];
				if (depth == 0) {
					if (IDirect3DDevice9* d = asDevice(object)) {
						if (slot) *slot = slots + i;
						return d;
					}
					continue;
				}
				if (reinterpret_cast<uintptr_t>(object) < 0x10000 || (reinterpret_cast<uintptr_t>(object) & 7)) continue;
				auto** inner = static_cast<void**>(object);
				for (int k = 0; k < 64 && readable(inner + k, sizeof(void*)); ++k)
					if (IDirect3DDevice9* d = asDevice(inner[k])) {
						if (slot) *slot = inner + k;
						return d;
					}
			}
		}
	}
	return nullptr;
}

}  // namespace device
