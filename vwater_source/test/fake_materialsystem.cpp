// Stands in for materialsystem.dll in moduletest: the two calls the module makes, and a
// render queue laid out like CMatCallQueue. GPL-2.0 (see LICENSE).
#include <windows.h>

#include <functional>

namespace {

struct Elem { Elem* next; void* functor; };
struct Queue { Elem* head; Elem* tail; char* top; char mem[1 << 16]; };
struct Context { void* const* vtable; char pad[0xF8]; Queue queue; };  // queue at 0x100
static_assert(offsetof(Context, queue) == 0x100);

extern "C" void* fakeGetCallQueue(void* rc);  // fake_materialsystem.s
void* noQueue(void*) { return nullptr; }

void* g_rcTable[146];
Context g_rc { g_rcTable, {}, {} };
void* getContext(void*) { return &g_rc; }
void* g_msTable[103];
struct Materials { void* const* vtable; } g_materials { g_msTable };

// the test's own queued calls: a functor whose slot 3 runs them
struct Call { void* const* vtable; std::function<void()> fn; };
void nothing() {}
void run(Call* c) { c->fn(); delete c; }
void* const g_callTable[4] = { reinterpret_cast<void*>(&nothing), reinterpret_cast<void*>(&nothing),
                               reinterpret_cast<void*>(&nothing), reinterpret_cast<void*>(&run) };

}  // namespace

extern "C" __declspec(dllexport) void* CreateInterface(const char* name, int*) {
	g_msTable[102] = reinterpret_cast<void*>(&getContext);
	if (!g_rcTable[145]) g_rcTable[145] = reinterpret_cast<void*>(&noQueue);
	g_rc.queue.top = g_rc.queue.mem;
	return lstrcmpA(name, "VMaterialSystem080") ? nullptr : &g_materials;
}

extern "C" __declspec(dllexport) void SetQueued(bool queued) {
	g_rcTable[145] = queued ? reinterpret_cast<void*>(&fakeGetCallQueue) : reinterpret_cast<void*>(&noQueue);
}

extern "C" __declspec(dllexport) void QueueCall(std::function<void()>* fn) {
	Queue& q = g_rc.queue;
	auto* e = reinterpret_cast<Elem*>(q.top);
	q.top += sizeof(Elem);
	e->next = nullptr;
	e->functor = new Call { g_callTable, *fn };
	if (q.tail) q.tail->next = e;
	else q.head = e;
	q.tail = e;
}

// What the engine's render thread does with a finished queue.
extern "C" __declspec(dllexport) int RunQueue() {
	Queue& q = g_rc.queue;
	int n = 0;
	for (Elem* e = q.head; e; e = e->next, ++n) {
		void** table = *static_cast<void***>(e->functor);
		reinterpret_cast<void (*)(void*)>(table[3])(e->functor);
	}
	q.head = q.tail = nullptr;
	q.top = q.mem;
	return n;
}
