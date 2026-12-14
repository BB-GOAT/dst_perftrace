#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#include "engine_trace.hpp"
#include "client/TracyProfiler.hpp"
#include "tracy/Tracy.hpp"

// 使用目标宿主已经加载的 Frida C 接口，第四个 attach 参数为空，保留宿主原函数
using Callback = void (*)(void*, void*);
struct GumAPI {
    void* (*obtain)();
    void* (*listener)(Callback, Callback, void*, void (*)(void*));
    int (*attach)(void*, void*, void*, const void*);
    void (*detach)(void*, void*);
    void (*begin)(void*);
    void (*end)(void*);
    void* (*argument)(void*, unsigned int);
};
static GumAPI gum{};
static bool installed = false;
static std::atomic<bool> enabled{false};
static std::atomic<uint64_t> frames{0};
static std::atomic<uint64_t> zones{0};
static std::string error;

struct Location {
    std::string name;
    std::string file;
    tracy::SourceLocationData data;
    Location(const char* label, const char* source, uint32_t line)
        : name(label), file(source), data{name.c_str(), name.c_str(), file.c_str(), line, 0} {}
};

struct Scope {
    uint64_t connection;
    bool emitted;
    bool frame;
};

struct ThreadTrace {
    std::unordered_map<std::string, std::unique_ptr<Location>> locations;
    std::vector<Scope> stack;
    Scope outside{};
    bool simulation = false;
};

static thread_local ThreadTrace* currentThreadTrace = nullptr;

static ThreadTrace& ThreadData() {
    // 已结束线程的 source location 仍可能被查看器查询，因此保留纯原生字符串
    if (!currentThreadTrace) currentThreadTrace = new ThreadTrace;
    return *currentThreadTrace;
}

static bool Connected() {
    return enabled.load(std::memory_order_relaxed) && tracy::IsProfilerStarted()
        && tracy::GetProfiler().IsConnected();
}

static void EmitBegin(const tracy::SourceLocationData* source) {
    TracyLfqPrepareC(tracy::QueueType::ZoneBegin);
    tracy::MemWrite(&item->zoneBegin.time, tracy::Profiler::GetTime());
    tracy::MemWrite(&item->zoneBegin.srcloc, reinterpret_cast<uint64_t>(source));
    TracyLfqCommitC;
    zones.fetch_add(1, std::memory_order_relaxed);
}

static void EmitEnd(const Scope& scope) {
    if (!scope.emitted || !tracy::IsProfilerStarted() || !tracy::GetProfiler().IsConnected()
        || scope.connection != tracy::GetProfiler().ConnectionId()) return;
    TracyLfqPrepareC(tracy::QueueType::ZoneEnd);
    tracy::MemWrite(&item->zoneEnd.time, tracy::Profiler::GetTime());
    TracyLfqCommitC;
}

static const tracy::SourceLocationData* GetLocation(ThreadTrace& thread, const char* name, const char* file, uint32_t line) {
    const auto key = std::string(name) + '\n' + file + '\n' + std::to_string(line);
    auto& location = thread.locations[key];
    if (!location) location = std::make_unique<Location>(name, file, line);
    return &location->data;
}

static void OnPush(void* context, void*) {
    auto& thread = ThreadData();
    auto name = static_cast<const char*>(gum.argument(context, 1));
    auto file = static_cast<const char*>(gum.argument(context, 2));
    const auto line = static_cast<int32_t>(reinterpret_cast<uintptr_t>(gum.argument(context, 3)));
    const bool frame = thread.stack.empty() && name && strcmp(name, "Update") == 0;
    if (frame) {
        EmitEnd(thread.outside);
        thread.outside = {};
    }
    const bool connected = Connected();
    const auto connection = connected ? tracy::GetProfiler().ConnectionId() : 0;
    if (connected) {
        if (frame) {
            if (!thread.simulation) {
                tracy::SetThreadName("Simulation");
                thread.simulation = true;
            }
            tracy::Profiler::SendFrameMark(nullptr, tracy::QueueType::FrameMarkMsg);
            frames.fetch_add(1, std::memory_order_relaxed);
        }
        EmitBegin(GetLocation(thread, name ? name : "(unnamed marker)", file ? file : "engine", line > 0 ? line : 0));
    }
    // 即使关闭追踪也保持 push/pop 配对，支持在一个尚未结束的 scope 内启停
    thread.stack.push_back({connection, connected, frame});
}

static void OnPop(void*, void*) {
    auto& thread = ThreadData();
    if (thread.stack.empty()) return;
    const auto scope = thread.stack.back();
    thread.stack.pop_back();
    EmitEnd(scope);
    if (scope.frame && Connected()) {
        static const tracy::SourceLocationData source{"Outside Update", "main loop", "perftrace", 0, 0x666666};
        EmitBegin(&source);
        thread.outside = {tracy::GetProfiler().ConnectionId(), true, false};
    }
}

static void PinModule() {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCWSTR>(&PinModule), &module);
}

