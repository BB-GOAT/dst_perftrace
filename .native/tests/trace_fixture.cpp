#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>

static volatile uint64_t calls = 0;

extern "C" __declspec(dllexport) __declspec(noinline) int64_t DCPFixturePush(void* self, const char* name, const char* file, int line) {
    calls += 1;
    calls += line >= 0 ? 1 : 0;
    calls += self == nullptr ? 1 : 0;
    calls += name != nullptr ? 1 : 0;
    calls += file != nullptr ? 1 : 0;
    return 123;
}

extern "C" __declspec(dllexport) __declspec(noinline) int64_t DCPFixturePop(void*) {
    calls += 1;
    calls += 1;
    calls += 1;
    calls += 1;
    return 321;
}

extern "C" __declspec(dllexport) uint64_t DCPFixtureCalls() { return calls; }
