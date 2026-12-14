#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "bridge.hpp"
#include "engine_trace.hpp"
#include "client/TracyProfiler.hpp"
#include "tracy/Tracy.hpp"

struct lua_State;
using LuaFunction = int (*)(lua_State*);
using ProfileCallback = void (*)(void*, lua_State*, int, int);

// 目标运行库的公开 lua_Debug ABI，LUA_IDSIZE 为 60
struct LuaDebug {
    int event;
    const char* name;
    const char* namewhat;
    const char* what;
    const char* source;
    int currentline;
    int nups;
    int linedefined;
    int lastlinedefined;
    char short_src[60];
    int i_ci;
};
static_assert(sizeof(LuaDebug) == 120);

struct LuaAPI {
    void (*profile_start)(lua_State*, const char*, ProfileCallback, void*);
    void (*profile_stop)(lua_State*);
    int (*getstack)(lua_State*, int, LuaDebug*);
    int (*getinfo)(lua_State*, const char*, LuaDebug*);
    void* (*newuserdata)(lua_State*, size_t);
    void* (*touserdata)(lua_State*, int);
    double (*tonumber)(lua_State*, int);
    int (*toboolean)(lua_State*, int);
    void (*createtable)(lua_State*, int, int);
    void (*pushcclosure)(lua_State*, LuaFunction, int);
    void (*pushvalue)(lua_State*, int);
    void (*pushnumber)(lua_State*, double);
    void (*pushboolean)(lua_State*, int);
    void (*setfield)(lua_State*, int, const char*);
    int (*setmetatable)(lua_State*, int);
    int (*error)(lua_State*, const char*, ...);
};

static LuaAPI api{};
static HMODULE runtime = nullptr;
static std::atomic<uint16_t> listenPort{0};

static std::mutex listenMutex;
static std::condition_variable listenCondition;
// 端口 0 既可能尚未初始化，也可能绑定失败，单独记录初始化是否结束
static bool listenReady = false;

void DCP_SetListenPort(uint16_t port) {
    {
        std::lock_guard<std::mutex> lock(listenMutex);
        listenPort.store(port, std::memory_order_release);
        listenReady = true;
    }
    listenCondition.notify_all();
}
static constexpr int Upvalue = -10003;

struct Symbol {
    std::string name;
    std::string file;
    uint32_t line;
};

struct Frame {
    Symbol* symbol;
    uint32_t line;
};

struct Registry {
    std::mutex mutex;
    std::unordered_map<std::string, std::unique_ptr<Symbol>> symbols;
    std::unordered_map<std::string, std::unique_ptr<Frame>> frames;
    std::unordered_map<uint64_t, Symbol*> symbolAddresses;
    std::unordered_map<uint64_t, Frame*> frameAddresses;
};

static Registry& RegistryData() {
    // Tracy 的符号线程在停止采样后仍会查询符号，数据保留到进程退出
    static auto* value = new Registry;
    return *value;
}

static uint64_t InternFrame(const std::string& name, const std::string& file, uint32_t line, uint32_t definitionLine = 0) {
    auto& registry = RegistryData();
    std::lock_guard<std::mutex> lock(registry.mutex);
    const auto symbolKey = file + '\n' + std::to_string(definitionLine) + '\n' + name;
    auto& symbol = registry.symbols[symbolKey];
    if (!symbol) {
        symbol = std::make_unique<Symbol>(Symbol{name, file, definitionLine});
        registry.symbolAddresses.emplace(reinterpret_cast<uint64_t>(symbol.get()), symbol.get());
    }
    const auto key = symbolKey + '\n' + std::to_string(line);
    auto& frame = registry.frames[key];
    if (!frame) {
        frame = std::make_unique<Frame>(Frame{symbol.get(), line});
        registry.frameAddresses.emplace(reinterpret_cast<uint64_t>(frame.get()), frame.get());
    }
    return reinterpret_cast<uint64_t>(frame.get());
}

static const char* CopyTracyString(const std::string& value) {
    auto result = static_cast<char*>(tracy::tracy_malloc(value.size() + 1));
    memcpy(result, value.c_str(), value.size() + 1);
    return result;
}