extern "C" __declspec(dllexport) int DCP_InstallEngineHooks(void* push, void* pop) {
    if (installed) return 1;
    const auto module = GetModuleHandleW(L"frida-gum.dll");
    if (!module) { error = "LuaJIT host frida-gum.dll is not loaded"; return 0; }
#define BIND(member, name) gum.member = reinterpret_cast<decltype(gum.member)>(GetProcAddress(module, name)); if (!gum.member) { error = name; return 0; }
    BIND(obtain, "gum_interceptor_obtain");
    BIND(listener, "gum_make_call_listener");
    BIND(attach, "gum_interceptor_attach");
    BIND(detach, "gum_interceptor_detach");
    BIND(begin, "gum_interceptor_begin_transaction");
    BIND(end, "gum_interceptor_end_transaction");
    BIND(argument, "gum_invocation_context_get_nth_argument");
#undef BIND
    PinModule();
    auto interceptor = gum.obtain();
    auto pushListener = gum.listener(OnPush, nullptr, nullptr, nullptr);
    auto popListener = gum.listener(OnPop, nullptr, nullptr, nullptr);
    gum.begin(interceptor);
    const auto pushResult = gum.attach(interceptor, push, pushListener, nullptr);
    const auto popResult = gum.attach(interceptor, pop, popListener, nullptr);
    if (pushResult != 0 || popResult != 0) {
        gum.detach(interceptor, pushListener);
        gum.detach(interceptor, popListener);
        gum.end(interceptor);
        error = "FrameProfiler attach failed: push=" + std::to_string(pushResult) + " pop=" + std::to_string(popResult);
        return 0;
    }
    // 不拦截进程级等待函数，避免让输入法和系统组件进入追踪器的回调
    gum.end(interceptor);
    installed = true;
    return 1;
}

static void* LiveTarget(uint8_t* image, uint32_t rva, const uint8_t* disk) {
    auto target = image + rva;
    if (memcmp(target, disk, 12) == 0) return target;
    // 新版宿主的 GC 插件使用 mov rax / jmp rax 替换 profiler，监听替换函数以保留 GC 行为
    if (target[0] == 0x48 && target[1] == 0xb8 && target[10] == 0xff && target[11] == 0xe0) {
        void* replacement = nullptr;
        memcpy(&replacement, target + 2, sizeof(replacement));
        HMODULE owner = nullptr;
        wchar_t path[32768];
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<LPCWSTR>(replacement), &owner)
            && GetModuleFileNameW(owner, path, 32768)
            && _wcsicmp(std::filesystem::path(path).filename().c_str(), L"plugin_debug_profiler.dll") == 0) return replacement;
    }
    error = "FrameProfiler entry changed by an unrecognized hook";
    return nullptr;
}

bool DCP_InstallGameHooks() {
    if (installed) return true;
    wchar_t path[32768];
    if (!GetModuleFileNameW(nullptr, path, 32768)) { error = "cannot locate game image"; return false; }
    std::ifstream input(std::filesystem::path(path), std::ios::binary);
    std::vector<uint8_t> disk((std::istreambuf_iterator<char>(input)), {});
    if (disk.size() < sizeof(IMAGE_DOS_HEADER)) { error = "invalid game image"; return false; }
    const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(disk.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0
        || size_t(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > disk.size()) { error = "invalid PE header"; return false; }
    const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(disk.data() + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64) {
        error = "expected Windows x64 game image"; return false;
    }
    const auto sections = IMAGE_FIRST_SECTION(nt);
    if (reinterpret_cast<const uint8_t*>(sections + nt->FileHeader.NumberOfSections) > disk.data() + disk.size()) {
        error = "invalid section table"; return false;
    }
    struct Signature { uint8_t bytes[7]; size_t offset; uint32_t rva; const uint8_t* entry; unsigned count; };
    Signature signatures[] = {
        {{0x44, 0x8b, 0x9b, 0x88, 0x02, 0x00, 0x00}, 0x175, 0, nullptr, 0},
        {{0x81, 0x7f, 0x1c, 0x00, 0x3c, 0x00, 0x00}, 0x7d, 0, nullptr, 0},
    };
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        const auto& section = sections[i];
        if (!(section.Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        if (size_t(section.PointerToRawData) + section.SizeOfRawData > disk.size()) { error = "invalid executable section"; return false; }
        const auto begin = disk.data() + section.PointerToRawData;
        for (auto& signature : signatures) {
            for (size_t at = signature.offset; at + sizeof(signature.bytes) <= section.SizeOfRawData; ++at) {
                if (memcmp(begin + at, signature.bytes, sizeof(signature.bytes)) != 0) continue;
                signature.count++;
                signature.rva = section.VirtualAddress + static_cast<uint32_t>(at - signature.offset);
                signature.entry = begin + at - signature.offset;
            }
        }
    }
    if (signatures[0].count != 1 || signatures[1].count != 1) {
        error = "FrameProfiler signatures missing or ambiguous"; return false;
    }
    static const uint8_t pushPrefix[]{0x40,0x55,0x56,0x41,0x55,0x41,0x56,0x48,0x83,0xec,0x28,0x0f};
    static const uint8_t popPrefix[]{0x40,0x57,0x48,0x83,0xec,0x20,0x0f,0xb6,0x41,0x18,0x48,0x8b};
    if (memcmp(signatures[0].entry, pushPrefix, sizeof(pushPrefix)) != 0
        || memcmp(signatures[1].entry, popPrefix, sizeof(popPrefix)) != 0) {
        error = "FrameProfiler prologue mismatch"; return false;
    }
    const auto image = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    auto push = LiveTarget(image, signatures[0].rva, signatures[0].entry);
    auto pop = LiveTarget(image, signatures[1].rva, signatures[1].entry);
    return push && pop && DCP_InstallEngineHooks(push, pop) == 1;
}

const char* DCP_HookError() { return error.c_str(); }
bool DCP_HooksInstalled() { return installed; }
void DCP_EnableEngineTrace(bool value) { enabled.store(value, std::memory_order_relaxed); }
uint64_t DCP_EngineFrames() { return frames.load(std::memory_order_relaxed); }
uint64_t DCP_EngineZones() { return zones.load(std::memory_order_relaxed); }
