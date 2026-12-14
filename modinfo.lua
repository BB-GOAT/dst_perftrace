name = "服务器性能追踪器"
description = [[
为服务器提供原生时间线与 Lua 函数栈采样
使用 Tracy 0.11.1 发现列表连接，或从游戏日志中获取TCP端口
默认等待连接，连接后自动开始采样
世界生成期间保持采样定时器，连接后自动开始发送样本

控制台：
ServerPerfTrace.start()
ServerPerfTrace.stop()
ServerPerfTrace.status()
]]
author = "冰冰羊"
version = "0.1"
api_version = 10
dst_compatible = true
server_only_mod = true
all_clients_require_mod = false
luajit_compatible = true

icon_atlas = "images/modicon.xml"
icon = "modicon.tex"

configuration_options = {
    {
        name = "auto_start",
        label = "自动等待 Tracy 连接",
        hover = "运行阶段连接后启动采样；世界生成阶段保持采样定时器，连接后记录样本",
        options = {
            { description = "开启", data = true },
            { description = "关闭", data = false },
        },
        default = true,
    },
    {
        name = "stack_depth",
        label = "Lua 栈深度",
        hover = "保留的 Lua 调用栈层数，另附虚拟机状态根节点；采样间隔为 1 毫秒",
        options = {
            { description = "16 层", data = 16 },
            { description = "32 层", data = 32 },
            { description = "48 层", data = 48 },
            { description = "63 层", data = 63 },
        },
        default = 32,
    },
}