bool DCP_DecodeFrame(uint64_t address, tracy::CallstackEntryData& result) {
    auto& registry = RegistryData();
    std::lock_guard<std::mutex> lock(registry.mutex);
    auto found = registry.frameAddresses.find(address);
    if (found == registry.frameAddresses.end()) return false;
    const auto& frame = *found->second;
    thread_local tracy::CallstackEntry entry;
    entry = {CopyTracyString(frame.symbol->name), CopyTracyString(frame.symbol->file),
        frame.line, 0, reinterpret_cast<uint64_t>(frame.symbol)};
    result = {&entry, 1, "LuaJIT"};
    return true;
}

bool DCP_DecodeSymbol(uint64_t address, tracy::CallstackSymbolData& result) {
    auto& registry = RegistryData();
    std::lock_guard<std::mutex> lock(registry.mutex);
    auto found = registry.symbolAddresses.find(address);
    if (found == registry.symbolAddresses.end()) return false;
    const auto& symbol = *found->second;
    result = {CopyTracyString(symbol.file), symbol.line, true, address};
    return true;
}

bool DCP_IsSymbol(uint64_t address) {
    auto& registry = RegistryData();
    std::lock_guard<std::mutex> lock(registry.mutex);
    return registry.symbolAddresses.find(address) != registry.symbolAddresses.end();
}

struct Session {
    lua_State* state;
    int depth;
    bool enabled;
    bool active;
    bool worldgen;
    bool suspended;
    uint64_t samples;
    uint64_t callbacks;
    uint64_t compiled;
    uint64_t polls;
    int64_t lastTime;
};

static Session* activeSession = nullptr;
// 主 VM 与生成 VM 在不同线程共存，串行化全局采样器的启动、停止和所有权切换
static std::mutex samplerMutex;
static unsigned enabledSessions = 0;

static void SetEnabled(Session* session, bool value) {
    if (session->enabled == value) return;
    session->enabled = value;
    if (value) ++enabledSessions; else --enabledSessions;
    DCP_EnableEngineTrace(enabledSessions != 0);
}

static const char* StateName(int state) {
    switch (state) {
        case 'N': return "[LuaJIT compiled]";
        case 'I': return "[Lua interpreter]";
        case 'C': return "[C function]";
        case 'G': return "[Garbage collector]";
        case 'J': return "[JIT compiler]";
        default: return "[LuaJIT]";
    }
}

static void ProfileSample(void* context, lua_State* state, int count, int vmState) {
    auto& session = *static_cast<Session*>(context);
    const auto now = tracy::Profiler::GetTime();
    if (!tracy::GetProfiler().IsConnected()) {
        session.lastTime = now;
        return;
    }
    std::vector<uint64_t> frames;
    for (int level = 0; level < session.depth; ++level) {
        LuaDebug info{};
        if (!api.getstack(state, level, &info)) break;
        if (!api.getinfo(state, "nSl", &info)) continue;
        const char* source = info.source;
        // 游戏传入的裸路径没有 @ 前缀，dumpstack 会丢弃它；直接保留公开调试接口的原始来源
        if (*source == '@' || *source == '=') ++source;
        const uint32_t definitionLine = info.linedefined > 0 ? info.linedefined : 0;
        const uint32_t line = info.currentline > 0 ? info.currentline : definitionLine;
        std::string name;
        if (strcmp(info.what, "C") == 0) {
            if (info.name && *info.name) {
                name = info.name;
            } else {
                // 采样回调禁止改动被采样栈，未命名 C 帧只保留类别
                name = "(unnamed C function)";
            }
        } else {
            name = std::string(source) + ':';
            name += info.name && *info.name ? info.name : std::to_string(definitionLine);
        }
        frames.push_back(InternFrame(name, source, line, definitionLine));
    }
    frames.push_back(InternFrame(StateName(vmState), "[LuaJIT VM state]", 0));
    // 回调可能合并多个定时器样本，保留权重并在两次回调之间分配估计时间
    const auto delta = now - session.lastTime;
    for (int sample = 0; sample < count; ++sample) {
        auto payload = static_cast<uint64_t*>(tracy::tracy_malloc((frames.size() + 1) * sizeof(uint64_t)));
        payload[0] = frames.size();
        memcpy(payload + 1, frames.data(), frames.size() * sizeof(uint64_t));
        const auto timestamp = session.lastTime + static_cast<int64_t>(delta * (double(sample + 1) / count));
        TracyLfqPrepareC(tracy::QueueType::CallstackSample);
        tracy::MemWrite(&item->callstackSampleFat.time, timestamp);
        tracy::MemWrite(&item->callstackSampleFat.thread, GetCurrentThreadId());
        tracy::MemWrite(&item->callstackSampleFat.ptr, reinterpret_cast<uint64_t>(payload));
        TracyLfqCommitC;
    }
    session.lastTime = now;
    session.samples += count;
    session.callbacks++;
    if (vmState == 'N') session.compiled += count;
}

