// Vanilla Water: finds the game's Direct3D 9 device. GPL-2.0 (see LICENSE).
#pragma once

#include <d3d9.h>

namespace device {

// The device whose pointer sits in the writable data of `holder` (shaderapidx9.dll in the
// game), or null. No reference is added. `slot` receives where the pointer was found.
IDirect3DDevice9* findIn(HMODULE holder, void*** slot = nullptr);

// Whether `slot` still holds `dev`.
bool holds(void* const* slot, const IDirect3DDevice9* dev);

}  // namespace device
