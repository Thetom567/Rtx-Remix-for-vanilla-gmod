// Stands in for shaderapidx9.dll in moduletest: keeps the device pointer in its data.
extern "C" {
void* volatile g_device = nullptr;
__declspec(dllexport) void SetDevice(void* dev) { g_device = dev; }
}