static Session* GetSession(lua_State* state) {
    return static_cast<Session*>(api.touserdata(state, Upvalue));
}

static void StopSampling(Session* session) {
    if (session->active) {
        api.profile_stop(session->state);
        session->active = false;
        activeSession = nullptr;
    }
}

static bool EnsureProfiler() {
    if (!tracy::IsProfilerStarted()) {
        // 原生采集线程和符号查询会使用 DLL，固定模块避免 VM 销毁后卸载
        HMODULE pinned = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&EnsureProfiler), &pinned);
        tracy::StartupProfiler();
        tracy::GetProfiler().SetProgramName("DST Server PerfTrace");
    }
    // 后台线程报告绑定结果后再返回，确保 Lua 启用日志能读取最终端口
    std::unique_lock<std::mutex> lock(listenMutex);
    listenCondition.wait(lock, [] { return listenReady; });
    return listenPort.load(std::memory_order_acquire) != 0;
}

static int Start(lua_State* state) {
    auto session = GetSession(state);
    int depth = static_cast<int>(api.tonumber(state, 1));
    if (depth < 1 || depth > 63) return api.error(state, "stack depth must be 1..63");
    std::unique_lock<std::mutex> lock(samplerMutex);
    session->worldgen = api.toboolean(state, 2) != 0;
    if (session->worldgen && activeSession && activeSession != session) {
        lock.unlock();
        return api.error(state, "main Lua VM must suspend sampling before world generation");
    }
    if (!EnsureProfiler()) {
        lock.unlock();
        return api.error(state, "Tracy could not bind a TCP port in 8087..65535");
    }
    session->depth = depth;
    SetEnabled(session, true);
    // 生成期间没有 TheSim 更新轮询，保持定时器以便计算途中连接 Tracy
    if (session->worldgen && !session->active) {
        activeSession = session;
        session->active = true;
        session->lastTime = tracy::Profiler::GetTime();
        tracy::SetThreadName("World generation");
        api.profile_start(session->state, "li1", ProfileSample, session);
    }
    api.pushboolean(state, 1);
    return 1;
}

static int Stop(lua_State* state) {
    auto session = GetSession(state);
    std::lock_guard<std::mutex> lock(samplerMutex);
    SetEnabled(session, false);
    StopSampling(session);
    return 0;
}

static int Poll(lua_State* state) {
    auto session = GetSession(state);
    session->polls++;
    std::lock_guard<std::mutex> lock(samplerMutex);
    const bool connected = tracy::IsProfilerStarted() && tracy::GetProfiler().IsConnected();
    if (session->enabled && connected && !session->suspended) {
        // 完成回调与生成 VM 销毁的先后不作假设，等它自行释放后再在主线程恢复
        if (!session->active && (!activeSession || activeSession == session)) {
            activeSession = session;
            session->active = true;
            session->lastTime = tracy::Profiler::GetTime();
            tracy::SetThreadName("Simulation");
            api.profile_start(session->state, "li1", ProfileSample, session);
        }
    } else {
        StopSampling(session);
    }
    return 0;
}

static int Suspend(lua_State* state) {
    auto session = GetSession(state);
    std::lock_guard<std::mutex> lock(samplerMutex);
    session->suspended = true;
    StopSampling(session);
    return 0;
}

