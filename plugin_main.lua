GLOBAL.setmetatable(env, { __index = function(_, key) return GLOBAL.rawget(GLOBAL, key) end })

local G = GLOBAL
local function log(message)
    print("[ServerPerfTrace] " .. message)
end

local ctx = ...
local ffi = require("ffi")

---加载当前模组的 DLL 已加载时直接复用
---@param dllname string DLL 文件名，包含 .dll 后缀，不包含 .pkg 后缀，例如 "dst_server_perftrace.dll"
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
        void* __stdcall CreateMutexW(void*, int, const unsigned short*);
        unsigned long __stdcall WaitForSingleObject(void*, unsigned long);
        int __stdcall ReleaseMutex(void*);
        void* __stdcall CreateFileW(const unsigned short*, unsigned long, unsigned long, void*, unsigned long, unsigned long, void*);
        int __stdcall ReadFile(void*, void*, unsigned long, unsigned long*, void*);
        int __stdcall CloseHandle(void*);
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
        -- Master 和 Caves 共用实体目录，锁覆盖比较、替换和加载，避免首次启动互相覆盖
        local mutex = ffi.C.CreateMutexW(nil, 0, Wide("Local\\DSTPerfTraceDllLoader_" .. dllname))
        Check(mutex ~= nil, "无法创建 DLL 加载锁，Win32=" .. G.tonumber(ffi.C.GetLastError()))
        local waited = ffi.C.WaitForSingleObject(mutex, 4294967295)
        if waited ~= 0 and waited ~= 128 then -- WAIT_OBJECT_0 | WAIT_ABANDONED
            local code = ffi.C.GetLastError()
            ffi.C.CloseHandle(mutex)
            G.error("无法取得 DLL 加载锁，Win32=" .. G.tonumber(code), 0)
        end
        local function SamePackage()
            local invalid = ffi.cast("void*", -1)
            local source = ffi.C.CreateFileW(Wide(packagePath), 2147483648, 5, nil, 3, 128, nil)
            Check(source ~= invalid, "无法读取 DLL 包，Win32=" .. G.tonumber(ffi.C.GetLastError()))
            local target = ffi.C.CreateFileW(Wide(runtimePath), 2147483648, 5, nil, 3, 128, nil)
            if target == invalid then
                local code = ffi.C.GetLastError()
                ffi.C.CloseHandle(source)
                if code == 2 or code == 3 then return false end -- 文件或目录不存在时创建运行副本
                G.error("无法读取运行 DLL，Win32=" .. G.tonumber(code), 0)
            end
            local ok, same = G.pcall(function()
                local left = ffi.new("unsigned char[65536]")
                local right = ffi.new("unsigned char[65536]")
                local left_count = ffi.new("unsigned long[1]")
                local right_count = ffi.new("unsigned long[1]")
                while true do
                    Check(ffi.C.ReadFile(source, left, 65536, left_count, nil) ~= 0,
                        "读取 DLL 包失败，Win32=" .. G.tonumber(ffi.C.GetLastError()))
                    Check(ffi.C.ReadFile(target, right, 65536, right_count, nil) ~= 0,
                        "读取运行 DLL 失败，Win32=" .. G.tonumber(ffi.C.GetLastError()))
                    if left_count[0] ~= right_count[0] then return false end
                    if left_count[0] == 0 then return true end
                    if ffi.string(left, left_count[0]) ~= ffi.string(right, right_count[0]) then return false end
                end
            end)
            ffi.C.CloseHandle(target)
            ffi.C.CloseHandle(source)
            if not ok then G.error(same, 0) end
            return same
        end
        local ok, result = G.pcall(function()
            -- 相同运行副本可由多个分片直接映射，避免替换已被其它进程加载的 DLL
            if not SamePackage() then
                local temp = ffi.new("unsigned short[32768]")
                Check(ffi.C.GetTempFileNameW(Wide(path), Wide("dsp"), 0, temp) ~= 0,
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
                StageCheck(replaced, "运行 DLL 与发布包不同，无法更新；若被其它分片占用，请完全关闭共用此模组的分片后重试", ffi.C.GetLastError())
            end
            local loaded = ffi.C.LoadLibraryW(Wide(runtimePath))
            Check(loaded ~= nil, "DLL 加载失败，Win32=" .. G.tonumber(ffi.C.GetLastError()))
            return loaded
        end)
        ffi.C.ReleaseMutex(mutex)
        ffi.C.CloseHandle(mutex)
        if not ok then G.error(result, 0) end
        module = result
    end
    return module, runtimePath
end

local function initialize()
    local module = LoadModDLL("dst_server_perftrace.dll")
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
    local opener, reason = package.loadlib("dst_server_perftrace.dll", "luaopen_dst_server_perftrace")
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
local worldgen = G.rawget(G, "WORLDGEN_MAIN") ~= nil
local api = {}

function api.start()
    native.start(depth, worldgen)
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
if not worldgen then
    local sim = G.getmetatable(G.TheSim).__index
    local old_push = sim.ProfilerPush
    sim.ProfilerPush = function(self, name, ...)
        native.poll()
        return old_push(self, name, ...)
    end
    -- 主 VM 仍会更新生成画面，先在它自己的线程停采样，再让生成 VM 使用全局采样器
    local old_generate = sim.GenerateNewWorld
    sim.GenerateNewWorld = function(self, genparam, modparam, callback)
        native.suspend()
        return old_generate(self, genparam, modparam, function(...)
            native.resume()
            return callback(...)
        end)
    end
end

G.rawset(G, "ServerPerfTrace", api)
if GetModConfigData("auto_start") then
    api.start()
end