GLOBAL.setmetatable(env, { __index = function(_, key) return GLOBAL.rawget(GLOBAL, key) end })

local G = GLOBAL
-- 生成 VM 使用 WorldSim，由服务器追踪器处理，不访问主 VM 的 TheNet 和 TheSim
if G.rawget(G, "WORLDGEN_MAIN") ~= nil then
    return
end

-- 同进程主机完全让出追踪职责，检查必须先于 DLL 加载和原生初始化
if G.TheNet:GetIsServer() then
    return
end

local function log(message)
    print("[ClientPerfTrace] " .. message)
end

local ctx = ...
local ffi = require("ffi")

---加载当前模组的 DLL 已加载时直接复用
---@param dllname string DLL 文件名，包含 .dll 后缀，不包含 .pkg 后缀，例如 "dst_client_perftrace.dll"
---@return any module 已加载 DLL 的模块句柄（LuaJIT cdata 指针），用于 GetProcAddress 获取导出接口
---@return string runtimePath 不带 .pkg 后缀的运行 DLL 绝对路径
local function LoadModDLL(dllname)
    local function Check(value, message)
        if not value then G.error(message, 0) end
    end
    ffi.cdef[[
        int __stdcall MultiByteToWideChar(unsigned int, unsigned long, const char*, int, unsigned short*, int);
        int __stdcall WideCharToMultiByte(unsigned int, unsigned long, const unsigned short*, int, char*, int, const char*, int*);
        unsigned long __stdcall GetLastError(void);
        void* __stdcall LoadLibraryW(const unsigned short*);
        void* __stdcall GetModuleHandleA(const char*);
        unsigned long __stdcall GetModuleFileNameW(void*, unsigned short*, unsigned long);
        int __stdcall CompareStringOrdinal(const unsigned short*, int, const unsigned short*, int, int);
        unsigned int __stdcall GetTempFileNameW(const unsigned short*, const unsigned short*, unsigned int, unsigned short*);
        int __stdcall CopyFileW(const unsigned short*, const unsigned short*, int);
        int __stdcall MoveFileExW(const unsigned short*, const unsigned short*, unsigned long);
        int __stdcall DeleteFileW(const unsigned short*);
        void* __stdcall LoadLibraryExW(const unsigned short*, void*, unsigned long);
        int __stdcall FreeLibrary(void*);
    ]]
    local function Wide(text)
        local n = ffi.C.MultiByteToWideChar(65001, 8, text, -1, nil, 0)
        Check(n > 0, "DLL 路径不是有效 UTF-8")
        local buffer = ffi.new("unsigned short[?]", n)
        Check(ffi.C.MultiByteToWideChar(65001, 8, text, -1, buffer, n) > 0, "路径转换失败")
        return buffer
    end
    -- 返回模组内 DLL 的绝对路径和模组目录
    local function GetDLLPath(dllname)
        local id = modname:match("^workshop%-(%d+)$")
        local path
        if id then
            local injector = ctx.injector
            Check(injector and G.type(injector.DS_LUAJIT_get_workshop_dir) == "function",
                "无法获取创意工坊目录：Luajit 接口不可用")
            local workshopPath = injector.DS_LUAJIT_get_workshop_dir()
            Check(G.type(workshopPath) == "string" and workshopPath ~= "",
                "无法获取创意工坊目录：Luajit 返回了无效路径")
            path = workshopPath:gsub("\\", "/"):gsub("/+$", "") .. "/" .. id
        else
            -- 从当前游戏程序定位同一安装的本地模组目录，不依赖 VM 是否提供 CWD
            local executable = ffi.new("unsigned short[32768]")
            local length = ffi.C.GetModuleFileNameW(nil, executable, 32768)
            Check(length > 0 and length < 32768, "无法取得游戏程序路径")
            local size = ffi.C.WideCharToMultiByte(65001, 0, executable, length, nil, 0, nil, nil)
            Check(size > 0, "游戏程序路径转换失败")
            local utf8 = ffi.new("char[?]", size)
            Check(ffi.C.WideCharToMultiByte(65001, 0, executable, length, utf8, size, nil, nil) > 0,
                "游戏程序路径转换失败")
            local game_root = ffi.string(utf8, size):gsub("\\", "/"):match("^(.*)/bin64/[^/]+$")
            Check(game_root ~= nil, "游戏程序不在预期的 bin64 目录")
            path = game_root .. "/mods/" .. modname
        end
        return path .. "/" .. dllname, path
    end
    local runtimePath, path = GetDLLPath(dllname)
    local packagePath = runtimePath .. ".pkg"
    -- 工坊只发布 .pkg，同目录 .dll 是本地生成的运行副本
    local module = ffi.C.GetModuleHandleA(dllname)
    if module ~= nil then
        local loaded = ffi.new("unsigned short[32768]")
        local length = ffi.C.GetModuleFileNameW(module, loaded, 32768)
        Check(length > 0 and length < 32768, "无法取得已加载 DLL 的路径")
        Check(ffi.C.CompareStringOrdinal(loaded, -1, Wide(runtimePath:gsub("/", "\\")), -1, 1) == 2,
            "另一目录的同名 DLL 已加载，请完全退出游戏后重试")
    else
        -- 在模组目录暂存并原子替换，避免截断既有运行文件
        local temp = ffi.new("unsigned short[32768]")
        Check(ffi.C.GetTempFileNameW(Wide(path), Wide("dcp"), 0, temp) ~= 0,
            "无法在模组目录创建 DLL 暂存文件，Win32=" .. G.tonumber(ffi.C.GetLastError()))
        local function StageCheck(value, message, code)
            if not value then
                ffi.C.DeleteFileW(temp)
                G.error(message .. "，Win32=" .. G.tonumber(code), 0)
            end
        end
        local copied = ffi.C.CopyFileW(Wide(packagePath), temp, 0) ~= 0
        StageCheck(copied, "复制 DLL 包失败", ffi.C.GetLastError())
        -- 只检查可映射性，不执行 DllMain，验证后立即解除映射
        local probe = ffi.C.LoadLibraryExW(temp, nil, 96) -- AS_IMAGE_RESOURCE | AS_DATAFILE_EXCLUSIVE
        StageCheck(probe ~= nil, "DLL 包无效或不完整", ffi.C.GetLastError())
        local unmapped = ffi.C.FreeLibrary(probe) ~= 0
        StageCheck(unmapped, "DLL 暂存检查清理失败", ffi.C.GetLastError())
        local replaced = ffi.C.MoveFileExW(temp, Wide(runtimePath), 9) ~= 0 -- REPLACE_EXISTING | WRITE_THROUGH
        StageCheck(replaced, "无法更新同目录 DLL，可能被另一游戏进程占用，请退出后重试", ffi.C.GetLastError())
        module = ffi.C.LoadLibraryW(Wide(runtimePath))
        Check(module ~= nil, "DLL 加载失败，Win32=" .. G.tonumber(ffi.C.GetLastError()))
    end
    return module, runtimePath
