"""隔离进程验证实际 Frida 钩子、原生嵌套 Zone、缓存更新入口和 LuaJIT 采样"""
import argparse
import ctypes
import json
from pathlib import Path
import sys

parser = argparse.ArgumentParser()
parser.add_argument('--runtime', required=True)
parser.add_argument('--mod', required=True)
parser.add_argument('--fixture', required=True)
parser.add_argument('--seconds', type=float, default=4)
parser.add_argument('--vms', type=int, default=1)
parser.add_argument('--close-active', action='store_true')
parser.add_argument('--workshop', action='store_true')
parser.add_argument('--worldgen', action='store_true')
parser.add_argument('--api', default='ServerPerfTrace')
parser.add_argument('--dll', default='dst_server_perftrace')
args = parser.parse_args()
root = Path(args.mod).resolve()

gum = ctypes.CDLL(str(Path(args.runtime).parent / 'frida-gum.dll'))
gum.gum_init_embedded()
# 对比安装前后系统入口字节，防止重新引入进程级等待函数钩子
ntdll = ctypes.WinDLL('ntdll')
wait_entries = {name: (ctypes.cast(getattr(ntdll, name), ctypes.c_void_p).value) for name in
    ['NtDelayExecution', 'NtWaitForSingleObject', 'NtWaitForMultipleObjects', 'NtWaitForAlertByThreadId']}
wait_bytes = {name: ctypes.string_at(address, 32) for name, address in wait_entries.items()}
fixture = ctypes.CDLL(str(Path(args.fixture).resolve()))

runtime = ctypes.CDLL(args.runtime)
runtime.luaL_newstate.restype = ctypes.c_void_p
runtime.luaL_openlibs.argtypes = [ctypes.c_void_p]
runtime.luaL_loadbuffer.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p]
runtime.luaL_loadbuffer.restype = ctypes.c_int
runtime.lua_pcall.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int]
runtime.lua_pcall.restype = ctypes.c_int
runtime.lua_tolstring.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p]
runtime.lua_tolstring.restype = ctypes.c_char_p
runtime.lua_close.argtypes = [ctypes.c_void_p]

def execute(state, code, name):
    data = code.encode('utf-8')
    result = runtime.luaL_loadbuffer(state, data, len(data), name.encode('utf-8'))
    result = result or runtime.lua_pcall(state, 0, 0, 0)
    if result:
        raise RuntimeError(runtime.lua_tolstring(state, -1, None).decode('utf-8', 'replace'))

