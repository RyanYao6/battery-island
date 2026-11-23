// 插件内部状态对界面层（options.cpp）暴露的最小接口。
#pragma once

#include <windows.h>

#include <string>

struct Settings;

/// 本插件 DLL 的模块句柄：对话框资源在这个模块里，DialogBoxParam 必须用它。
HMODULE PluginModule();

/// 一行状态文本，给选项对话框显示当前读数。
std::wstring StatusLine();

/// 应用新设置：落盘 + 让轮询线程按新参数工作。
void ApplySettings(const Settings& settings);

/// 请求立刻重扫一次。
void RequestRefresh();