end

local function initialize()
    local module = LoadModDLL("dst_client_perftrace.dll")
    ffi.cdef[[
        void* __stdcall GetProcAddress(void*, const char*);
        void luaJIT_profile_start(void*, const char*, void*, void*);
    ]]

    local abi_address = ffi.C.GetProcAddress(module, "DCP_ABI")
    local bind_address = ffi.C.GetProcAddress(module, "DCP_Bind")
    assert(abi_address ~= nil and bind_address ~= nil, "DLL 接口不匹配，请完全退出游戏后更新")
    local abi = ffi.cast("int (*)(void)", abi_address)
    local bind = ffi.cast("int (*)(void*)", bind_address)
    assert(abi() == 2, "DLL ABI 不匹配，请完全退出游戏后更新")
    assert(bind(ffi.cast("void*", ffi.C.luaJIT_profile_start)) == 1, "无法绑定当前 LuaJIT 采样接口")

    -- 先用 Unicode 路径加载，再按已核验的模块名打开 Lua 入口
    local opener, reason = package.loadlib("dst_client_perftrace.dll", "luaopen_dst_client_perftrace")
    assert(opener, reason)
    local native = opener()
    -- 先完成宿主的幂等替换，避免后加载的 GC 插件改写 Frida 监听跳板
    local replace_profiler = ctx.services:get("DS_LUAJIT_replace_profiler_api")
    assert(replace_profiler() == 1, "宿主 FrameProfiler 替换失败")
    native.install()
    return native
end

local ok, native = G.pcall(initialize)
if not ok then
    log("初始化失败：" .. G.tostring(native))
    return
end

local depth = GetModConfigData("stack_depth")
local api = {}
local sim = G.getmetatable(G.TheSim).__index
local old_push = sim.ProfilerPush
local profiler_push
local retired = false

local function RetireForServer()
    native.stop()
    retired = true
    -- 其它模组可能已包住我们的函数，只恢复仍由本模组占用的入口
    if sim.ProfilerPush == profiler_push then
        sim.ProfilerPush = old_push
    end
    if G.rawget(G, "ClientPerfTrace") == api then
        G.rawset(G, "ClientPerfTrace", nil)
    end
    log("当前为服务器环境，已停用客户端性能追踪器")
end

function api.start()
    if retired then return end
    if G.TheNet:GetIsServer() then
        RetireForServer()
        return
    end
    native.start(depth)
    local port = native.status().port
    if port ~= 0 then
        log("已启用原生时间线及 Lua 栈采样，Tracy TCP 端口：" .. port)
    end
end

function api.stop()
    native.stop()
    log("已停止采样")
end

function api.status()
    local state = native.status()
    log(G.string.format("enabled=%s connected=%s active=%s hooks=%s frames=%d zones=%d polls=%d samples=%d compiled=%d depth=%d port=%d",
        G.tostring(state.enabled), G.tostring(state.connected), G.tostring(state.active), G.tostring(state.engine_hooks),
        state.engine_frames, state.engine_zones, state.polls, state.samples, state.compiled_samples, state.depth, state.port))
    return state
end

-- Lua 标记入口位于实际执行的 TheSim 方法表，不依赖引擎是否缓存全局更新函数
profiler_push = function(self, name, ...)
    -- 无洞穴开服会从非服务器切换为服务器，停止当前 VM 之前已经启动的采样
    if not retired then
        if G.TheNet:GetIsServer() then
            RetireForServer()
        else
            native.poll()
        end
    end
    return old_push(self, name, ...)
end
sim.ProfilerPush = profiler_push

G.rawset(G, "ClientPerfTrace", api)
if GetModConfigData("auto_start") then
    api.start()
end