for vm in range(args.vms):
    state = runtime.luaL_newstate()
    runtime.luaL_openlibs(state)
    execute(state, '''
local ffi = require('ffi')
ffi.cdef[[
    int64_t DCPFixturePush(void*, const char*, const char*, int);
    int64_t DCPFixturePop(void*);
    uint64_t DCPFixtureCalls(void);
    void Sleep(unsigned long);
    int DCP_InstallEngineHooks(void*, void*);
]]
fixture = ffi.load('dcp_trace_fixture.dll')
local loadlib = package.loadlib
package.loadlib = function(path, name)
    local opener, reason = loadlib(path, name)
    if opener and name == 'luaopen_DLLNAME' then
        local native = ffi.load('DLLNAME.dll')
        assert(native.DCP_InstallEngineHooks(fixture.DCPFixturePush, fixture.DCPFixturePop) == 1)
    end
    return opener, reason
end
Sleep = ffi.C.Sleep
local methods = {}
function methods:ProfilerPush(name, ...) return fixture.DCPFixturePush(nil, name, 'Lua marker', 0) end
function methods:ProfilerPop(...) return fixture.DCPFixturePop(nil) end
TheSim = setmetatable({}, { __index = methods })
if WORLDGEN then TheSim = nil; WORLDGEN_MAIN = 1 end
ModManager = {worldgen=WORLDGEN}
-- 使用游戏实际采用的裸 chunk 路径，验证两个脚本中的 Lua 帧不会缩写为 [string]
local calculate = assert(loadstring([[
return function(n)
    local sum = 0
    for i = 1, n do sum = sum + math.sin(i) * math.cos(i * 0.7) end
    return sum
end
]], '../mods/workshop-9999999999/scripts/perftrace_probe.lua'))()
-- 在模组载入之前缓存更新函数，复现全局更新包装可能失效的执行方式
CachedWallUpdate = function()
    assert(TheSim:ProfilerPush('fe') == 123)
    TheSim:ProfilerPush('Update widgets')
    calculate(10000)
    assert(TheSim:ProfilerPop() == 321)
    TheSim:ProfilerPop()
    TheSim:ProfilerPush('scheduler')
    TheSim:ProfilerPush('OnTick')
    calculate(50000)
    TheSim:ProfilerPop()
    TheSim:ProfilerPop()
    TheSim:ProfilerPush('updating components')
    calculate(250000)
    TheSim:ProfilerPop()
end
if WORLDGEN then
    -- 世界生成负载没有 TheSim，直接执行生成阶段脚本函数
    CachedWallUpdate = function()
        fixture.DCPFixturePush(nil, 'worldgen', 'scripts/worldgen_main.lua', 1)
        calculate(500000)
        fixture.DCPFixturePop(nil)
    end
end
WallUpdate = CachedWallUpdate
local real_rawget, real_rawset = rawget, rawset
local view = setmetatable({ffi=ffi, bit=require('bit'), package=package}, {__index=_G, __newindex=_G})
view.rawget = function(t, k)
    if t == view then local v = real_rawget(t, k); if v ~= nil then return v end; t = _G end
    return real_rawget(t, k)
end
view.rawset = function(t, k, v) if t == view then t = _G end; return real_rawset(t,k,v) end
ModTestEnv = { GLOBAL=view, ffi=ffi, bit=require('bit'), package=package,
    GetModConfigData=function(k) if k=='stack_depth' then return 32 elseif k=='auto_start' then return true end end }
ModTestEnv.env = ModTestEnv
'''.replace('DLLNAME', args.dll).replace('if WORLDGEN then', 'if true then' if args.worldgen else 'if false then').replace('worldgen=WORLDGEN', 'worldgen=true' if args.worldgen else 'worldgen=false'), 'scripts/probe_bootstrap.lua')
    source = (root/'plugin_main.lua').read_text(encoding='utf-8')
    loader = 'ModTestEnv.modname = ' + json.dumps(root.name) + '\nModTestEnv.GLOBAL.CWD = ' + json.dumps((root.parent.parent / 'data').as_posix(), ensure_ascii=False) + '\nModTestEnv.MODROOT = ' + json.dumps(root.as_posix()+'/', ensure_ascii=False)
    if args.workshop:
        loader += '\nModTestEnv.modname = "workshop-' + root.name + '"'
        loader += '\nProbeInjector = {DS_LUAJIT_get_workshop_dir=function() return ' + json.dumps(root.parent.as_posix(), ensure_ascii=False) + ' end}'
    loader += '\nlocal ctx = {injector=ProbeInjector or {}, is_windows=true, has_luajit=true}\nlocal chunk = assert(loadstring(' + json.dumps(source, ensure_ascii=False) + ', "@plugin_main.lua")); setfenv(chunk, ModTestEnv); chunk(ctx)'
    execute(state, loader, '@probe_load.lua')
    execute(state, '''
assert(API_NAME); assert(jit.status())
local began = os.time()
while API_NAME.status().port == 0 do
    assert(os.time()-began < 5, 'Tracy did not bind a port')
    Sleep(10)
end
print('LISTEN_PORT=' .. API_NAME.status().port)
io.stdout:flush()
'''.replace('API_NAME', args.api), '@probe_assert.lua')
    print(f'READY VM={vm+1}', flush=True)
    execute(state, '''
local start = os.clock()
while os.clock() - start < SECONDS do
    fixture.DCPFixturePush(nil, 'Update', '..\\\\source\\\\simlib\\\\game.cpp', 1402)
    fixture.DCPFixturePush(nil, 'Simulation::luaWallUpdate', '..\\\\source\\\\simlib\\\\simulation.cpp', 1529)
    CachedWallUpdate()
    fixture.DCPFixturePop(nil)
    fixture.DCPFixturePop(nil)
    Sleep(2)
end
local status = ClientPerfTrace.status()
if WORLDGEN_MODE then
    assert(status.active, 'worldgen timer did not start without TheSim')
else
    assert(status.polls > 0, 'cached update did not reach sampler')
end
assert(jit.status(), 'JIT disabled')
if status.connected then
    assert(status.engine_frames > 10 and status.engine_zones > 100, 'no instrumentation')
    assert(status.samples > 10 and status.compiled_samples > 0, 'no JIT samples')
end
collectgarbage('collect')
assert(ClientPerfTrace.status().enabled)
'''.replace('SECONDS', str(args.seconds)).replace('ClientPerfTrace', args.api).replace('WORLDGEN_MODE', 'true' if args.worldgen else 'false'), '@scripts/probe_workload.lua')
    if not args.close_active:
        execute(state, '''
ClientPerfTrace.stop()
local before = ClientPerfTrace.status()
for i=1,10 do
    fixture.DCPFixturePush(nil, 'Update', 'game.cpp', 1402)
    CachedWallUpdate()
    fixture.DCPFixturePop(nil)
end
local after = ClientPerfTrace.status()
assert(after.samples == before.samples and after.engine_zones == before.engine_zones)
assert(not after.active and not after.enabled)
-- 停止采集后继续执行输入分发中常见的受保护调用、尾调用、协程与回收
local function listener(n)
    if n > 0 then return listener(n - 1) end
    return math.sin(1)
end
for i = 1, 2000 do
    assert(pcall(listener, 40))
    local co = coroutine.create(function() coroutine.yield(listener(20)); return listener(20) end)
    assert(coroutine.resume(co))
    assert(coroutine.resume(co))
    if i % 100 == 0 then collectgarbage('collect') end
end
assert(ClientPerfTrace.status().samples == after.samples)

'''.replace('ClientPerfTrace', args.api), '@probe_stop.lua')
    runtime.lua_close(state)
    print(f'CLOSED VM={vm+1}', flush=True)
for name, address in wait_entries.items():
    assert ctypes.string_at(address, 32) == wait_bytes[name], 'system wait entry changed: ' + name
print('PASS: system wait entries unchanged', flush=True)