static int Resume(lua_State* state) {
    auto session = GetSession(state);
    session->suspended = false;
    return 0;
}

static void NumberField(lua_State* state, const char* name, double value) {
    api.pushnumber(state, value);
    api.setfield(state, -2, name);
}

static void BoolField(lua_State* state, const char* name, bool value) {
    api.pushboolean(state, value);
    api.setfield(state, -2, name);
}

static int Status(lua_State* state) {
    auto session = GetSession(state);
    api.createtable(state, 0, 14);
    BoolField(state, "engine_hooks", DCP_HooksInstalled());
    NumberField(state, "engine_frames", double(DCP_EngineFrames()));
    NumberField(state, "engine_zones", double(DCP_EngineZones()));
    NumberField(state, "polls", double(session->polls));
    BoolField(state, "enabled", session->enabled);
    BoolField(state, "active", session->active);
    BoolField(state, "suspended", session->suspended);
    BoolField(state, "connected", tracy::IsProfilerStarted() && tracy::GetProfiler().IsConnected());
    NumberField(state, "samples", double(session->samples));
    NumberField(state, "callbacks", double(session->callbacks));
    NumberField(state, "compiled_samples", double(session->compiled));
    NumberField(state, "depth", session->depth);
    NumberField(state, "interval_ms", 1);
    NumberField(state, "port", listenPort.load(std::memory_order_acquire));
    return 1;
}

static int Collect(lua_State* state) {
    auto session = static_cast<Session*>(api.touserdata(state, 1));
    std::lock_guard<std::mutex> lock(samplerMutex);
    StopSampling(session);
    SetEnabled(session, false);
    return 0;
}

static int Install(lua_State* state) {
    if (!DCP_InstallGameHooks()) return api.error(state, "%s", DCP_HookError());
    api.pushboolean(state, 1);
    return 1;
}

extern "C" __declspec(dllexport) int DCP_ABI() { return 2; }

extern "C" __declspec(dllexport) int DCP_Bind(void* profileAddress) {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(profileAddress), &module)) return 0;
    if (runtime) return runtime == module;
#define BIND(member, name) api.member = reinterpret_cast<decltype(api.member)>(GetProcAddress(module, name)); if (!api.member) return 0
    BIND(profile_start, "luaJIT_profile_start");
    BIND(profile_stop, "luaJIT_profile_stop");
    BIND(getstack, "lua_getstack");
    BIND(getinfo, "lua_getinfo");
    BIND(newuserdata, "lua_newuserdata");
    BIND(touserdata, "lua_touserdata");
    BIND(tonumber, "lua_tonumber");
    BIND(toboolean, "lua_toboolean");
    BIND(createtable, "lua_createtable");
    BIND(pushcclosure, "lua_pushcclosure");
    BIND(pushvalue, "lua_pushvalue");
    BIND(pushnumber, "lua_pushnumber");
    BIND(pushboolean, "lua_pushboolean");
    BIND(setfield, "lua_setfield");
    BIND(setmetatable, "lua_setmetatable");
    BIND(error, "luaL_error");
#undef BIND
    runtime = module;
    return 1;
}

extern "C" __declspec(dllexport) int luaopen_dst_server_perftrace(lua_State* state) {
    // 每个模块表通过闭包持有当前 VM 的 userdata，由原生 __gc 终止对应采样器
    auto session = static_cast<Session*>(api.newuserdata(state, sizeof(Session)));
    *session = Session{state, 32, false, false, false, false, 0, 0, 0, 0, 0};
    api.createtable(state, 0, 1);
    api.pushcclosure(state, Collect, 0);
    api.setfield(state, -2, "__gc");
    api.setmetatable(state, -2);
    api.createtable(state, 0, 7);
    const struct { const char* name; LuaFunction function; } functions[] = {
        {"start", Start}, {"stop", Stop}, {"poll", Poll}, {"status", Status}, {"install", Install},
        {"suspend", Suspend}, {"resume", Resume}
    };
    for (const auto& entry : functions) {
        api.pushvalue(state, -2);
        api.pushcclosure(state, entry.function, 1);
        api.setfield(state, -2, entry.name);
    }
    return 1;
}
